#include "audio_output.h"
#include "park_audio.h"
#include "media_route.h"

#include <alsa/asoundlib.h>
#include <opus/opus.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Codec = core::AudioCodec;
constexpr int rate = 48000;
constexpr int queueChannels = 2;
using Block = std::vector<int16_t>;
MediaRoute cabinRoute("/var/run/audiod/audiod.sock");

struct Sink {
    std::string name;
    int channels;
    MediaRoute* route;
};
struct Outputs {
    Sink media, prompt;
    PromptActivity* activity;
};

// Owned by a single writer thread. ALSA's PipeWire plugin routes the named
// PCM to the car's mixer. Never fall back to a raw device or change its gain.
class Pcm {
    snd_pcm_t* handle = nullptr;
    const Sink* active = nullptr;
public:
    Pcm() = default;
    Pcm(const Pcm&) = delete;
    ~Pcm() { close(); }

    void close() {
        if (!handle) return;
        snd_pcm_drop(handle);
        snd_pcm_close(handle);
        handle = nullptr;
        if (active && active->route) active->route->release();
        active = nullptr;
    }
    bool open(const Sink& sink) {
        if (handle) return active == &sink;
        const char* device = sink.name.c_str();
        int rc = snd_pcm_open(&handle, device, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
        if (rc >= 0)
            rc = snd_pcm_set_params(handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                    sink.channels, rate, 1, 120000);
        if (rc < 0) {
            std::fprintf(stderr, "playback open %s failed: %s\n", device, snd_strerror(rc));
            close();
            return false;
        }
        // The reference audio graph uses a 2048-frame quantum. Allow two full cycles
        // plus scheduling jitter, even for 20 ms mono Opus packets.
        snd_pcm_uframes_t buffer = 0, period = 0;
        snd_pcm_get_params(handle, &buffer, &period);
        if (sink.route && !sink.route->acquire()) {
            std::fputs("audiod mediaserver cabin request failed\n", stderr);
            close();
            return false;
        }
        active = &sink;
        std::fprintf(stderr, "playback opened device=%s rate=%d channels=%d S16_LE buffer=%lu period=%lu\n",
                     device, rate, sink.channels, buffer, period);
        return true;
    }

    // Partial writes and back pressure are normal. Limit every wait so the
    // RTSP thread can stop a paused stream even if the server stops draining.
    int write(const Block& block, const std::atomic<bool>& stop,
              const std::atomic<uint64_t>* permit = nullptr) {
        const int channels = active->channels;
        size_t offset = 0;
        auto deadline = Clock::now() + 500ms;
        while (offset < block.size() && !stop.load()) {
            if (permit && uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count()) >= permit->load()) break;
            if (Clock::now() >= deadline) return -ETIMEDOUT;
            auto rc = snd_pcm_writei(handle, block.data() + offset, (block.size() - offset) / channels);
            if (rc > 0) {
                offset += size_t(rc) * channels;
                continue;
            }
            if (rc == 0 || rc == -EAGAIN) {
                rc = snd_pcm_wait(handle, 20);
                if (rc >= 0) continue;
            }
            if (rc == -EINTR) continue;
            if (rc != -EPIPE || snd_pcm_prepare(handle) < 0) return int(rc);
            ++underruns;
        }
        return int(offset / channels);
    }
    unsigned underruns = 0;
};

class Player {
    const Outputs& outputs;
    const bool alternate;
    std::deque<Block> queue;
    size_t queued = 0;
    std::mutex mutex;
    std::condition_variable ready;
    std::atomic<bool> stopping{false};
    std::thread worker;
    uint64_t dropped = 0;
    bool music = false;

