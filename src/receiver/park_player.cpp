#include "park_player.h"
#include "park_audio.h"
#include "park_http.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <sys/eventfd.h>
#include <thread>
#include <utility>
#include <vector>

namespace allplay {
namespace {
using Clock = std::chrono::steady_clock;
using Frame = std::shared_ptr<AVFrame>;
using Seconds = std::chrono::duration<double>;
constexpr int networkError = -17221, decoderError = -12911, incompatible = -12927;
constexpr double maxSeconds = 7 * 86400.0;
constexpr int sampleRate = 48000;
constexpr int longSide = 4096, shortSide = 2160;
constexpr int maxFps = 60;
// FFmpeg checks the coded allocation, which may include CTU alignment.
// The visible dimensions are checked separately on every output frame.
constexpr int maxPixels = longSide * ((shortSide + 63) & ~63);
constexpr size_t pictureQueue = 6;

// libavformat may log complete signed addresses. Suppress only the movie
// worker's messages, preserving FFmpeg diagnostics for ordinary projection.
thread_local bool movieWorker = false;
void mediaLog(void* context, int level, const char* format, va_list args) {
    if (!movieWorker) av_log_default_callback(context, level, format, args);
}

uint64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
}

bool dimensions(int w, int h) {
    return w > 0 && h > 0 && std::max(w, h) <= longSide && std::min(w, h) <= shortSide;
}

bool compatibleVideo(const AVStream *s) {
    const auto *p = s->codecpar;
    if (p->codec_type != AVMEDIA_TYPE_VIDEO || (s->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
        (p->codec_id != AV_CODEC_ID_H264 && p->codec_id != AV_CODEC_ID_HEVC) ||
        !dimensions(p->width, p->height)) return false;
    // Some HLS variants have no format information until their first SPS.
    if (p->format != AV_PIX_FMT_NONE) {
        const auto *desc = av_pix_fmt_desc_get(AVPixelFormat(p->format));
        if (!desc || desc->nb_components != 3 || desc->log2_chroma_w != 1 ||
            desc->log2_chroma_h != 1 || (desc->comp[0].depth != 8 &&
            !(p->codec_id == AV_CODEC_ID_HEVC && desc->comp[0].depth == 10))) return false;
    }
    // r_frame_rate can describe the timestamp grid rather than the video.
    return s->avg_frame_rate.den <= 0 || av_q2d(s->avg_frame_rate) <= maxFps + 0.1;
}

AVPixelFormat parkFormat(AVCodecContext *ctx, const AVPixelFormat *formats) {
    for (auto *p = formats; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_VAAPI) return *p;
    // Never turn a failed VA initialization into an unbounded 4K CPU decode.
    std::fprintf(stderr, "[ParkVideo] vaapi=format_failed codec=%s profile=%d size=%dx%d\n",
                 avcodec_get_name(ctx->codec_id), ctx->profile, ctx->width, ctx->height);
    return AV_PIX_FMT_NONE;
}

bool hasVaapi(const AVCodec *codec) {
    for (int i = 0; const auto *config = avcodec_get_hw_config(codec, i); ++i)
        if (config->device_type == AV_HWDEVICE_TYPE_VAAPI && config->pix_fmt == AV_PIX_FMT_VAAPI &&
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return true;
    return false;
}

struct Track {
    AVStream *stream = nullptr;
    AVCodecContext *decoder = nullptr;
    double next = 0, interval = 0;
    ~Track() { avcodec_free_context(&decoder); }

    bool open(AVStream *s, AVBufferRef *device = nullptr) {
        auto *p = s->codecpar;
        if (s->time_base.num <= 0 || s->time_base.den <= 0 || p->extradata_size > (1 << 20))
            return false;
        const auto *codec = avcodec_find_decoder(p->codec_id);
        if (!codec || !(decoder = avcodec_alloc_context3(codec)) ||
            avcodec_parameters_to_context(decoder, p) < 0) return false;
        decoder->pkt_timebase = s->time_base;
        decoder->thread_count = 1;
        decoder->max_pixels = maxPixels;
        decoder->max_samples = 8192 * 8;
        if (p->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (!device || !hasVaapi(codec) || !(decoder->hw_device_ctx = av_buffer_ref(device))) {
                std::fprintf(stderr, "[ParkVideo] vaapi=unavailable codec=%s device=%d\n",
                             codec->name, int(device != nullptr));
                return false;
            }
            decoder->get_format = parkFormat;
            // Reserve the PTS queue, the active picture and the viewer's last
            // picture in addition to the codec's own reference surfaces.
            decoder->extra_hw_frames = pictureQueue + 2;
            const double fps = av_q2d(s->avg_frame_rate);
            const double nominal = fps >= 1 ? fps : av_q2d(s->r_frame_rate);
            interval = nominal >= 1 ? 1.0 / std::min<double>(maxFps, nominal) : 1.0 / 30;
        }
        const int rc = avcodec_open2(decoder, codec, nullptr);
        if (rc < 0) {
            std::fprintf(stderr, "[ParkVideo] decoder=open_failed codec=%s rc=%d\n", codec->name, rc);
            return false;
        }
        stream = s;
        return true;
    }
};

struct Sample {
    double pts, duration;
    Frame video;
    std::vector<int16_t> pcm;
};
} // namespace

int detail::seekParkVideo(AVFormatContext& format, const AVStream& video, double origin,
                          double position, bool initial) {
    if (initial && position == 0) return 0;
    const int64_t point = std::llround((origin + position) * AV_TIME_BASE);
    if (std::strcmp(format.iformat->name, "hls") != 0)
        return av_seek_frame(&format, -1, point, AVSEEK_FLAG_BACKWARD);

    // HLS may start with audio. A position before the first video timestamp
    // can be outside the demuxer's seek window. At startup, keep the packets
    // already probed and let decode() trim the preroll at the requested time.
    // A later rewind must seek, using the selected rendition's own time base.
    const int64_t pts = av_rescale_q(point, AV_TIME_BASE_Q, video.time_base);
    if (pts == AV_NOPTS_VALUE) return AVERROR(EINVAL);
    if (initial && pts <= video.start_time) return 0;
    return av_seek_frame(&format, video.index, std::max(pts, video.start_time), AVSEEK_FLAG_BACKWARD);
}

struct ParkPlayer::Impl {
    struct Item;
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool closing = false;
    uint64_t expiry = 0, generation = 0, seekRevision = 0, clockRevision = 0;
    uint64_t errorUntil = 0, permissionGeneration = 1;
    double target = 0;
    std::string nextUrl;
    std::shared_ptr<ParkResources> nextResources;
    ParkState state;
    Frame current;
    ParkAudio audio;
    std::shared_ptr<AVBufferRef> device;
    const int frameReady; // Nonblocking eventfd owned by Video, which outlives the player.
    std::thread worker;

    Impl(AVBufferRef *va, int ready)
        : device(va ? av_buffer_ref(va) : nullptr, [](AVBufferRef *p) { av_buffer_unref(&p); }),
          frameReady(ready), worker([this] { run(); }) {}
    ~Impl() {
        {
            std::lock_guard<std::mutex> guard(mutex);
            closing = true;
            revoke();
        }
        worker.join();
    }

    // All state below is protected by mutex. The audio sink also checks
    // expiration independently in case no new control event arrives.
    void reset() {
        ++generation;
        nextUrl.clear();
        nextResources.reset();
        state = {};
        current.reset();
        target = 0;
        audio.clear();
        changed.notify_one();
    }
    void revoke() {
        ++permissionGeneration;
        expiry = 0;
        errorUntil = 0;
        audio.permitUntil(0);
        reset();
    }
    bool permitted() {
        if (expiry && nowMs() >= expiry) revoke();
        return expiry && !closing;
    }
    bool live(uint64_t id) {
        return permitted() && generation == id && state.active;
    }
    void run();
};

// One item owns its custom AVIO source, codec contexts and bounded queues.
// The public API never waits for a network operation or a decoder.
struct ParkPlayer::Impl::Item {
    Impl &player;
    const uint64_t id;
    ParkHttp http;
    AVFormatContext *format = nullptr;
    Track video, audio;
    SwrContext *swr = nullptr;
    AVChannelLayout inputLayout{};
    int inputRate = 0, inputFormat = -1;
    AVPacket *packet = nullptr;
    std::deque<Sample> pictures, sounds;
    uint64_t seek = 0, clock = 0, deadline = 0;
    double origin = 0, floor = 0, buffered = 0, duration = 0;
    double anchor = 0, tail = 0;
    Clock::time_point started{};
    bool eof = false, decodedVideo = false;
    unsigned shown = 0, dropped = 0, decoded = 0;

    Item(Impl &p, uint64_t serial, std::shared_ptr<ParkResources> resources)
        : player(p), id(serial), http(AVIOInterruptCB{interrupt, this}, std::move(resources)) {}
    ~Item() {
        av_packet_free(&packet);
        swr_free(&swr);
        av_channel_layout_uninit(&inputLayout);
        http.close(&format);
        std::fprintf(stderr, "[ParkVideo] frames=%u dropped=%u\n", shown, dropped);
    }
    static int interrupt(void *opaque) {
        auto &self = *static_cast<Item *>(opaque);
        std::lock_guard<std::mutex> guard(self.player.mutex);
        return !self.player.live(self.id) || (self.deadline && nowMs() >= self.deadline);
    }

    int prepare(const std::string &url) {
        deadline = nowMs() + 20000;
        if (interrupt(this)) return networkError;
        const int opened = http.open(&format, url);
        if (opened < 0 || !format) return opened == AVERROR_INVALIDDATA ? incompatible : networkError;
        if (avformat_find_stream_info(format, nullptr) < 0 || !format->nb_streams ||
            format->nb_streams > 24) return incompatible;
        deadline = 0;
        AVStream *best = nullptr;
        int pixels = 0;
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            AVStream *s = format->streams[i];
            const auto *p = s->codecpar;
            if (!compatibleVideo(s)) continue;
            if (p->width * p->height > pixels) {
                best = s;
                pixels = p->width * p->height;
            }
        }
        if (!best) {
            std::fputs("[ParkVideo] stream=no_compatible_video\n", stderr);
            return incompatible;
        }
        const int a = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, best->index, nullptr, 0);
        AVStream *sound = a >= 0 ? format->streams[a] : nullptr;
        if (sound && (sound->codecpar->codec_id != AV_CODEC_ID_AAC ||
                      sound->codecpar->ch_layout.nb_channels > 8)) return incompatible;
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            auto *s = format->streams[i];
            if (s != best && s != sound) s->discard = AVDISCARD_ALL;
        }
        if (!video.open(best, player.device.get()) || (sound && !audio.open(sound)) ||
            !(packet = av_packet_alloc()))
            return decoderError;
        if (format->start_time != AV_NOPTS_VALUE) origin = double(format->start_time) / AV_TIME_BASE;
        else if (best->start_time != AV_NOPTS_VALUE) origin = best->start_time * av_q2d(best->time_base);
        if (format->duration > 0) duration = double(format->duration) / AV_TIME_BASE;
        else if (best->duration > 0) duration = best->duration * av_q2d(best->time_base);
        if (!std::isfinite(duration) || duration > maxSeconds) duration = 0;
        if (!std::isfinite(origin) || std::abs(origin) > 1.0e10) return incompatible;
        std::fprintf(stderr, "[ParkVideo] prepared size=%dx%d audio=%d codec=%s profile=%d "
                     "fps=%.3f decoder=vaapi\n", best->codecpar->width, best->codecpar->height,
                     int(sound != nullptr), video.decoder->codec->name, best->codecpar->profile,
                     1.0 / video.interval);
        return 0;
    }

    int reposition(double target, bool initial) {
        floor = duration > 0 ? std::min(target, duration) : target;
        deadline = nowMs() + 12000;
        const int rc = detail::seekParkVideo(*format, *video.stream, origin, floor, initial);
        deadline = 0;
        if (rc < 0) {
            std::fprintf(stderr, "[ParkVideo] seek=failed initial=%d target=%.6f position=%.6f "
                         "origin=%.6f duration=%.6f rc=%d\n",
                         int(initial), target, floor, origin, duration, rc);
            return incompatible;
        }
        avcodec_flush_buffers(video.decoder);
        if (audio.decoder) avcodec_flush_buffers(audio.decoder);
        swr_free(&swr);
        pictures.clear();
        sounds.clear();
        video.next = audio.next = buffered = tail = floor;
        eof = false;
        started = {};
        return 0;
    }

    bool convert(AVFrame *f, Sample &sample) {
        const auto fmt = static_cast<AVSampleFormat>(f->format);
        if (f->ch_layout.nb_channels < 1 || f->ch_layout.nb_channels > 8 ||
            f->sample_rate < 8000 || f->sample_rate > 192000 || f->nb_samples < 1 ||
            f->nb_samples > 8192 || !av_channel_layout_check(&f->ch_layout)) return false;
        // An HLS discontinuity can change channels or sample rate. Never feed
        // the new planes to a resampler configured with the old layout.
        if (swr && (inputRate != f->sample_rate || inputFormat != f->format ||
                    av_channel_layout_compare(&inputLayout, &f->ch_layout) != 0))
            swr_free(&swr);
        if (!swr) {
            AVChannelLayout output = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_uninit(&inputLayout);
            if (av_channel_layout_copy(&inputLayout, &f->ch_layout) < 0) return false;
            inputRate = f->sample_rate;
            inputFormat = f->format;
            if (swr_alloc_set_opts2(&swr, &output, AV_SAMPLE_FMT_S16, sampleRate,
                                    &f->ch_layout, fmt, f->sample_rate, 0, nullptr) < 0 ||
                swr_init(swr) < 0) return false;
        }
        const int capacity = swr_get_out_samples(swr, f->nb_samples);
        if (capacity <= 0 || capacity > 65536) return false;
        sample.pcm.resize(size_t(capacity) * 2);
        uint8_t *out = reinterpret_cast<uint8_t *>(sample.pcm.data());
        const uint8_t *input[8]{};
        const int planes = av_sample_fmt_is_planar(fmt) ? f->ch_layout.nb_channels : 1;
        for (int i = 0; i < planes; ++i) input[i] = f->extended_data[i];
        const int n = swr_convert(swr, &out, capacity, input, f->nb_samples);
        if (n < 0) return false;
        sample.pcm.resize(size_t(n) * 2);
        return true;
    }

    int decode(Track &track, const AVPacket *pkt) {
        const int sent = avcodec_send_packet(track.decoder, pkt);
        if (sent < 0 && sent != AVERROR_EOF) {
            std::fprintf(stderr, "[ParkVideo] decoder=send_failed codec=%s rc=%d\n",
                         track.decoder->codec->name, sent);
            return decoderError;
        }
        for (;;) {
            Frame f(av_frame_alloc(), [](AVFrame *p) { av_frame_free(&p); });
            if (!f) return decoderError;
            const int rc = avcodec_receive_frame(track.decoder, f.get());
            if (rc == AVERROR_EOF || rc == AVERROR(EAGAIN)) return 0;
            if (rc < 0) {
                std::fprintf(stderr, "[ParkVideo] decoder=receive_failed codec=%s rc=%d\n",
                             track.decoder->codec->name, rc);
                return decoderError;
            }
            const bool image = &track == &video;
            if (image) ++decoded;
            const auto stamp = f->best_effort_timestamp;
            const double pts = stamp == AV_NOPTS_VALUE ? track.next :
                double(stamp) * av_q2d(track.stream->time_base) - origin;
            if (!std::isfinite(pts) || std::abs(pts) > maxSeconds) return incompatible;
            if (!image && f->sample_rate <= 0) return decoderError;
            const double span = image ? track.interval : double(f->nb_samples) / f->sample_rate;
            track.next = pts + span;
            if (track.next <= floor) continue; // keyframe preroll after seeking
            Sample sample{std::max(pts, floor), span, {}, {}};
            if (image) {
                if (!dimensions(f->width, f->height) || pictures.size() >= 16) return incompatible;
                if (f->format != AV_PIX_FMT_VAAPI || !f->hw_frames_ctx) {
                    std::fprintf(stderr, "[ParkVideo] vaapi=invalid_frame format=%d\n", f->format);
                    return decoderError;
                }
                if (!decodedVideo) {
                    auto *hw = reinterpret_cast<AVHWFramesContext *>(f->hw_frames_ctx->data);
                    const char *formatName = av_get_pix_fmt_name(hw->sw_format);
                    std::fprintf(stderr, "[ParkVideo] vaapi=active codec=%s surface=%s size=%dx%d "
                                 "colorspace=%d transfer=%d\n", track.decoder->codec->name,
                                 formatName ? formatName : "unknown", f->width, f->height,
                                 int(f->colorspace), int(f->color_trc));
                }
                decodedVideo = true;
                sample.video = std::move(f);
                pictures.push_back(std::move(sample));
            } else {
                if (sounds.size() >= 48 || !convert(f.get(), sample)) return decoderError;
                if (pts < floor) {
                    const auto trim = size_t(std::ceil((floor - pts) * sampleRate)) * 2;
                    if (trim >= sample.pcm.size()) continue;
                    sample.pcm.erase(sample.pcm.begin(), sample.pcm.begin() + trim);
                }
                if (!sample.pcm.empty()) sounds.push_back(std::move(sample));
            }
            buffered = std::max(buffered, track.next);
        }
    }

    int readPacket() {
        deadline = nowMs() + 15000;
        int rc = av_read_frame(format, packet);
        deadline = 0;
        if (rc == AVERROR_EOF) {
            eof = true;
            if (format->pb && format->pb->error < 0 && format->pb->error != AVERROR_EOF)
                return networkError;
            rc = decode(video, nullptr);
            return !rc && audio.decoder ? decode(audio, nullptr) : rc;
        }
        if (rc < 0) return networkError;
        rc = 0;
        if (packet->size > 16 * 1024 * 1024 ||
            av_packet_get_side_data(packet, AV_PKT_DATA_ENCRYPTION_INFO, nullptr)) rc = incompatible;
        else if (packet->stream_index == video.stream->index) rc = decode(video, packet);
        else if (audio.stream && packet->stream_index == audio.stream->index) rc = decode(audio, packet);
        av_packet_unref(packet);
        return rc;
    }

    int play(const std::string &url) {
        if (const int rc = prepare(url)) return rc;
        bool initial = true;
        for (;;) {
            std::unique_lock<std::mutex> lock(player.mutex);
            if (!player.live(id)) return 0;
            auto &state = player.state;
            if (initial || seek != player.seekRevision) {
                seek = player.seekRevision;
                const auto target = player.target;
                lock.unlock();
                const int rc = reposition(target, initial);
                // Even a failed demuxer seek can consume the startup buffer.
                initial = false;
                lock.lock();
                if (!player.live(id)) return 0;
                if (seek != player.seekRevision) continue;
                if (rc) return rc;
                state.prepared = true;
                state.duration = duration;
                state.position = state.buffered = floor;
            }
            if (!state.playWhenReady) {
                player.changed.wait_for(lock, std::chrono::milliseconds(50));
                continue;
            }

            // Interleave decoded frames by PTS even when reordered frames
            // cause early audio delivery. Never accumulate an unbounded GOP.
            if (!eof && (pictures.empty() || (audio.decoder && sounds.empty())) &&
                pictures.size() < pictureQueue && sounds.size() < 24) {
                lock.unlock();
                if (const int rc = readPacket()) {
                    lock.lock();
                    if (!player.live(id)) return 0;
                    if (seek != player.seekRevision) continue;
                    return rc;
                }
                continue;
            }
            state.buffered = duration > 0 ? std::min(buffered, duration) : buffered;
            const auto wall = Clock::now();
            if (started == Clock::time_point{} || clock != player.clockRevision) {
                clock = player.clockRevision;
                anchor = state.position;
                started = wall;
            }
            const double elapsed = anchor + Seconds(wall - started).count();
            if (pictures.empty() && sounds.empty()) {
                if (!decodedVideo && !floor) return decoderError;
                // Allow the last audio block and video frame to finish before
                // handing display ownership back to the normal receiver.
                if (tail > elapsed && tail - elapsed <= 1.0) {
                    player.changed.wait_for(lock, Seconds(std::min(0.025, tail - elapsed)));
                    continue;
                }
                return 0;
            }
            const bool image = sounds.empty() || (!pictures.empty() &&
                pictures.front().pts <= sounds.front().pts - 0.035);
            auto &queue = image ? pictures : sounds;
            auto &sample = queue.front();
            const double due = sample.pts - (image ? 0 : 0.035);
            const double delay = due - elapsed;
            if (delay > 2.0 || delay < -0.75) {
                // Re-anchor once after a network stall or timestamp discontinuity.
                anchor = std::max(state.position, due);
                started = wall;
            } else if (delay > 0.001) {
                player.changed.wait_for(lock, Seconds(std::min(delay, 0.025)));
                continue;
            }
            if (!player.live(id)) return 0;
            const double lateness = anchor + Seconds(wall - started).count() - sample.pts;
            if (image) {
                if (lateness > 0.080 && player.current) ++dropped;
                else {
                    player.current = std::move(sample.video);
                    state.playing = true;
                    ++shown;
                    // Wake the presenter at the movie PTS instead of waiting
                    // for its next 8 ms poll or an unrelated projection frame.
                    eventfd_write(player.frameReady, 1);
                }
                state.shown = shown;
                state.dropped = dropped;
                state.decoded = decoded;
            } else if (!state.muted && state.volume && lateness < 0.150) {
                if (state.volume < 100)
                    for (auto& value : sample.pcm)
                        value = static_cast<int16_t>(value * static_cast<int>(state.volume) / 100);
                player.audio.write(sample.pcm.data(), sample.pcm.size() / 2);
            }
            tail = std::max(tail, sample.pts + sample.duration);
            state.position = std::max(state.position, due);
            if (duration > 0) state.position = std::min(state.position, duration);
            queue.pop_front();
        }
    }
};

