// Loopback receiver for the simulated phone and CarPlayView tests.
// AllPlay owns the network/decoder threads. Only the pump writes stdout.
#include "airplay/server.h"
#include "receiver_touch.h"
#include "audio_output.h"
#include "media/ffmpeg_decoder.h"
#include "posix/posix.h"
#define CARPLAY_CONTROLS_CAIRO
#include "carplay_controls.h"
extern "C" {
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace allplay::posix {
// The POSIX factory table requires this symbol. Discovery is disabled.
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Receiver = core::airplay::Receiver;
using Frame = std::shared_ptr<AVFrame>;
volatile sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

struct Picture {
    Frame frame;
    uint64_t number = 0;
    Clock::time_point decoded;
    bool error = false;
};

class Video final : public core::IVideoOutput {
    using Decoder = allplay::FfmpegVideoDecoder;
    std::mutex mutex;
    Decoder decoder;
    Picture latest;

    void notify() {
        // A slow viewer can skip frames but must never block the decoder.
        eventfd_write(ready, 1);
    }
public:
    const int ready = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ~Video() override { if (ready >= 0) close(ready); }

    void configure(core::VideoCodec codec, int, int, const std::vector<uint8_t>& data) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto action = decoder.configure(codec, data);
        if (action == Decoder::Action::Unchanged && !latest.error) return;
        latest.frame.reset();
        latest.error = action == Decoder::Action::Failed;
        notify();
    }
    bool feedAnnexB(const uint8_t* bytes, size_t length) override {
        std::lock_guard<std::mutex> lock(mutex);
        bool copied = true;
        bool ok = decoder.decode(bytes, length, [&](const AVFrame* input) {
            Frame ref(av_frame_clone(input), [](AVFrame* f) { av_frame_free(&f); });
            if (!ref) { copied = false; return; }
            latest = {std::move(ref), latest.number + 1, Clock::now(), false};
            notify();
        });
        return ok && copied;
    }
    void reset() override {
        std::lock_guard<std::mutex> lock(mutex);
        decoder.reset(); // Reference-chain recovery may keep the displayed picture.
    }
    void flush() override {
        std::lock_guard<std::mutex> lock(mutex);
        decoder.reset();
        latest.frame.reset();
        latest.error = false;
        notify();
    }
    Picture snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return latest;
    }
};

using Rect = allplay::TouchRect;

Rect fit(int width, const AVFrame& f) {
    // Insets clear the handle, lock, system bar and both wide viewport crops.
    Rect box = width == CARPLAY_NARROW ? Rect{136, 222, 1024, 576} : Rect{220, 180, 1536, 864};
    double scale = std::min(double(box.w) / f.width, double(box.h) / f.height);
    int w = std::max(2, int(f.width * scale) & ~1);
    int h = std::max(2, int(f.height * scale) & ~1);
    return {box.x + (box.w-w)/2, box.y + (box.h-h)/2, w, h};
}

enum class Page { Waiting, Connecting, Video, Error };

struct Canvas {
    static constexpr const char* waiting = "Waiting for simulated phone";
    SwsContext* scaler = nullptr;
    std::vector<uint8_t> bytes;
    size_t offset = 0;
    Rect image;
    const bool preview = std::getenv("CARPLAY_PREVIEW") != nullptr;
    ~Canvas() { sws_freeContext(scaler); }

    bool render(int width, bool locked, Page page, const AVFrame* f) {
        const int height = width == CARPLAY_NARROW ? CARPLAY_HEIGHT : CARPLAY_WIDE_HEIGHT;
        bytes.resize(4 + size_t(width)*height*4);
        for (int i = 0; i < 4; ++i) bytes[i] = uint8_t(width >> (8*i));
        offset = 0;
        image = {};
        uint8_t* pixels = bytes.data()+4;
        auto* surface = cairo_image_surface_create_for_data(pixels, CAIRO_FORMAT_RGB24,
                                                             width, height, width*4);
        auto* c = cairo_create(surface);
        cairo_set_source_rgb(c, 16/255., 24/255., 35/255.);
        cairo_paint(c);
        if (!preview) carplay_draw_controls(c, width, locked);
        if (page != Page::Video) {
            const int x = width/2, y = carplay_content_height(width)/2;
            cairo_set_source_rgb(c, .36, .92, .84);
            carplay_label(c, "AllPlay", x, y-42, 74, true);
            cairo_set_source_rgb(c, .87, .92, .99);
            const char* status = page == Page::Error ? "Video decoder unavailable" :
                                 page == Page::Connecting ? "Connecting..." : waiting;
            carplay_label(c, status, x, y+55, 32, false);
        }
        bool ok = cairo_status(c) == CAIRO_STATUS_SUCCESS;
        cairo_destroy(c);
        cairo_surface_flush(surface);
        cairo_surface_destroy(surface);
        if (!ok || page != Page::Video) return ok;
        image = fit(width, *f);
        scaler = sws_getCachedContext(scaler, f->width, f->height, AVPixelFormat(f->format),
                                      image.w, image.h, AV_PIX_FMT_BGR0, SWS_BILINEAR,
                                      nullptr, nullptr, nullptr);
        if (!scaler) return false;
        uint8_t* out[4] = {pixels + (image.y*width + image.x)*4};
        int stride[4] = {width*4};
        return sws_scale(scaler, f->data, f->linesize, 0, f->height, out, stride) == image.h;
    }
};

