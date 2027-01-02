// Exercise the production device and display selection without a GPU or X server.
#include "native_video.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>
extern "C" {
#include <libavutil/hwcontext.h>
#include <va/va_x11.h>
}

namespace {
constexpr auto amd = "../../../bus/pci/drivers/amdgpu";
constexpr auto intel = "../../../bus/pci/drivers/i915";
constexpr auto mesa = "Mesa Gallium driver 23.0 for AMD Radeon (radeonsi, ...)";
constexpr auto i965 = "Intel i965 driver for Intel(R) Broxton - 2.4.1";
constexpr auto iHD = "Intel iHD driver for Intel(R) Gen Graphics - 23.4.3";
const char *driver = nullptr, *vendor = nullptr;
int opened = 0, active = 0, presents = 0, waits = 0;
bool failWait = false, allowPut = false;
int notifications = 0;
const auto presenter = std::this_thread::get_id();
enum class Hevc { Absent, EncodeOnly, Decode };
Hevc hevc = Hevc::Absent;
}

extern "C" {
ssize_t __wrap_readlink(const char *path, char *buf, size_t n) {
    assert(!std::strcmp(path, "/sys/class/drm/renderD128/device/driver"));
    if (!driver) return -1;
    const size_t len = std::strlen(driver);
    assert(len < n);
    std::memcpy(buf, driver, len);
    return len;
}
// Fortified builds may emit the checked call even for a fixed-size buffer.
ssize_t __wrap___readlink_chk(const char *path, char *buf, size_t n, size_t size) {
    assert(n <= size);
    return __wrap_readlink(path, buf, n);
}
int XInitThreads() { return 1; }
Display *XOpenDisplay(const char *) { ++opened; return reinterpret_cast<Display*>(&active); }
int XCloseDisplay(Display *) { return 0; }
XErrorHandler XSetErrorHandler(XErrorHandler) { return nullptr; }
Atom XInternAtom(Display *, const char *, Bool) { return 1; }
int XSync(Display *, Bool) { return 1; }
Status XGetWindowAttributes(Display *, Window, XWindowAttributes *attr) {
    attr->width = 1920;
    attr->height = 1180;
    attr->depth = 24;
    attr->root = 1;
    return 1;
}
Status XGetGeometry(Display *, Drawable, Window *root, int *, int *, unsigned *width,
                    unsigned *height, unsigned *border, unsigned *depth) {
    *root = 1;
    *width = 1920;
    *height = 1080;
    *border = 0;
    *depth = 24;
    return 1;
}
VADisplay vaGetDisplay(Display *d) { return d; }
VAStatus vaInitialize(VADisplay, int *major, int *minor) {
    ++active;
    *major = 1;
    *minor = 20;
    return VA_STATUS_SUCCESS;
}
VAStatus vaTerminate(VADisplay) { --active; return VA_STATUS_SUCCESS; }
const char *vaQueryVendorString(VADisplay) { return vendor; }
int av_hwdevice_ctx_init(AVBufferRef *) { return 0; }
int vaMaxNumEntrypoints(VADisplay) { return 4; }
VAStatus vaQueryConfigEntrypoints(VADisplay, VAProfile profile, VAEntrypoint *entries, int *n) {
    assert(profile == VAProfileHEVCMain);
    if (hevc == Hevc::Absent) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    entries[0] = VAEntrypointEncSlice;
    entries[1] = VAEntrypointVLD;
    *n = hevc == Hevc::Decode ? 2 : 1;
    return VA_STATUS_SUCCESS;
}
VAStatus vaSyncSurface(VADisplay, VASurfaceID) {
    ++waits;
    return failWait ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}
VAStatus vaPutSurface(VADisplay, VASurfaceID, Drawable, short, short, unsigned short,
                      unsigned short, short, short, unsigned short, unsigned short,
                      VARectangle *, unsigned, unsigned) {
    assert(std::this_thread::get_id() == presenter);
    ++presents;
    return allowPut ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNIMPLEMENTED;
}
Status XSendEvent(Display *, Window target, Bool, long, XEvent *event) {
    assert(std::this_thread::get_id() == presenter);
    const auto& msg = event->xclient;
    assert(target == 2 && msg.window == target && msg.type == ClientMessage && msg.format == 32);
    assert(msg.data.l[0] == 3 && msg.data.l[1] == 1 && msg.data.l[2] == 0);
    assert(msg.data.l[3] == (CARPLAY_DIRECT_CLOCK | CARPLAY_CODEC_H264) && msg.data.l[4] == 1234);
    ++notifications;
    return 1;
}
}