    void run() {
        const Sink* sink = alternate && !outputs.prompt.name.empty() ? &outputs.prompt : &outputs.media;
        Pcm pcm;
        uint64_t written = 0;
        int peak = 0;
        auto report = Clock::time_point{};
        bool prebuffer = true, initial = true;
        while (!stopping.load()) {
            Block block;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [&]{ return stopping.load() || !queue.empty(); });
                if (prebuffer && !stopping.load()) {
                    const auto start = Clock::now();
                    ready.wait_until(lock, start + (music ? 75ms : 80ms), [&]{
                        return stopping.load() || allplay::audioPrebufferReady(
                            music, initial, queue.size(), queued / queueChannels);
                    });
                    // Keep a full 2048-frame mixer period of jitter headroom
                    // even when an entire initial AAC burst arrives at once.
                    if (music && initial)
                        ready.wait_until(lock, start + 43ms, [&]{ return stopping.load(); });
                    prebuffer = false;
                    initial = false;
                }
                if (stopping.load()) break;
                block = std::move(queue.front());
                queue.pop_front();
                queued -= block.size();
            }
            const size_t frames = block.size() / queueChannels;
            bool opened = pcm.open(*sink);
            if (!opened && sink == &outputs.prompt) {
                if (outputs.activity) outputs.activity->clear();
                // Keep this prompt audible on systems missing the navigation PCM.
                // A new SETUP gets a fresh attempt at the dedicated output.
                sink = &outputs.media;
                std::fprintf(stderr, "alternate audio fallback device=%s\n", sink->name.c_str());
                opened = pcm.open(*sink);
            }
            // Keep stereo in the queue until the device is known. Fold both
            // channels into the mono navigation node without clipping.
            if (opened && sink->channels == 1) {
                for (size_t i = 0; i < frames; ++i)
                    block[i] = int16_t((int(block[2*i]) + int(block[2*i+1])) / 2);
                block.resize(frames);
            }
            auto previousUnderruns = pcm.underruns;
            const int n = opened ? pcm.write(block, stopping) : -ENODEV;
            if (sink == &outputs.prompt && outputs.activity) {
                if (n < 0) outputs.activity->clear();
                else if (n > 0 && !stopping.load()) outputs.activity->written();
            }
            if (n < 0) {
                if (opened) std::fprintf(stderr, "playback write %s failed: %s\n",
                                         sink->name.c_str(), snd_strerror(n));
                pcm.close();
                // Retry on fresh data. Do not play missed audio after a device outage.
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait_for(lock, 1s, [&]{ return stopping.load(); });
                dropped += frames + queued / queueChannels;
                queue.clear();
                queued = 0;
                prebuffer = true;
                continue;
            }
            written += n;
            if (previousUnderruns != pcm.underruns) prebuffer = true;
            for (int i = 0; i < n * sink->channels; ++i)
                peak = std::max(peak, std::abs(int(block[i])));
            if (n && Clock::now() >= report) {
                std::fprintf(stderr, "playback device=%s frames_written=%llu underruns=%u stream=%s peak=%d\n",
                             sink->name.c_str(), (unsigned long long)written, pcm.underruns,
                             alternate ? "alternate" : (music ? "aac" : "voice/pcm"), peak);
                peak = 0;
                report = Clock::now() + 10s;
            }
        }
        pcm.close();
        std::fprintf(stderr, "playback stopped device=%s frames_written=%llu dropped=%llu underruns=%u\n",
                     sink->name.c_str(), (unsigned long long)written, (unsigned long long)dropped, pcm.underruns);
    }
public:
    Player(const Outputs& devices, bool prompt) : outputs(devices), alternate(prompt) {}
    ~Player() { stop(); }
    void start(bool aac) {
        if (outputs.media.name.empty()) return;
        music = aac;
        stopping = false;
        worker = std::thread([this] { run(); });
    }
    void enqueue(Block block) {
        if (block.empty() || !worker.joinable()) return;
        // Two AAC bursts fit even if the playback thread is descheduled.
        const size_t limit = rate * queueChannels * (music ? 900 : 250) / 1000;
        std::lock_guard<std::mutex> lock(mutex);
        while (!queue.empty() && queued + block.size() > limit) {
            dropped += queue.front().size() / queueChannels;
            queued -= queue.front().size();
            queue.pop_front();
        }
        queued += block.size();
        queue.push_back(std::move(block));
        ready.notify_one();
    }
    void stop() {
        if (!worker.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        worker.join();
        queue.clear();
        queued = dropped = 0;
    }
};

// Each stream owns its decoder and PCM handle. Only the RTP thread calls
// feed(), and AudioStream joins that thread before reset() releases resources.
class Audio final : public core::IAudioOutput {
    const Outputs outputs;
    Player player;
    Codec codec = Codec::AAC_LC;
    int inputRate = 0, inputChannels = 0;
    AVCodecContext* aac = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    OpusDecoder* opus = nullptr;
    SwrContext* converter = nullptr;
    AVSampleFormat format = AV_SAMPLE_FMT_NONE;
    uint64_t packets = 0, frames = 0, samples = 0;
    bool configured = false, reportedError = false;

    bool openAac() {
        if (inputRate != 44100 && inputRate != rate) return false;
        const auto* decoder = avcodec_find_decoder(AV_CODEC_ID_AAC);
        if (!decoder || !(aac = avcodec_alloc_context3(decoder)) ||
            !(frame = av_frame_alloc()) || !(packet = av_packet_alloc())) return false;
        // Raw RTP AAC-LC has no ADTS header. Supply AudioSpecificConfig.
        const int asc = (2 << 11) | ((inputRate == rate ? 3 : 4) << 7) | (inputChannels << 3);
        aac->extradata = static_cast<uint8_t*>(av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!aac->extradata) return false;
        aac->extradata_size = 2;
        aac->extradata[0] = uint8_t(asc >> 8);
        aac->extradata[1] = uint8_t(asc);
        return avcodec_open2(aac, decoder, nullptr) == 0;
    }