struct Pump {
    Receiver& rx;
    Video& video;
    allplay::TouchInput touch{};
    Canvas canvas{};
    std::string input{};
    int width = CARPLAY_NARROW;
    bool locked = false;
    unsigned layout = 1, rendering = 0;
    Page rendered = Page::Waiting;
    uint64_t frame = 0, first = 0, written = 0;
    long long age = 0;
    Clock::time_point refresh{}, decoded{};
    bool measure = false;

    ~Pump() { touch.reset(rx); }

    void event(const std::string& line) {
        char command[16], tail;
        int a, b;
        if (std::sscanf(line.c_str(), "%15s %d %d %c", command, &a, &b, &tail) != 3) return;
        const std::string_view action(command);
        if ((action == "layout" && (a == CARPLAY_NARROW || a == CARPLAY_WIDE) &&
             (b == 0 || b == 1)) || action == "viewport") {
            touch.reset(rx);
            ++layout; // Also refresh immediately when a replacement view announces itself.
            if (action == "layout") { width = a; locked = b; }
        } else {
            touch.input(rx, action, a, b);
        }
    }

    int run() {
        if (fcntl(1, F_SETFL, fcntl(1, F_GETFL) | O_NONBLOCK) == -1) return 1;
        bool active = false;
        while (!stopping) {
            const bool connected = rx.sessionActive();
            auto pic = video.snapshot();
            if (active && !connected) {
                std::fprintf(stderr, "video decoded=%llu written=%llu mean_decode_to_pipe_us=%lld\n",
                             (unsigned long long)(pic.number-first), (unsigned long long)written,
                             written ? age / (long long)written : 0);
                first = pic.number;
                written = age = 0;
                measure = false;
                ++layout;
            }
            active = connected;
            Page page = !active ? (rx.connecting() ? Page::Connecting : Page::Waiting) :
                        pic.error ? Page::Error : pic.frame ? Page::Video : Page::Connecting;
            if (page != Page::Video) touch.reset(rx);
            if (canvas.offset == canvas.bytes.size()) {
                bool fresh = page == Page::Video && frame != pic.number;
                if (fresh || rendered != page || rendering != layout || Clock::now() >= refresh) {
                    if (!canvas.render(width, locked, page, pic.frame.get())) {
                        std::fputs("Cannot render AllPlay frame\n", stderr);
                        return 1;
                    }
                    if (fresh) {
                        frame = pic.number;
                        decoded = pic.decoded;
                    }
                    measure = fresh;
                    rendering = layout;
                    rendered = page;
                    refresh = Clock::now() + 2s; // Heartbeat on static video and waiting pages.
                }
            }

            // Never replace a partly written frame. Keep consuming input while the
            // pipe is full, and pick up only the newest AVFrame at the next boundary.
            pollfd fds[] = {{0, POLLIN, 0}, {video.ready, POLLIN, 0},
                            {1, short(canvas.offset < canvas.bytes.size() ? POLLOUT : 0), 0}};
            if (poll(fds, 3, 50) < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            if (fds[0].revents) {
                char buf[1024];
                ssize_t n = read(0, buf, sizeof buf);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                input.append(buf, size_t(n));
                size_t end;
                while ((end = input.find('\n')) != std::string::npos) {
                    event(input.substr(0, end));
                    input.erase(0, end+1);
                }
                if (input.size() > 128) return 1;
            }
            if (fds[1].revents) {
                eventfd_t count;
                eventfd_read(video.ready, &count);
            }
            if (fds[2].revents & (POLLERR | POLLHUP | POLLNVAL)) return 1;
            if (!(fds[2].revents & POLLOUT)) continue;
            ssize_t n = write(1, canvas.bytes.data()+canvas.offset, canvas.bytes.size()-canvas.offset);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) return 1;
            canvas.offset += size_t(n);
            if (canvas.offset == canvas.bytes.size()) {
                if (rendering == layout && rendered == page) touch.image = canvas.image;
                if (measure) {
                    ++written;
                    age += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-decoded).count();
                }
            }
        }
        return 0;
    }
};

int receive(const char* state) {
    Video video;
    auto audio = makeAudioOutput(std::getenv("ALLPLAY_AUDIO_DEVICE"),
                                 std::getenv("ALLPLAY_PROMPT_DEVICE"));
    if (video.ready < 0) { perror("eventfd"); return 1; }
    core::airplay::ReceiverConfig cfg;
    cfg.ifname = "lo";
    cfg.bindAddr = "::ffff:127.0.0.1";
    cfg.port = 0;
    cfg.enableAvahi = false;
    cfg.mfiDir.clear();
    cfg.stateDir = state;
    cfg.video = &video;
    cfg.audio = audio.get();
    cfg.width = 1280;
    cfg.height = 720;
    cfg.fps = 30;
    Receiver rx;
    std::string err;
    if (!rx.start(cfg, allplay::posix::makePlatformServices(), &err)) {
        std::fprintf(stderr, "AllPlay startup failed: %s\n", err.c_str());
        return 1;
    }
    Pump pump{rx, video};
    return pump.run();
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--check")) {
        // No network, display, identity, or audio device access.
        std::printf("avcodec=%u swscale=%u cairo=%s\n", avcodec_version(), swscale_version(),
                    cairo_version_string());
        return avcodec_find_decoder(AV_CODEC_ID_H264) && avcodec_find_decoder(AV_CODEC_ID_AAC) ? 0 : 1;
    }
    if (argc != 1) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    char dir[] = "/tmp/allplay-lab-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    int result = receive(dir);
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    if (error) std::fprintf(stderr, "Cannot clean test state: %s\n", error.message().c_str());
    return result;
}
