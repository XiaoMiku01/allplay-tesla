// Linux only. Include the real Canvas, discard the receiver entry point and
// unused sections at link time. The test never opens a display or a connection.
#define main receiver_main
#include "receiver.cpp"
#undef main

#include <array>

namespace {
Frame picture(int width, int height, AVPixelFormat format, int seed) {
    Frame frame(av_frame_alloc(), [](AVFrame* p) { av_frame_free(&p); });
    if (!frame) std::abort();
    frame->width = width;
    frame->height = height;
    frame->format = format;
    if (av_frame_get_buffer(frame.get(), 64) < 0) std::abort();
    // Distinct luma, chroma and row patterns expose bad slice boundaries.
    for (int plane = 0; plane < (format == AV_PIX_FMT_NV12 ? 2 : 3); ++plane) {
        const int w = plane && format != AV_PIX_FMT_NV12 ? width / 2 : width;
        const int h = plane ? height / 2 : height;
        for (int y = 0; y < h; ++y) {
            auto* row = frame->data[plane] + y * frame->linesize[plane];
            for (int x = 0; x < w; ++x)
                row[x] = uint8_t((x * 13) ^ (y * 31) ^ (plane * 59) ^ (seed * 23));
        }
    }
    return frame;
}

struct Checks {
    std::array<Canvas, 4> reused;
    int steps = 0;

    void render(Page page, const AVFrame* input, bool split, uint32_t flags) {
        ++steps;
        // A fresh serial canvas always draws the status page and clears margins.
        Canvas reference;
        setenv("ALLPLAY_SCALE_THREADS", "1", 1);
        if (!reference.render(page, input, split, flags) || reference.target) std::abort();
        const bool full = input && input->width * nativeContent.h == input->height * nativeContent.w;
        const char* modes[] = {"1", "2", "3", "4"};
        for (size_t i = 0; i < reused.size(); ++i) {
            auto& canvas = reused[i];
            setenv("ALLPLAY_SCALE_THREADS", modes[i], 1);
            canvas.offset = canvas.bytes.size();
            if (!canvas.render(page, input, split, flags) || canvas.offset != 0 ||
                (input && bool(canvas.target) != (full && i != 0))) {
                std::fprintf(stderr, "Unexpected render path at step %d, threads=%s\n", steps, modes[i]);
                std::exit(1);
            }
            if (canvas.bytes.size() != reference.bytes.size()) std::abort();
            if (canvas.bytes != reference.bytes) {
                const auto first = std::mismatch(canvas.bytes.begin(), canvas.bytes.end(),
                                                 reference.bytes.begin());
                const auto at = size_t(first.first - canvas.bytes.begin());
                std::fprintf(stderr, "Step %d threads=%s, %dx%d format=%d byte=%zu got=%u expected=%u\n",
                             steps, modes[i], input ? input->width : 0, input ? input->height : 0,
                             input ? input->format : -1, at, unsigned(*first.first), unsigned(*first.second));
                std::exit(1);
            }
        }
    }

    void status(Page page) {
        render(page, nullptr, false, 0);
        render(page, nullptr, false, CARPLAY_STATUS_FRAME); // Same image, new header.
    }
    void video(int w, int h, AVPixelFormat format, bool split = false) {
        auto frame = picture(w, h, format, steps);
        render(Page::Video, frame.get(), split, CARPLAY_DECODE_SOFTWARE);
    }
};

void workerFrames() {
    const int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) std::abort();
    unsetenv("ALLPLAY_SYNC_RENDER");
    setenv("ALLPLAY_SCALE_THREADS", "4", 1);
    Canvas canvas;
    {
        CanvasWorker worker(canvas, fd);
        for (int i = 0; i < 6; ++i) {
            const bool split = i % 2;
            auto input = picture(split ? 1188 : 1280, split ? 1028 : 720,
                                 i % 3 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P, i);
            Canvas reference;
            if (!reference.render(Page::Video, input.get(), split, CARPLAY_DECODE_SOFTWARE) ||
                !worker.start(input, split, CARPLAY_DECODE_SOFTWARE)) std::abort();
            input.reset(); // The worker keeps the frame alive through conversion.
            pollfd done{fd, POLLIN, 0};
            eventfd_t count;
            if (poll(&done, 1, 5000) != 1 || eventfd_read(fd, &count) || count != 1 ||
                worker.status() != CanvasWorker::Status::Ready || canvas.offset ||
                canvas.bytes != reference.bytes) std::abort();
        }
        // Destruction must join an outstanding conversion before releasing the canvas.
        if (!worker.start(picture(1280, 720, AV_PIX_FMT_NV12, 9), false, 0)) std::abort();
    }
    setenv("ALLPLAY_SYNC_RENDER", "1", 1);
    CanvasWorker sync(canvas, fd);
    if (sync.start(picture(1280, 720, AV_PIX_FMT_NV12, 10), false, 0)) std::abort();
    close(fd);
    std::puts("PASS asynchronous canvas ownership, reuse, shutdown and synchronous override");
}
} // namespace

int main() {
    Checks test;
    for (const auto format : {AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12}) {
        test.video(1280, 720, format);
        test.video(1280, 720, format, true);
        test.video(1920, 1080, format);
        test.status(Page::Waiting);
        test.video(1920, 1080, format);
        test.video(1188, 1028, format, true);
        test.video(1188, 1028, format, true);
        test.status(Page::Connecting);
        test.video(1188, 1028, format, true);
        test.video(1024, 768, format); // Vertical black bars.
        test.video(1024, 768, format);
        test.status(Page::Error);
        test.video(1024, 768, format);
        test.video(1280, 540, format); // Horizontal black bars.
        test.video(1180, 1020, format, true);
        test.video(1920, 1080, format);
    }
    std::printf("PASS %d Canvas renders x 1/2/3/4 threads, all headers and pixels byte-identical\n",
                test.steps);
    workerFrames();
}