void ParkPlayer::Impl::run() {
    for (;;) {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [this] { return closing || !nextUrl.empty(); });
        if (closing) return;
        if (!permitted()) continue;
        const auto id = generation;
        const auto url = std::exchange(nextUrl, {});
        auto resources = std::move(nextResources);
        std::fprintf(stderr, "[ParkVideo] load_source=%s\n",
                     resources && resources->phoneMedia ? "phone_http" :
                     resources && resources->proxy ? "proxy" :
                     resources && resources->fetch ? "app" : "direct");
        lock.unlock();
        movieWorker = true;
        int result = decoderError;
        try {
            Item item(*this, id, std::move(resources));
            result = item.play(url);
        } catch (...) {
            result = decoderError;
        }
        lock.lock();
        if (!live(id)) continue; // superseded, stopped or no longer parked
        if (!result && state.duration > 0) state.position = state.duration;
        state.active = state.playing = state.prepared = state.playWhenReady = false;
        state.error = result;
        if (result && state.visible) errorUntil = nowMs() + 3000;
        current.reset();
        audio.clear();
        std::fprintf(stderr, "[ParkVideo] finished error=%d\n", result);
    }
}

ParkPlayer::ParkPlayer(AVBufferRef *device, int ready) : impl(std::make_unique<Impl>(device, ready)) {
    static std::once_flag setup;
    std::call_once(setup, [] { av_log_set_callback(mediaLog); });
}
ParkPlayer::~ParkPlayer() = default;

