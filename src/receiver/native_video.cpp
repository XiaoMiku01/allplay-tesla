#include "native_video.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_x11.h>
}

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {
// This receiver owns its X connection. A view restart can invalidate the old
// XIDs between any two calls. Do not let an X error tear down the phone.
std::atomic<unsigned> xErrors{0};
int onXError(Display*, XErrorEvent* err) {
    ++xErrors;
    std::fprintf(stderr, "AllPlay X error=%u request=%u resource=%lu\n",
                 err->error_code, err->request_code, err->resourceid);
    return 0;
}

enum class Gpu { Unsupported, Amd, Intel };

Gpu nativeGpu() {
    // Never ask virtual/virgl render nodes to allocate VA surfaces.
    char buf[256]{};
    auto len = readlink("/sys/class/drm/renderD128/device/driver", buf, sizeof(buf)-1);
    if (len <= 0 || len >= ssize_t(sizeof(buf)-1)) return Gpu::Unsupported;
    auto slash = std::strrchr(buf, '/');
    if (slash && !std::strcmp(slash+1, "amdgpu")) return Gpu::Amd;
    if (slash && !std::strcmp(slash+1, "i915")) return Gpu::Intel;
    return Gpu::Unsupported;
}

bool matchesVendor(Gpu gpu, std::string_view vendor) {
    // X11 may select a different VA driver than the one behind renderD128.
    if (gpu == Gpu::Amd) return vendor.find("radeonsi") != vendor.npos;
    return gpu == Gpu::Intel && (vendor.rfind("Intel iHD driver", 0) == 0 ||
                                 vendor.rfind("Intel i965 driver", 0) == 0);
}

AVBufferRef* openVa(Display* x, Gpu gpu) {
    auto* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
    if (!ref) return nullptr;
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(ref->data);
    auto* hw = static_cast<AVVAAPIDeviceContext*>(ctx->hwctx);
    hw->display = vaGetDisplay(x);
    int major, minor;
    if (!hw->display || vaInitialize(hw->display, &major, &minor) != VA_STATUS_SUCCESS) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    ctx->free = [](AVHWDeviceContext* context) {
        vaTerminate(static_cast<AVVAAPIDeviceContext*>(context->hwctx)->display);
    };
    const char* vendor = vaQueryVendorString(hw->display);
    if (!vendor || !matchesVendor(gpu, vendor) || av_hwdevice_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    std::fprintf(stderr, "AllPlay VAAPI %d.%d device ready, %s\n", major, minor, vendor);
    return ref;
}
} // namespace

struct NativeVideo::State {
    State(int w, int h) : width(w), height(h) {}
    const int width, height;
    Display* x = nullptr;
    AVBufferRef* ref = nullptr;
    VADisplay va = nullptr;
    Atom notify = None;
    Window window = None;
    Pixmap pixmap = None;
    // A replacement X client can get the exact XID of the previous viewer.
    // VA may still associate that ID with the old drawable. Keep the first
    // binding zero-copy, then give VA a destination owned by this connection.
    bool usedViewerDrawable = false;
    Pixmap backing = None;
    GC copy = nullptr;
    bool reported = false;
    XErrorHandler previous = nullptr;
    ~State() {
        av_buffer_unref(&ref);
        if (x) {
            if (copy) XFreeGC(x, copy);
            if (backing) XFreePixmap(x, backing);
            XCloseDisplay(x);
            XSetErrorHandler(previous);
        }
    }
};

NativeVideo::NativeVideo(int width, int height) : state(new State(width, height)) {
    // The 1920x1180 outer window includes the system bar. The video source
    // contains only the negotiated 1920x1080 or 1180x1020 phone image.
    if ((width != CARPLAY_NARROW && width != CARPLAY_WIDE) ||
        height != carplay_content_height(width)) return;
    auto& s = *state;
    auto* mode = std::getenv("ALLPLAY_RENDER");
    if (mode && !std::strcmp(mode, "software")) return;
    const auto gpu = nativeGpu();
    if (gpu == Gpu::Unsupported || !XInitThreads()) return;
    s.x = XOpenDisplay(nullptr);
    if (!s.x) return;
    s.previous = XSetErrorHandler(onXError);
    s.ref = openVa(s.x, gpu);
    if (!s.ref) return;
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(s.ref->data);
    s.va = static_cast<AVVAAPIDeviceContext*>(ctx->hwctx)->display;
    if (!mode || std::strcmp(mode, "download"))
        s.notify = XInternAtom(s.x, "_ALLPLAY_FRAME_V1", False);
}

NativeVideo::~NativeVideo() = default;
AVBufferRef* NativeVideo::device() const { return state->ref; }
unsigned NativeVideo::xErrorCount() { return xErrors.load(); }

bool NativeVideo::supportsHevc() const {
    if (!state->va) return false;
    const int capacity = vaMaxNumEntrypoints(state->va);
    if (capacity <= 0) return false;
    std::vector<VAEntrypoint> entries(capacity);
    int count = 0;
    if (vaQueryConfigEntrypoints(state->va, VAProfileHEVCMain, entries.data(), &count) !=
        VA_STATUS_SUCCESS || count < 0 || count > capacity) return false;
    for (int i = 0; i < count; ++i)
        if (entries[i] == VAEntrypointVLD) return true;
    return false;
}

Display* NativeVideo::parkConnection() {
    // Both presenters are driven on the same thread. Keep the independent
    // parked-video pixmap out of the normal VA surface and raw frame pipe.
    if (!state->x) {
        state->x = XOpenDisplay(nullptr);
        if (state->x) state->previous = XSetErrorHandler(onXError);
    }
    return state->x;
}

void NativeVideo::detach() {
    state->window = None;
    state->pixmap = None;
    state->reported = false;
}

bool NativeVideo::attach(unsigned long window, unsigned long pixmap) {
    detach();
    auto& s = *state;
    if (!s.notify || !window || !pixmap) return false;
    XWindowAttributes attributes{};
    Window root;
    int x, y;
    unsigned width, height, border, depth;
    // A restarted viewer can already be maximized. Only the presentation
    // window resizes, the source pixmap must still match the phone exactly.
    if (!XGetWindowAttributes(s.x, window, &attributes) || attributes.depth != 24 ||
        attributes.width < CARPLAY_NARROW || attributes.width > CARPLAY_WIDE ||
        attributes.height < 840 || attributes.height > 1200 ||
        !XGetGeometry(s.x, pixmap, &root, &x, &y, &width, &height, &border, &depth) ||
        root != attributes.root || depth != 24 ||
        width != unsigned(s.width) || height != unsigned(s.height))
        return false;
    if (s.usedViewerDrawable && !s.backing) {
        const unsigned errors = xErrors.load();
        Pixmap backing = XCreatePixmap(s.x, root, width, height, depth);
        XGCValues values{};
        values.graphics_exposures = False;
        GC copy = XCreateGC(s.x, backing, GCGraphicsExposures, &values);
        XSync(s.x, False);
        if (!backing || !copy || errors != xErrors.load()) {
            if (copy) XFreeGC(s.x, copy);
            if (backing) XFreePixmap(s.x, backing);
            std::fputs("AllPlay VAAPI rebind failed, using raw output\n", stderr);
            return false;
        }
        s.backing = backing;
        s.copy = copy;
    }
    s.window = window;
    s.pixmap = pixmap;
    return true;
}

bool NativeVideo::prepareWait(const AVFrame* frame, SurfaceWait& wait) const {
    wait = {};
    if (!state->pixmap || !state->va || !frame || frame->format != AV_PIX_FMT_VAAPI ||
        !frame->hw_frames_ctx) return false;
    wait.display = state->va;
    wait.surface = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    wait.picture = frame;
    return true;
}

void NativeVideo::SurfaceWait::run() {
    using namespace std::chrono;
    if (!display || complete) return;
    const auto start = steady_clock::now();
    result = vaSyncSurface(display, surface);
    duration = duration_cast<microseconds>(steady_clock::now() - start).count();
    complete = true;
}

bool NativeVideo::present(const AVFrame* frame, bool fresh, bool split,
                          int64_t arrivalUs, Timings* timings, CarplayCodec codec,
                          const SurfaceWait* wait) {
    auto& s = *state;
    if (!s.pixmap || frame->format != AV_PIX_FMT_VAAPI || !frame->hw_frames_ctx ||
        frame->width <= 0 || frame->height <= 0 || frame->width > 8192 || frame->height > 8192)
        return false;
    // The software path can letterbox an unexpected phone aspect ratio
    // and translate touches into its smaller content rectangle.
    // Some senders reconfigure the codec itself to the active rectangle.
    // Keep the original pixmap and paint that smaller frame at the origin.
    const bool compact = split && carplay_split_frame_size(frame->width, frame->height) &&
                         frame->width <= s.width && frame->height <= s.height;
    const int width = compact ? frame->width : s.width;
    const int height = compact ? frame->height : s.height;
    if (frame->width * height != frame->height * width) return false;
    const unsigned errors = xErrors.load();
    const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    unsigned flags = frame->colorspace == AVCOL_SPC_BT709 ? VA_SRC_BT709 : VA_SRC_BT601;
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    auto elapsedUs = [&] {
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - start);
        start = now;
        return elapsed.count();
    };
    // A synchronous caller or a different picture must still wait for its
    // own surface. A failed asynchronous wait follows the usual readback path.
    const bool prepared = wait && wait->complete && wait->picture == frame &&
                          wait->display == s.va && wait->surface == id;
    auto status = prepared ? wait->result : vaSyncSurface(s.va, id);
    if (timings) timings->vaSyncUs = prepared ? wait->duration : elapsedUs();
    if (status == VA_STATUS_SUCCESS) {
        if (!s.backing) s.usedViewerDrawable = true;
        status = vaPutSurface(s.va, id, s.backing ? s.backing : s.pixmap,
                              0, 0, frame->width, frame->height,
                              0, 0, width, height, nullptr, 0, flags);
        if (status == VA_STATUS_SUCCESS && s.backing)
            XCopyArea(s.x, s.backing, s.pixmap, s.copy, 0, 0, width, height, 0, 0);
    }
    if (timings) timings->vaPutUs = elapsedUs();
    // Finish the pixmap update before the other client's XRenderComposite.
    XSync(s.x, False);
    if (timings) timings->xSyncUs = elapsedUs();
    XEvent event{};
    auto& msg = event.xclient;
    msg.type = ClientMessage;
    msg.window = s.window;
    msg.message_type = s.notify;
    msg.format = 32;
    msg.data.l[0] = long(s.pixmap);
    msg.data.l[1] = fresh;
    msg.data.l[2] = split;
    msg.data.l[3] = CARPLAY_DIRECT_CLOCK | codec;
    msg.data.l[4] = fresh ? uint32_t(arrivalUs) : 0;
    bool sent = status == VA_STATUS_SUCCESS && errors == xErrors.load() &&
                XSendEvent(s.x, s.window, False, NoEventMask, &event);
    XSync(s.x, False);
    if (timings) timings->notifyUs = elapsedUs();
    if (!sent || errors != xErrors.load()) {
        std::fprintf(stderr, "AllPlay VAAPI pixmap unavailable (status=%d), using raw output\n", status);
        detach();
        return false;
    }
    if (!s.reported) {
        std::fprintf(stderr, "AllPlay VAAPI direct source=%dx%d content=%dx%d pixmap=%lu backing=%lu\n",
                     frame->width, frame->height, width, height, s.pixmap, s.backing);
        s.reported = true;
    }
    return true;
}

std::shared_ptr<AVFrame> NativeVideo::download(const AVFrame* frame) {
    std::shared_ptr<AVFrame> copy(av_frame_alloc(), [](AVFrame* p){ av_frame_free(&p); });
    if (!copy || av_hwframe_transfer_data(copy.get(), frame, 0) < 0) return {};
    av_frame_copy_props(copy.get(), frame);
    return copy;
}
