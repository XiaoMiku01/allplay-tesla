#include "park_display.h"
#include "park_channel.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include <va/va_x11.h>
}
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace allplay {
namespace {
uint64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
long millis(double seconds) {
    return std::isfinite(seconds) ? long(std::clamp(seconds, 0., 2147483.) * 1000.) : 0;
}
int matrix(const AVFrame& f) {
    switch (f.colorspace) {
    case AVCOL_SPC_BT2020_CL:
    case AVCOL_SPC_BT2020_NCL: return SWS_CS_BT2020;
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
    default: return f.height > 576 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}
}

struct ParkDisplay::Surface {
    Display* d;
    Window win = None;
    Pixmap pix = None;
    // Only expose an XID owned by the receiver to VA. A restarted viewer
    // can reuse the same numeric IDs for completely different drawables.
    Pixmap backing = None;
    Atom notify;
    GC gc = nullptr;
    bool readback = false, reported = false, lost = false;
    SwsContext* scale = nullptr;
    std::vector<uint8_t> pixels;
    std::shared_ptr<AVFrame> last;
    uint64_t lastDeadline = 0;
    int lastMode = PARK_HIDE;
    explicit Surface(Display* display)
        : d(display), notify(XInternAtom(d, PARK_FRAME_ATOM, False)) {}
    bool bind(Window window, Pixmap pixmap) {
        XWindowAttributes attr{};
        Window root;
        int x, y;
        unsigned w, h, border, depth;
        if (!notify || !XGetWindowAttributes(d, window, &attr) || attr.depth != 24 ||
            !XGetGeometry(d, pixmap, &root, &x, &y, &w, &h, &border, &depth) ||
            root != attr.root || root != DefaultRootWindow(d) ||
            w != PARK_WIDTH || h != PARK_HEIGHT || depth != 24) return false;
        if (!gc) {
            const auto errors = NativeVideo::xErrorCount();
            XGCValues values{};
            values.graphics_exposures = False;
            values.foreground = BlackPixel(d, DefaultScreen(d));
            gc = XCreateGC(d, pixmap, GCGraphicsExposures | GCForeground, &values);
            XSync(d, False);
            if (!gc || errors != NativeVideo::xErrorCount()) {
                if (gc) XFreeGC(d, gc);
                gc = nullptr;
                return false;
            }
        }
        win = window;
        pix = pixmap;
        lost = false;
        return true;
    }
    ~Surface() {
        sws_freeContext(scale);
        if (gc) XFreeGC(d, gc);
        if (backing) XFreePixmap(d, backing);
    }
    bool accelerated(const AVFrame& f, VADisplay va, VASurfaceID id, int w, int h) {
        const auto errors = NativeVideo::xErrorCount();
        if (!backing) {
            backing = XCreatePixmap(d, DefaultRootWindow(d), PARK_WIDTH, PARK_HEIGHT, 24);
            XSync(d, False);
            if (!backing || errors != NativeVideo::xErrorCount()) {
                if (backing) XFreePixmap(d, backing);
                backing = None;
                return false;
            }
        }
        unsigned flags = matrix(f) == SWS_CS_ITU601 ? VA_SRC_BT601 : VA_SRC_BT709;
        // Older libva headers have no BT.2020 flag. Approximate that case
        // with BT.709 for display only. Neither path performs HDR tone mapping.
#ifdef VA_SRC_BT2020
        if (matrix(f) == SWS_CS_BT2020) flags = VA_SRC_BT2020;
#endif
        // Place just the scaled picture at the origin. Do not rely on the
        // driver clearing the rest of its drawable for letterboxed content.
        auto status = vaSyncSurface(va, id);
        if (status == VA_STATUS_SUCCESS)
            status = vaPutSurface(va, id, backing, 0, 0, f.width, f.height,
                                  0, 0, w, h, nullptr, 0, flags);
        XSync(d, False);
        if (status != VA_STATUS_SUCCESS || errors != NativeVideo::xErrorCount()) {
            std::fprintf(stderr, "[ParkVideo] va_present_failed status=%d x_errors=%u\n",
                         status, NativeVideo::xErrorCount() - errors);
            return false;
        }
        return true;
    }
    void copyToViewer(int w, int h) {
        const int x = (PARK_WIDTH - w) / 2, y = (PARK_HEIGHT - h) / 2;
        if (w < PARK_WIDTH || h < PARK_HEIGHT) {
            if (x) XFillRectangle(d, pix, gc, 0, 0, x, PARK_HEIGHT);
            if (y) XFillRectangle(d, pix, gc, 0, 0, PARK_WIDTH, y);
            if (x + w < PARK_WIDTH) XFillRectangle(d, pix, gc, x+w, 0, PARK_WIDTH-x-w, PARK_HEIGHT);
            if (y + h < PARK_HEIGHT) XFillRectangle(d, pix, gc, 0, y+h, PARK_WIDTH, PARK_HEIGHT-y-h);
        }
        XCopyArea(d, backing, pix, gc, 0, 0, w, h, x, y);
    }
    bool software(const AVFrame& f, int w, int h) {
        if (!f.data[0] || !sws_isSupportedInput(AVPixelFormat(f.format))) return false;
        scale = sws_getCachedContext(scale, f.width, f.height, AVPixelFormat(f.format),
                                     w, h, AV_PIX_FMT_BGR0, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scale) return false;
        const auto* coeff = sws_getCoefficients(matrix(f));
        if (sws_setColorspaceDetails(scale, coeff, f.color_range == AVCOL_RANGE_JPEG,
                                     coeff, 1, 0, 1<<16, 1<<16) < 0) return false;
        const int stride = PARK_WIDTH * 4;
        pixels.assign(stride * PARK_HEIGHT + 64, 0);
        uint8_t* dst[] = {pixels.data() + (PARK_HEIGHT-h)/2*stride + (PARK_WIDTH-w)/2*4, nullptr, nullptr, nullptr};
        int lines[] = {stride, 0, 0, 0};
        if (sws_scale(scale, f.data, f.linesize, 0, f.height, dst, lines) != h) return false;
        auto* image = XCreateImage(d, DefaultVisual(d, DefaultScreen(d)), 24, ZPixmap,
                                   0, reinterpret_cast<char*>(pixels.data()), PARK_WIDTH, PARK_HEIGHT, 32, stride);
        if (!image) return false;
        XPutImage(d, pix, gc, image, 0, 0, 0, 0, PARK_WIDTH, PARK_HEIGHT);
        image->data = nullptr;
        XDestroyImage(image);
        return true;
    }
    bool upload(const AVFrame& f, const NativeVideo& output) {
        if (f.width < 1 || f.height < 1 || f.width > 8192 || f.height > 8192) return false;
        const double sar = f.sample_aspect_ratio.num > 0 && f.sample_aspect_ratio.den > 0 ?
                           av_q2d(f.sample_aspect_ratio) : 1.;
        const double aspect = f.width * sar / f.height;
        if (aspect < .1 || aspect > 10) return false;
        const int w = std::min<int>(PARK_WIDTH, int(PARK_HEIGHT * aspect + .5));
        const int h = std::min<int>(PARK_HEIGHT, int(PARK_WIDTH / aspect + .5));
        auto format = AVPixelFormat(f.format);
        const char* path = "software";
        std::shared_ptr<AVFrame> copy;
        if (format == AV_PIX_FMT_VAAPI) {
            if (!f.hw_frames_ctx || !f.hw_frames_ctx->data) return false;
            const auto* frames = reinterpret_cast<const AVHWFramesContext*>(f.hw_frames_ctx->data);
            const auto* device = frames->device_ctx;
            // data[3] holds an integer handle. Surface zero is valid.
            const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(f.data[3]));
            if (frames->format != AV_PIX_FMT_VAAPI || id == VA_INVALID_SURFACE ||
                !device || device->type != AV_HWDEVICE_TYPE_VAAPI || !device->hwctx) return false;
            auto va = static_cast<const AVVAAPIDeviceContext*>(device->hwctx)->display;
            const auto* native = output.device();
            format = frames->sw_format;
            if (!readback) {
                const char* render = std::getenv("ALLPLAY_RENDER");
                const bool direct = va && native && native->data == reinterpret_cast<const uint8_t*>(device) &&
                    (!render || std::strcmp(render, "download")) &&
                    (format == AV_PIX_FMT_NV12 || format == AV_PIX_FMT_P010LE);
                if (!direct || !accelerated(f, va, id, w, h)) {
                    readback = true;
                    reported = false;
                    std::fprintf(stderr, "[ParkVideo] display_fallback=download va_attempted=%d\n", int(direct));
                }
            }
            path = readback ? "vaapi-download" : "vaapi-pixmap";
            if (readback) {
                copy = NativeVideo::download(&f);
                if (!copy) {
                    std::fputs("[ParkVideo] va_download_failed\n", stderr);
                    return false;
                }
            }
        }
        const auto errors = NativeVideo::xErrorCount();
        if (f.format == AV_PIX_FMT_VAAPI && !copy) copyToViewer(w, h);
        else if (!software(copy ? *copy : f, w, h)) return false;
        XSync(d, False);
        if (errors != NativeVideo::xErrorCount()) {
            lost = true;
            return false;
        }
        if (!reported) {
            const char* name = av_get_pix_fmt_name(format);
            std::fprintf(stderr, "[ParkVideo] display=%s format=%s src=%dx%d scaled=%dx%d canvas=%dx%d "
                         "matrix=%d range=%d backing=%lu\n", path, name ? name : "unknown",
                         f.width, f.height, w, h, PARK_WIDTH, PARK_HEIGHT, matrix(f), int(f.color_range), backing);
            reported = true;
        }
        return true;
    }
    void send(int mode, uint64_t deadline, const ParkState& p) {
        XEvent ev{};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = win;
        ev.xclient.message_type = notify;
        ev.xclient.format = 32;
        auto* m = ev.xclient.data.l;
        m[0] = pix;
        m[1] = uint32_t(deadline);
        m[2] = mode;
        m[3] = millis(p.position);
        m[4] = millis(p.duration);
        const auto errors = NativeVideo::xErrorCount();
        bool sent = XSendEvent(d, win, False, NoEventMask, &ev);
        XSync(d, False);
        if (!sent || errors != NativeVideo::xErrorCount()) lost = true;
        lastMode = mode;
        lastDeadline = deadline;
    }
    void hide() {
        if (lastMode != PARK_HIDE && !lost) send(PARK_HIDE, 0, {});
        lastMode = PARK_HIDE;
        lastDeadline = 0;
        reported = readback = false;
        last.reset();
    }
    void detach() {
        hide();
        win = pix = None;
    }
};

ParkDisplay::ParkDisplay(std::shared_ptr<ParkPlayer> p, VehicleInputs& i, NativeVideo& v)
    : player(std::move(p)), inputs(i), output(v) {}
ParkDisplay::~ParkDisplay() {
    inputs.parkView(false);
    if (surface) surface->hide();
}

bool ParkDisplay::action(std::string_view key, int a, int b) {
    if (key == "parkview") {
        if (a <= 0 || b <= 0) {
            visibleUntil = 0;
            inputs.parkView(false);
            if (surface) surface->detach();
            return true;
        }
        if (!surface || surface->lost || surface->win != Window(a) || surface->pix != Pixmap(b)) {
            visibleUntil = 0;
            inputs.parkView(false);
            if (surface) surface->detach();
            auto* d = output.parkConnection();
            if (!d) return true;
            if (!surface) surface.reset(new Surface(d));
            if (!surface->bind(a, b)) return true;
        }
        visibleUntil = nowMs() + 1100;
        inputs.parkView(true);
    } else if (key == "parkctl") {
        if (a == PARK_CLOSE) {
            if (player->failureNotice()) inputs.parkView(false);
            player->stop();
            return true;
        }
        if (!player->allowed()) return true;
        const auto p = player->state();
        if (!p.active) return true;
        if (a == PARK_TOGGLE) player->play(!p.playWhenReady);
        if (a == PARK_SEEK && p.duration > 0 && b >= 0 && b <= 10000)
            player->seek(p.duration * (b / 10000.));
        if (a == PARK_BACK || a == PARK_FORWARD) {
            double pos = std::max(0., p.position + (a == PARK_BACK ? -15 : 15));
            player->seek(p.duration > 0 ? std::min(pos, p.duration) : pos);
        }
    } else return false;
    return true;
}

bool ParkDisplay::update() {
    if (!surface || !surface->win) return false;
    auto revoke = [&] {
        inputs.parkView(false);
        surface->detach();
        return false;
    };
    if (surface->lost || nowMs() >= visibleUntil) return revoke();
    const auto p = player->state();
    if (!p.active && player->failureNotice()) {
        if (surface->lastMode != PARK_ERROR || surface->lastDeadline != inputs.parkDeadline())
            surface->send(PARK_ERROR, inputs.parkDeadline(), {});
        if (surface->lost) return revoke();
        return false;
    }
    if (!p.active || !p.visible || !player->allowed()) {
        surface->hide();
        if (surface->lost) return revoke();
        return false;
    }
    const auto frame = player->frame();
    int mode = frame ? (p.playing ? PARK_PLAYING : PARK_PAUSED) :
                       (p.prepared && !p.playWhenReady ? PARK_READY : PARK_LOADING);
    const auto deadline = inputs.parkDeadline();
    if (frame != surface->last || surface->lastMode != mode || deadline != surface->lastDeadline) {
        if (frame && frame != surface->last && !surface->upload(*frame, output)) {
            if (surface->lost) return revoke();
            std::fputs("[ParkVideo] video=conversion_failed\n", stderr);
            player->stop();
            surface->hide();
            return false;
        }
        // The sender's lease travels with the picture. Never extend it just
        // because the phone is still sending frames.
        if (!player->allowed() || deadline <= nowMs() || !player->state().active) {
            surface->hide();
            return false;
        }
        surface->last = frame;
        surface->send(mode, deadline, p);
        if (surface->lost) return revoke();
    }
    return true;
}
} // namespace allplay