void ParkPlayer::permitUntil(uint64_t monotonicMs) {
    std::lock_guard<std::mutex> guard(impl->mutex);
    const auto now = nowMs();
    // Renewal after a telemetry gap never revives the previous item.
    if (impl->expiry && (impl->expiry <= now || monotonicMs <= now)) impl->revoke();
    if (monotonicMs <= now || monotonicMs == impl->expiry) return;
    impl->expiry = monotonicMs;
    impl->audio.permitUntil(monotonicMs);
}

bool ParkPlayer::allowed() const {
    std::lock_guard<std::mutex> guard(impl->mutex);
    return impl->permitted();
}

uint64_t ParkPlayer::permissionGeneration() const {
    std::lock_guard<std::mutex> guard(impl->mutex);
    return impl->permitted() ? impl->permissionGeneration : 0;
}

bool ParkPlayer::load(const std::string &url, double seconds) {
    return loadWithResources(url, seconds, {});
}

bool ParkPlayer::loadWithResources(const std::string &url, double seconds,
                                   std::shared_ptr<ParkResources> resources) {
    if (!std::isfinite(seconds) || seconds < 0 || seconds > maxSeconds ||
        url.empty() || url.size() > 8192 || url.find('\0') != std::string::npos) return false;
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (!impl->permitted()) return false;
    impl->reset();
    impl->errorUntil = 0;
    impl->state.active = true;
    impl->nextUrl = url;
    impl->nextResources = std::move(resources);
    impl->target = seconds;
    impl->changed.notify_one();
    return true;
}

