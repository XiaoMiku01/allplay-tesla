// Offscreen test for 180 H.264 or HEVC testsrc2 frames at 60 Hz, without B frames.
// Each record is a big-endian u32 length and either avcC/hvcC (first) or one AnnexB AU.
// ALLPLAY_RENDER=download tests VA readback without requiring X11 pixmap presentation.
#include "native_video.h"
#include "media/ffmpeg_decoder.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int frames = 180, viewerFrames = frames / 3, sampleInterval = 20;

bool readRecord(std::istream& in, std::vector<uint8_t>& bytes) {
    uint8_t header[4];
    if (!in.read(reinterpret_cast<char*>(header), sizeof header)) return false;
    uint32_t length = 0;
    for (auto byte : header) length = (length << 8) | byte;
    if (!length || length >= 4 * 1024 * 1024) return false;
    bytes.resize(length);
    return bool(in.read(reinterpret_cast<char*>(bytes.data()), length));
}

struct Target {
    NativeVideo& video;
    const int width, height;
    Display* x = nullptr;
    Window window = None;
    Pixmap pixmap = None;
    Atom notify = None;
    std::vector<unsigned long> previous;
    int samples = 0, changed = 0;

    Target(NativeVideo& v, int w, int h) : video(v), width(w), height(h) {}
    ~Target() {
        video.detach();
        closeViewer();
    }

    void closeViewer() {
        // Closing this client destroys its resources and releases its XID range.
        // The receiver and decoder stay alive throughout all three viewers.
        if (x) XCloseDisplay(x);
        x = nullptr;
        window = pixmap = None;
        previous.clear();
    }

    bool createViewer() {
        x = XOpenDisplay(nullptr);
        if (!x || DefaultDepth(x, DefaultScreen(x)) != 24) return false;
        window = XCreateSimpleWindow(x, DefaultRootWindow(x), 0, 0, 1180, 940, 0, 0, 0);
        pixmap = XCreatePixmap(x, window, width, height, 24);
        GC gc = XCreateGC(x, pixmap, 0, nullptr);
        XSetForeground(x, gc, 0);
        XFillRectangle(x, pixmap, gc, 0, 0, width, height);
        XFreeGC(x, gc);
        notify = XInternAtom(x, "_ALLPLAY_FRAME_V1", True);
        XSync(x, False); // The renderer uses a second X connection.
        return notify && window && pixmap;
    }

    bool open() {
        if (!createViewer() || !video.attach(window, pixmap)) return false;

        // The negotiated pixmap is fixed even if the viewer starts with a
        // legacy window, expands, or restarts while already maximized.
        XResizeWindow(x, window, 1920, 1180);
        auto rejects = [&](int w, int h) {
            Pixmap wrong = XCreatePixmap(x, window, w, h, 24);
            XSync(x, False);
            bool rejected = !video.attach(window, wrong);
            XFreePixmap(x, wrong);
            return rejected;
        };
        const int otherWidth = width == 1180 ? 1920 : 1180;
        const int otherHeight = height == 1020 ? 1080 : 1020;
        return rejects(1920, 1180) && rejects(otherWidth, otherHeight) &&
               rejects(otherWidth, height) && rejects(width, otherHeight) &&
               video.attach(window, pixmap);
    }

    bool restart(bool detachFirst) {
        const auto old = pixmap;
        if (detachFirst) video.detach();
        // First reproduce an abrupt viewer restart with exactly the same XID.
        // Xorg may need a moment to release the old client's slot. After an
        // explicit detach either a reused or a new XID must work.
        for (int attempt = 0; attempt < 3; ++attempt) {
            closeViewer();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (!createViewer()) return false;
            if (detachFirst || pixmap == old) break;
        }
        std::printf("viewer restart detached=%d old_pixmap=%lu pixmap=%lu reused=%d\n",
                    detachFirst, old, pixmap, pixmap == old);
        if (!detachFirst && pixmap != old) {
            std::fputs("X server did not reuse the original pixmap ID\n", stderr);
            return false;
        }
        return video.attach(window, pixmap);
    }