    void error(const char* message) {
        if (!reportedError) std::fprintf(stderr, "audio %s (codec=%d rate=%d channels=%d)\n",
                                         message, int(codec), inputRate, inputChannels);
        reportedError = true;
    }

    void submit(const uint8_t** input, int count, AVSampleFormat fmt) {
        ++frames;
        samples += count;
        if (outputs.media.name.empty()) return;
        if (!converter || fmt != format) {
            swr_free(&converter);
            AVChannelLayout from = {}, to = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_default(&from, inputChannels);
            int rc = swr_alloc_set_opts2(&converter, &to, AV_SAMPLE_FMT_S16, rate,
                                         &from, fmt, inputRate, 0, nullptr);
            av_channel_layout_uninit(&from);
            if (rc < 0 || swr_init(converter) < 0) {
                swr_free(&converter);
                error("resampler initialization failed");
                return;
            }
            format = fmt;
        }
        const int capacity = swr_get_out_samples(converter, count);
        if (capacity <= 0) { error("invalid conversion size"); return; }
        Block block(size_t(capacity) * queueChannels);
        uint8_t* dest = reinterpret_cast<uint8_t*>(block.data());
        const int n = swr_convert(converter, &dest, capacity, input, count);
        if (n < 0) { error("sample conversion failed"); return; }
        block.resize(size_t(n) * queueChannels);
        player.enqueue(std::move(block));
    }

public:
    explicit Audio(const Outputs& devices, Role role = Role::Main)
        : outputs(devices), player(outputs, role == Role::Alternate) {}
    ~Audio() override { reset(); }
    std::unique_ptr<core::IAudioOutput> makeStream(Role role) override {
        return std::make_unique<Audio>(outputs, role);
    }

    void configure(Codec next, int hz, int ch) override {
        reset();
        codec = next;
        inputRate = hz;
        inputChannels = ch;
        if ((ch != 1 && ch != 2) || hz < 8000 || hz > 48000) {
            error("unsupported stream format");
            return;
        }
        if (codec == Codec::AAC_LC) configured = openAac();
        else if (codec == Codec::OPUS) {
            int status = 0;
            opus = opus_decoder_create(hz, ch, &status);
            configured = opus && status == OPUS_OK;
        } else if (codec == Codec::LPCM) configured = true;
        if (!configured) { error("decoder unavailable"); return; }
        player.start(codec == Codec::AAC_LC);
    }

    void feed(const uint8_t* data, size_t length, uint32_t) override {
        if (!length) return;
        ++packets;
        if (!configured || length > 65535) return;
        if (aac) {
            if (av_new_packet(packet, int(length)) < 0) return;
            std::memcpy(packet->data, data, length);
            int rc = avcodec_send_packet(aac, packet);
            av_packet_unref(packet);
            if (rc < 0) { error("AAC packet rejected"); return; }
            while (avcodec_receive_frame(aac, frame) == 0) {
                if (frame->ch_layout.nb_channels == inputChannels && frame->sample_rate == inputRate) {
                    const uint8_t* planes[] = {frame->data[0], frame->data[1]};
                    submit(planes, frame->nb_samples, AVSampleFormat(frame->format));
                } else error("AAC format differs from SETUP");
                av_frame_unref(frame);
            }
            return;
        }

        Block decoded;
        int count;
        if (opus) {
            const int maxSamples = inputRate * 120 / 1000;
            decoded.resize(size_t(maxSamples) * inputChannels);
            count = opus_decode(opus, data, int(length), decoded.data(), maxSamples, 0);
            if (count < 0) { error("Opus packet rejected"); return; }
        } else {
            // AirPlay linear PCM uses network byte order.
            if (length % (2 * inputChannels)) return;
            decoded.resize(length / 2);
            for (size_t i = 0; i < decoded.size(); ++i)
                decoded[i] = int16_t((uint16_t(data[2*i]) << 8) | data[2*i+1]);
            count = int(decoded.size()) / inputChannels;
        }
        const uint8_t* plane = reinterpret_cast<const uint8_t*>(decoded.data());
        submit(&plane, count, AV_SAMPLE_FMT_S16);
    }