void ParkPlayer::show() {
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (impl->permitted() && impl->state.active) impl->state.visible = true;
}

bool ParkPlayer::failureNotice() const {
    std::lock_guard<std::mutex> guard(impl->mutex);
    return impl->permitted() && nowMs() < impl->errorUntil;
}

void ParkPlayer::play(bool playing) {
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (!impl->permitted() || !impl->state.active || playing == impl->state.playWhenReady) return;
    impl->state.playWhenReady = playing;
    if (playing) impl->state.visible = true;
    impl->state.playing = playing && bool(impl->current);
    ++impl->clockRevision;
    if (!playing) impl->audio.clear();
    impl->changed.notify_one();
}

void ParkPlayer::mute(bool muted) {
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (!impl->permitted() || !impl->state.active || muted == impl->state.muted) return;
    impl->state.muted = muted;
    if (muted) impl->audio.clear();
}

void ParkPlayer::volume(unsigned percent) {
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (!impl->permitted() || !impl->state.active || percent > 100 || percent == impl->state.volume) return;
    impl->state.volume = percent;
    impl->audio.clear();
}

void ParkPlayer::seek(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0 || seconds > maxSeconds) return;
    std::lock_guard<std::mutex> guard(impl->mutex);
    if (!impl->permitted() || !impl->state.active) return;
    ++impl->seekRevision;
    impl->target = seconds;
    impl->state.playing = impl->state.prepared = false;
    impl->current.reset();
    impl->audio.clear();
    impl->changed.notify_one();
}

void ParkPlayer::stop() {
    std::lock_guard<std::mutex> guard(impl->mutex);
    impl->reset();
}

ParkState ParkPlayer::state() const {
    std::lock_guard<std::mutex> guard(impl->mutex);
    return impl->permitted() ? impl->state : ParkState{};
}

std::shared_ptr<AVFrame> ParkPlayer::frame() const {
    std::lock_guard<std::mutex> guard(impl->mutex);
    return impl->permitted() ? impl->current : nullptr;
}
} // namespace allplay