    bool notified(bool split, CarplayCodec codec) {
        XSync(x, False);
        XEvent event{};
        const auto& msg = event.xclient;
        return XCheckTypedWindowEvent(x, window, ClientMessage, &event) &&
               msg.send_event && msg.message_type == notify && msg.format == 32 &&
               msg.data.l[0] == long(pixmap) && msg.data.l[1] == 1 && msg.data.l[2] == split &&
               msg.data.l[3] == (CARPLAY_DIRECT_CLOCK | codec) &&
               !XCheckTypedWindowEvent(x, window, ClientMessage, &event);
    }

    bool recordSample(std::vector<unsigned long>& pixels) {
        if (std::all_of(pixels.begin(), pixels.end(), [&](auto p){ return p == pixels.front(); }))
            return false;
        if (!previous.empty() && previous != pixels) ++changed;
        previous.swap(pixels);
        ++samples;
        return true;
    }

    bool sampleDownload(const AVFrame& frame) {
        // The synthetic clips are 8-bit 4:2:0. Compare the central luma strip
        // independently of the driver's choice of planar or interleaved chroma.
        if ((frame.format != AV_PIX_FMT_NV12 && frame.format != AV_PIX_FMT_YUV420P) ||
            frame.linesize[0] < width) return false;
        std::vector<unsigned long> pixels;
        for (int y = height / 2 - 2; y < height / 2 + 2; ++y) {
            const auto* row = frame.data[0] + y * frame.linesize[0];
            pixels.insert(pixels.end(), row, row + width);
        }
        return recordSample(pixels);
    }

    bool sample() {
        constexpr int rows = 4;
        auto* image = XGetImage(x, pixmap, 0, (height - rows) / 2,
                                width, rows, AllPlanes, ZPixmap);
        if (!image) return false;
        std::vector<unsigned long> pixels;
        pixels.reserve(width * rows);
        int bright = 0;
        for (int y = 0; y < rows; ++y) {
            for (int col = 0; col < width; ++col) {
                auto rgb = XGetPixel(image, col, y) & 0xffffffUL;
                if (rgb & 0xe0e0e0UL) ++bright;
                pixels.push_back(rgb);
            }
        }
        XDestroyImage(image);
        if (bright < width * rows / 4) return false;
        // A hard-coded 1180x1020 blit could pass the center-strip test but
        // leave the wide test pattern's bottom-right color bar untouched.
        if (previous.empty()) {
            auto* corner = XGetImage(x, pixmap, width - 1, height - 1, 1, 1, AllPlanes, ZPixmap);
            if (!corner) return false;
            const bool painted = (XGetPixel(corner, 0, 0) & 0xffffffUL) != 0;
            XDestroyImage(corner);
            if (!painted) return false;
        }
        return recordSample(pixels);
    }
};

void report(const char* label, std::vector<double>& values) {
    if (values.empty()) return;
    std::sort(values.begin(), values.end());
    double mean = std::accumulate(values.begin(), values.end(), 0.0) / values.size();
    std::printf("%s mean_ms=%.3f p95_ms=%.3f\n", label, mean, values[(values.size()*95-1)/100]);
}

int fail(const char* message) {
    std::fprintf(stderr, "FAIL native video %s\n", message);
    return 1;
}
} // namespace