    void reset() override {
        player.stop();
        if (packets) std::fprintf(stderr, "audio packets=%llu pcm_frames=%llu samples_per_channel=%llu\n",
                                  (unsigned long long)packets, (unsigned long long)frames,
                                  (unsigned long long)samples);
        packets = frames = samples = 0;
        configured = reportedError = false;
        avcodec_free_context(&aac);
        av_frame_free(&frame);
        av_packet_free(&packet);
        if (opus) opus_decoder_destroy(opus);
        opus = nullptr;
        swr_free(&converter);
    }
};
} // namespace

// A separate writer uses the normal cabin PCM. Its deadline is independent
// of network I/O, demuxing and presentation. Only this worker touches ALSA.
struct allplay::ParkAudio::State {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Block> queue;
    size_t queued = 0;
    std::atomic<uint64_t> until{0};
    bool quit = false, flush = false, failed = false;
    std::atomic<bool> interrupt{false};
    std::thread worker;

    static uint64_t now() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
    }
    void cancel() {
        interrupt = true;
        flush = true;
        queue.clear();
        queued = 0;
        failed = false;
        ready.notify_one();
    }
    void run() {
        const Sink media{"mediaserver", 2, &cabinRoute};
        Pcm pcm;
        std::unique_lock<std::mutex> guard(mutex);
        bool open = false;
        while (!quit) {
            if (flush || until <= now()) {
                if (until <= now()) {
                    queue.clear();
                    queued = 0;
                }
                flush = false;
                if (open) {
                    guard.unlock();
                    pcm.close();
                    guard.lock();
                    open = false;
                    continue;
                }
            }
            if (queue.empty()) {
                if (open) ready.wait_for(guard, 20ms);
                else ready.wait(guard);
                continue;
            }
            Block block = std::move(queue.front());
            queue.pop_front();
            queued -= block.size();
            interrupt = false;
            guard.unlock();
            open = pcm.open(media);
            guard.lock();
            if (quit || flush || until <= now()) continue;
            guard.unlock();
            const int n = open ? pcm.write(block, interrupt, &until) : -ENODEV;
            guard.lock();
            if (n < 0 && !flush) {
                cancel();
                failed = true;
                std::fprintf(stderr, "[ParkVideo] audio=failed rc=%d\n", n);
            }
        }
    }
};

allplay::ParkAudio::ParkAudio() : state(new State) {}
allplay::ParkAudio::~ParkAudio() {
    {
        std::lock_guard<std::mutex> guard(state->mutex);
        state->quit = true;
        state->cancel();
    }
    if (state->worker.joinable()) state->worker.join();
}
void allplay::ParkAudio::permitUntil(uint64_t stamp) {
    std::lock_guard<std::mutex> guard(state->mutex);
    if (state->until && (!stamp || state->until <= State::now())) state->cancel();
    state->until = stamp;
}
void allplay::ParkAudio::clear() {
    std::lock_guard<std::mutex> guard(state->mutex);
    state->cancel();
}
bool allplay::ParkAudio::write(const int16_t* data, size_t frames) {
    if (!data || !frames || frames > 24000) return false;
    std::lock_guard<std::mutex> guard(state->mutex);
    if (state->failed || state->until <= State::now()) return false;
    if (!state->worker.joinable()) state->worker = std::thread(&State::run, state.get());
    // The movie runs on its own clock, so discard old samples after a stall.
    while (!state->queue.empty() && state->queued + frames * 2 > 24000) {
        state->queued -= state->queue.front().size();
        state->queue.pop_front();
    }
    state->queue.emplace_back(data, data + frames * 2);
    state->queued += frames * 2;
    state->ready.notify_one();
    return true;
}

std::unique_ptr<core::IAudioOutput> makeAudioOutput(const char* media, const char* prompt,
                                                   bool cabin, PromptActivity* activity) {
    // audiod owns the persistent navigation route. Only mediaserver
    // requires a ref-counted cabin request from this receiver.
    return std::make_unique<Audio>(Outputs{{media ? media : "", 2, cabin ? &cabinRoute : nullptr},
                                           {prompt ? prompt : "", 1, nullptr}, activity});
}

void recoverMediaRoute() { cabinRoute.recover(); }

int checkMediaOutput() {
    const Sink media{"mediaserver", 2, &cabinRoute};
    Pcm pcm;
    if (!pcm.open(media)) return 1;
    const Block silence(rate * media.channels / 100, 0);
    const std::atomic<bool> stop{false};
    for (int i = 0; i < 100; ++i) {
        int n = pcm.write(silence, stop);
        if (n != int(silence.size()) / media.channels) {
            std::fprintf(stderr, "mediaserver check failed: %s\n", snd_strerror(n));
            return 1;
        }
    }
    std::fputs("mediaserver check: 48000 silent stereo frames written\n", stderr);
    return 0;
}