int main() {
    auto probe = [](const char *drm, const char *va, bool usable) {
        driver = drm;
        vendor = va;
        NativeVideo output(1920, 1080);
        hevc = Hevc::Absent;
        assert(!output.supportsHevc());
        hevc = Hevc::EncodeOnly;
        assert(!output.supportsHevc());
        hevc = Hevc::Decode;
        assert(output.supportsHevc() == usable);
        assert(bool(output.device()) == usable);
    };
    setenv("ALLPLAY_RENDER", "software", 1);
    probe(intel, iHD, false);
    unsetenv("ALLPLAY_RENDER");
    probe(nullptr, iHD, false);
    probe("../../../bus/virtio/drivers/virtio_gpu", mesa, false);
    probe("../../../bus/pci/drivers/i915-test", i965, false);
    assert(!opened);
    probe(amd, mesa, true);
    probe(amd, iHD, false);
    probe(intel, mesa, false);
    probe(intel, nullptr, false);
    probe(intel, "Intel virtual driver", false);
    probe(intel, i965, true);
    probe(intel, iHD, true);
    assert(!active);

    // Some Intel drivers can decode but cannot present directly to X pixmaps.
    // Keep the device alive for hardware frame downloads after presentation fails.
    NativeVideo output(1920, 1080);
    assert(output.attach(2, 3));
    AVBufferRef frames{};
    AVFrame frame{};
    frame.format = AV_PIX_FMT_VAAPI;
    frame.hw_frames_ctx = &frames;
    frame.width = 1920;
    frame.height = 1080;
    assert(!output.present(&frame, true, false));
    assert(!output.present(&frame, true, false));
    assert(presents == 1 && waits == 1 && output.device() && output.supportsHevc());
    NativeVideo::SurfaceWait sync;
    assert(!output.prepareWait(&frame, sync)); // No viewer after the failed presentation.

    allowPut = true;
    auto exercise = [&](bool replace, bool fail, bool detach) {
        NativeVideo direct(1920, 1080);
        assert(direct.attach(2, 3));
        const int previousWaits = waits, previousPuts = presents, previousEvents = notifications;
        failWait = fail;
        assert(direct.prepareWait(&frame, sync));
        std::thread worker([&] { sync.run(); });
        if (detach) direct.detach();
        worker.join();
        assert(waits == previousWaits + 1);
        AVFrame other = frame;
        other.data[3] = reinterpret_cast<uint8_t*>(uintptr_t(1));
        // A matching result is consumed once. Another picture must wait for
        // its own surface, and a stale or failed one must not hit vaPutSurface.
        const bool visible = !detach && !fail;
        assert(direct.present(replace ? &other : &frame, true, false, 1234, nullptr,
                              CARPLAY_CODEC_H264, &sync) == visible);
        assert(notifications == previousEvents + int(visible));
        assert(waits == previousWaits + 1 + int(replace));
        assert(presents == previousPuts + int(!detach && !fail));
    };
    exercise(false, false, false);
    exercise(true, false, false);
    exercise(false, true, false);
    exercise(false, false, true);
    setenv("ALLPLAY_RENDER", "download", 1);
    NativeVideo download(1920, 1080);
    assert(download.device() && download.supportsHevc() && !download.attach(2, 3));
}
