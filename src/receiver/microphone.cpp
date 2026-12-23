#include "microphone.h"

#include <alsa/asoundlib.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

class Microphone final : public core::IAudioInput {
    snd_pcm_t* pcm = nullptr;

    void close() {
        if (!pcm) return;
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
        pcm = nullptr;
    }

    bool fail(const char* operation, int error) {
        close();
        std::fprintf(stderr, "microphone %s failed: %s\n", operation, snd_strerror(error));
        return false;
    }

public:
    Microphone() = default;
    Microphone(const Microphone&) = delete;
    Microphone& operator=(const Microphone&) = delete;
    ~Microphone() override { close(); }

    bool open(int rate) override {
        close();
        if (rate != 8000 && rate != 16000 && rate != 24000 && rate != 32000 && rate != 48000)
            return fail("rate", -EINVAL);

        // The native speechrec source is fed by the factory voice route.
        // The browser's virtual source can open with no upstream link.
        constexpr char device[] = "plug:speechrec";
        snd_pcm_t* handle = nullptr;
        int rc = snd_pcm_open(&handle, device, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
        if (rc < 0) return fail("open", rc);
        pcm = handle;

        // Allow ALSA to convert the 48 kHz graph to the requested client rate.
        // Two 2048-frame graph periods plus scheduling headroom fit in 120 ms.
        rc = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                1, rate, 1, 120000);
        if (rc < 0) return fail("configure", rc);
        snd_pcm_hw_params_t* params;
        snd_pcm_hw_params_alloca(&params);
        unsigned actual = 0;
        int direction = 0;
        rc = snd_pcm_hw_params_current(pcm, params);
        if (rc >= 0) rc = snd_pcm_hw_params_get_rate(params, &actual, &direction);
        if (rc < 0) return fail("query rate", rc);
        if (actual != static_cast<unsigned>(rate) || direction != 0) return fail("rate", -EINVAL);
        // Short, nonblocking reads may be below the default start threshold.
        rc = snd_pcm_start(pcm);
        if (rc < 0) return fail("start", rc);
        std::fprintf(stderr, "Microphone source=%s\n", device);
        return true;
    }

    bool read(int16_t* samples, size_t count, const std::atomic<bool>& stop) override {
        if (!pcm) return false;
        if (!samples && count) return fail("read", -EINVAL);
        size_t offset = 0;
        const auto deadline = Clock::now() + 500ms;
        while (!stop.load()) {
            if (offset == count) return true;
            if (Clock::now() >= deadline) return fail("read", -ETIMEDOUT);
            auto rc = snd_pcm_readi(pcm, samples + offset, count - offset);
            if (rc > 0) {
                offset += static_cast<size_t>(rc);
                continue;
            }
            if (rc == 0 || rc == -EAGAIN) {
                rc = snd_pcm_wait(pcm, 20);
                if (rc >= 0) continue;
            }
            if (rc == -EINTR || rc == -EAGAIN) continue;
            if (rc == -EPIPE) {
                // Start a fresh packet after an overrun, without stale audio.
                offset = 0;
                rc = snd_pcm_prepare(pcm);
                if (rc >= 0) rc = snd_pcm_start(pcm);
                if (rc >= 0) continue;
            }
            return fail("read", static_cast<int>(rc));
        }
        close();
        return false;
    }
};
} // namespace

std::unique_ptr<core::IAudioInput> makeMicrophone() {
    return std::make_unique<Microphone>();
}