int main(int argc, char** argv) {
    const auto* usage = "usage: test-native-video [--wide] [--hevc] video-test.bin";
    bool wide = false, hevc = false;
    for (int i = 1; i < argc - 1; ++i) {
        if (!wide && !std::strcmp(argv[i], "--wide")) wide = true;
        else if (!hevc && !std::strcmp(argv[i], "--hevc")) hevc = true;
        else return fail(usage);
    }
    if (argc < 2 || argv[argc - 1][0] == '-') return fail(usage);
    const char* mode = std::getenv("ALLPLAY_RENDER");
    const bool downloadOnly = mode && !std::strcmp(mode, "download");
    const auto codec = hevc ? core::VideoCodec::HEVC : core::VideoCodec::H264;
    const auto tag = hevc ? CARPLAY_CODEC_HEVC : CARPLAY_CODEC_H264;
    const int width = wide ? 1920 : 1180, height = wide ? 1080 : 1020;
    std::ifstream in(argv[argc - 1], std::ios::binary);
    std::vector<uint8_t> bytes;
    if (!readRecord(in, bytes)) return fail("missing or invalid codec configuration record");

    NativeVideo video(width, height); // XInitThreads precedes the test display.
    if (!video.device()) return fail("no native VAAPI device");
    Target target(video, width, height);
    if (!downloadOnly && !target.open()) return fail("cannot attach unmapped 24-bit X11 target");
    allplay::FfmpegVideoDecoder decoder;
    decoder.setHardwareDevice(video.device(), video.supportsHevc());
    if (hevc && !decoder.canDecodeHevc()) return fail("no FFmpeg VAAPI HEVC decoder");
    if (decoder.configure(codec, bytes) != allplay::FfmpegVideoDecoder::Action::Rebuilt ||
        decoder.codec() != codec) return fail("decoder configuration");

    std::shared_ptr<AVFrame> last(av_frame_alloc(), [](AVFrame* f){ av_frame_free(&f); });
    if (!last) return fail("frame allocation");
    std::shared_ptr<AVFrame> copy;
    int downloads = 0;
    auto download = [&] {
        copy = NativeVideo::download(last.get());
        if (!copy || !copy->data[0] || copy->format == AV_PIX_FMT_VAAPI ||
            copy->width != width || copy->height != height) return false;
        ++downloads;
        return true;
    };
    int decoded = 0, presented = 0, notified = 0, previousChanges = 0;
    std::vector<double> decodeMs, presentMs, totalMs;
    auto start = Clock::now();
    for (int i = 0; i < frames; ++i) {
        if (!readRecord(in, bytes)) break;
        std::this_thread::sleep_until(start + std::chrono::nanoseconds(i * 1000000000LL / 60));
        auto before = Clock::now();
        int outputs = 0;
        bool ok = decoder.decode(bytes.data(), bytes.size(), [&](const AVFrame* f) {
            ++outputs;
            if (f->format != AV_PIX_FMT_VAAPI || !f->hw_frames_ctx ||
                f->width != width || f->height != height) return;
            av_frame_unref(last.get());
            if (av_frame_ref(last.get(), f) == 0) ++decoded;
        });
        auto ready = Clock::now();
        if (!ok || outputs != 1 || decoded != i+1) break;
        const bool split = wide && i >= viewerFrames && i < 2 * viewerFrames;
        if (downloadOnly) {
            if (!download()) break;
        } else {
            if (!video.present(last.get(), true, split, 0, nullptr, tag)) break;
            ++presented;
        }
        auto shown = Clock::now();
        if (!downloadOnly) {
            if (!target.notified(split, tag)) break;
            ++notified;
        }
        using Ms = std::chrono::duration<double, std::milli>;
        decodeMs.push_back(Ms(ready-before).count());
        presentMs.push_back(Ms(shown-ready).count());
        totalMs.push_back(Ms(Clock::now()-before).count());
        if ((i+1) % sampleInterval == 0 &&
            !(downloadOnly ? target.sampleDownload(*copy) : target.sample())) break;
        if ((i+1) % viewerFrames == 0) {
            const int changes = target.changed - previousChanges;
            std::printf("viewer frames=%d-%d changes=%d\n", i+2-viewerFrames, i+1, changes);
            if (!changes) return fail("rendered test pattern stayed static");
            previousChanges = target.changed;
            if (!downloadOnly && i+1 < frames && !target.restart(i+1 == 2 * viewerFrames))
                return fail("cannot reattach restarted viewer");
        }
    }

    video.detach();
    if (!downloadOnly && last->hw_frames_ctx) download();
    const bool downloaded = downloads == (downloadOnly ? frames : 1);
    std::printf("va_frames=%d direct=%d notified=%d samples=%d changed=%d download=%s %dx%d "
                "codec=%s downloads=%d\n",
                decoded, presented, notified, target.samples, target.changed,
                downloaded ? "ok" : "failed", copy ? copy->width : 0, copy ? copy->height : 0,
                hevc ? "hevc" : "h264", downloads);
    report("decode", decodeMs);
    report(downloadOnly ? "download" : "present", presentMs);
    report(downloadOnly ? "decode_to_download" : "decode_to_notification", totalMs);
    if (decoded != frames || (!downloadOnly && (presented != frames || notified != frames)) ||
        target.samples != frames / sampleInterval || !target.changed || !downloaded)
        return fail("incomplete VAAPI, pixmap, notification or download result");
    if (in.peek() != std::char_traits<char>::eof() || in.bad()) return fail("unexpected trailing data");
    std::puts(downloadOnly ? "PASS native VAAPI readback" : "PASS native VAAPI and offscreen X11 video");
    return 0;
}
