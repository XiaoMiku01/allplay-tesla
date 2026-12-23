#include "airplay/video_stream.h"

#include "common/log.h"
#include "crypto/chacha20poly1305.h"
#include "crypto/hkdf.h"

#include <cstring>
#include <ctime>

namespace core::airplay {

namespace {
constexpr size_t kHeaderLen = 128;
constexpr size_t kMaxBody = 8 * 1024 * 1024;
constexpr int    kTimeoutMs = 10000;

int64_t monoUs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

// Video parameter 0 is a little-endian NTP 32.32 timestamp. Preserve the
// sender's timeline for interval estimates, never as a local clock deadline.
int64_t screenPtsUs(const uint8_t (&header)[kHeaderLen])
{
    uint64_t ticks = 0;
    for (unsigned i = 0; i < 8; ++i) ticks |= uint64_t(header[8 + i]) << (8 * i);
    if (ticks == 0 || ticks == UINT64_MAX) return -1;
    const uint64_t fraction = uint32_t(ticks);
    return int64_t((ticks >> 32) * 1000000 + ((fraction * 1000000 + 0x80000000ULL) >> 32));
}

float readFloatLE(const uint8_t* p)
{
    const uint32_t bits = uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
                          (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    float value;
    static_assert(sizeof(value) == sizeof(bits));
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}
}  // namespace

ScreenStream::ScreenStream(std::unique_ptr<core::ITcpListener> listener,
                           const std::vector<uint8_t>& sharedSecret,
                           const std::string& streamConnectionIdDecimal,
                           int width, int height, core::IVideoOutput* video,
                           std::function<void()> onNeedKeyFrame)
    : listener_(std::move(listener)), video_(video),
      onNeedKeyFrame_(std::move(onNeedKeyFrame)), width_(width), height_(height)
{
    port_ = listener_->port();
    // Stream key: salt = "DataStream-Salt" + streamConnectionID (unsigned decimal)
    const std::string salt = "DataStream-Salt" + streamConnectionIdDecimal;
    key_ = crypto::hkdfSha512(sharedSecret, salt, "DataStream-Output-Encryption-Key", 32);
    stop_.store(false);
    thread_ = std::thread([this] { run(); });
    LOG_INFO("Screen stream ready");
}

ScreenStream::~ScreenStream() { stop(); }

void ScreenStream::stop()
{
    if (stop_.exchange(true)) return;
    if (listener_) listener_->stop();
    if (thread_.joinable()) thread_.join();
}

void ScreenStream::requestKeyFrame()
{
    // The RTSP thread must not reset the decoder in the middle of a frame.
    resetRequested_.store(true);
}

void ScreenStream::run()
{
    while (!stop_.load()) {
        auto stream = listener_->accept(200);
        if (!stream) continue;
        LOG_INFO("Screen stream: phone connected");
        winStart_ = std::chrono::steady_clock::now();
        handleConnection(*stream);   // single connection, blocks until disconnect
        reportWindow(true);
    }
}

void ScreenStream::handleConnection(core::ITcpStream& stream)
{
    std::vector<uint8_t> activeCodecData;
    using Clock = std::chrono::steady_clock;
    constexpr auto retry = std::chrono::seconds(1);
    auto nextRequest = Clock::now() + retry;
    // Only the reader owns the gate. Poll timeouts also cover a sender that
    // stopped producing pictures while a recovery request was lost.
    auto applyReset = [&] {
        if (!resetRequested_.exchange(false)) return;
        if (video_) video_->reset();
        needsKeyFrame_ = true;
        nextRequest = Clock::now() + retry;
    };
    auto recover = [&](bool failed) {
        if (!configured_ || !needsKeyFrame_ || !onNeedKeyFrame_ || stop_.load()) return;
        if (codec_ == core::VideoCodec::HEVC && video_ &&
            video_->hevcStatus() == core::IVideoOutput::HevcStatus::RetryH264) return;
        const auto now = Clock::now();
        if (!failed && now < nextRequest) return;
        nextRequest = now + retry;
        onNeedKeyFrame_();
    };
    // The peer can keep the accepted socket open until it receives the RTSP
    // reply. Check for stop between short reads, retaining the 10s idle limit.
    auto readExact = [&](uint8_t* dst, size_t remaining) {
        constexpr int pollMs = 100;
        int idleMs = 0;
        while (remaining && !stop_.load()) {
            int n = stream.read(dst, remaining, pollMs);
            if (n < 0) {
                if (!stop_.load()) ++timing_.readEnd; // Includes clean TCP EOF.
                return false;
            }
            if (n == 0) {
                ++timing_.emptyPolls;
                applyReset();
                recover(false);
                idleMs += pollMs;
                if (idleMs >= kTimeoutMs) {
                    ++timing_.timeouts;
                    return false;
                }
                continue;
            }
            idleMs = 0;
            dst += n;
            remaining -= size_t(n);
        }
        return !stop_.load();
    };
    while (!stop_.load()) {
        uint8_t header[kHeaderLen];
        const auto beforeHeader = monoUs();
        if (!readExact(header, kHeaderLen)) return;
        const auto afterHeader = monoUs();

        const uint32_t bodyLen = uint32_t(header[0]) | (uint32_t(header[1]) << 8) |
                                 (uint32_t(header[2]) << 16) | (uint32_t(header[3]) << 24);
        const uint8_t opcode = header[4];
        if (bodyLen > kMaxBody) {
            ++timing_.oversize;
            return;
        }

        std::vector<uint8_t> body(bodyLen);
        if (!readExact(body.data(), bodyLen)) return;
        const auto arrivalUs = monoUs();
        applyReset();

        if (opcode == 1) {
            ++timing_.configs;
            // Geometry may change independently of the decoder configuration.
            if (video_) {
                video_->viewArea(readFloatLE(header + 0x10), readFloatLE(header + 0x14),
                                 readFloatLE(header + 0x20), readFloatLE(header + 0x24),
                                 readFloatLE(header + 0x28), readFloatLE(header + 0x2c));
            }
            // plaintext config frame: avcC/hvcC
            core::VideoCodec codec;
            std::vector<uint8_t> codecData;
            if (detectConfig(body, &codec, &codecData) && !codecData.empty()) {
                if (codec == codec_ && codecData == activeCodecData) continue;
                codec_ = codec;
                if (video_) video_->configure(codec, width_, height_, codecData);
                configured_ = true;
                needsKeyFrame_ = true;   // wait for a new keyframe after config change
                nextRequest = Clock::now() + retry;
                ++timing_.changed;
                LOG_INFO("Screen stream: received config frame (%s, %zu bytes)",
                         codec == core::VideoCodec::HEVC ? "hvcC" : "avcC", codecData.size());
                activeCodecData.swap(codecData);
            } else {
                ++timing_.invalidConfig;
            }
            continue;
        }

        if (opcode != 0) ++timing_.unknown;
        // opcode 0: encrypted video frame
        std::vector<uint8_t> pt;
        if (body.size() >= 16) {
            if (!crypto::chachaOpen(key_.data(), crypto::nonce64(counter_),
                                    header, kHeaderLen, body.data(), body.size(), &pt)) {
                ++timing_.authFail;
                return;   // authentication failed -> end stream
            }
            ++counter_;
        } else {
            ++timing_.shortBody;
            pt = std::move(body);   // defensive: treat a short body as plaintext (fallback)
        }

        auto annexb = avccToAnnexB(pt);
        if (annexb.empty() || !configured_) {
            ++timing_.unready;
            continue;
        }

        const bool ra = isRandomAccess(codec_, annexb.data(), annexb.size());
        const int64_t ptsUs = opcode == 0 && bodyLen >= 16 ? screenPtsUs(header) : -1;
        timing_.frame(beforeHeader, afterHeader, arrivalUs, ptsUs, bodyLen, ra);
        ++frames_;
        ++winFrames_;
        winBytes_ += annexb.size();
        if (frames_ <= 5 || frames_ % 300 == 0)
            LOG_INFO("Screen stream: video frame %zuB %s%s", annexb.size(), ra ? "IDR" : "non-IDR",
                     (needsKeyFrame_ && !ra) ? "(gated)" : "->decode");

        // IDR is self-contained (instant decoder refresh); the decoder resets the reference chain on IDR, so no explicit flush is needed.
        // NOTE: do not flush before the first frame is output — MediaCodec.flush() drops the CSD set at configure time, causing a permanent black screen.
        if (needsKeyFrame_ && !ra) {                    // gate: wait for a keyframe
            ++winGated_;
            recover(false);
            reportWindow();
            continue;
        }
        if (ra) needsKeyFrame_ = false;
        const auto beginFeed = monoUs();
        const bool failed = video_ && !video_->feedAnnexBTimed(annexb.data(), annexb.size(),
                                                               ptsUs, arrivalUs);
        if (video_) timing_.delivered(beginFeed, monoUs());
        if (failed) {
            needsKeyFrame_ = true;            // enqueue failed (dropped frame) -> re-arm the gate, wait for the next keyframe
            ++winDrop_;
            recover(true);
        }
        reportWindow();
    }
}

void ScreenStream::reportWindow(bool disconnected)
{
    const auto now = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - winStart_).count();
    if (!disconnected && ms < 5000) return;
    if (!disconnected) {
        const double sec = double(ms) / 1000.0;
        LOG_INFO("Screen stream: %.1fs, %llu frames (%.1f fps), %.0f KB/s, gated %llu, failed to deliver %llu",
                 sec, (unsigned long long)winFrames_, double(winFrames_) / sec,
                 double(winBytes_) / 1024.0 / sec, (unsigned long long)winGated_,
                 (unsigned long long)winDrop_);
    }
    const auto stamp = (long long)(monoUs() / 1000);
    const auto& t = timing_;
    LOG_INFO("Screen timing mono_ms=%lld tail=%d frames=%llu src_fps=%.2f pts_pairs=%zu "
             "pts_missing=%u pts_nonpositive=%u pts_jump=%u pts_ms=%s rx_ms=%s abs_err_ms=%s "
             "pts_slow=%u pts_burst=%u rx_slow=%u rx_burst=%u late=%u early=%u",
             stamp, int(disconnected), (unsigned long long)winFrames_, t.sourceFps(), t.pts.count,
             t.missing, t.nonpositive, t.jump, t.pts.format().c_str(), t.rx.format().c_str(),
             t.error.format().c_str(), t.ptsSlow, t.ptsBurst, t.rxSlow, t.rxBurst, t.late, t.early);
    LOG_INFO("Screen read mono_ms=%lld tail=%d header_ms=%s body_ms=%s parse_ms=%s feed_ms=%s "
             "feed_slow=%u key=%u gated=%llu failed=%llu config=%u changed=%u bad_config=%u "
             "unready=%u unknown=%u short_body=%u oversize=%u auth_fail=%u "
             "read_end=%u timeout=%u empty_polls=%u",
             stamp, int(disconnected), t.header.format().c_str(), t.body.format().c_str(),
             t.parse.format().c_str(), t.feed.format().c_str(), t.feedSlow, t.key,
             (unsigned long long)winGated_, (unsigned long long)winDrop_, t.configs, t.changed,
             t.invalidConfig, t.unready, t.unknown, t.shortBody, t.oversize, t.authFail,
             t.readEnd, t.timeouts, t.emptyPolls);
    const auto& p = t.peak;
    if (p.pts >= 0 ? p.rx - p.pts > 8000 : p.rx > 25000)
        LOG_INFO("Screen spike mono_ms=%lld tail=%d rx_ms=%.2f pts_ms=%.2f "
                 "header_ms=%.2f body_ms=%.2f prev_feed_ms=%.2f bytes=%u key=%d",
                 stamp, int(disconnected), p.rx / 1000., p.pts < 0 ? -1. : p.pts / 1000.,
                 p.header / 1000., p.body / 1000., p.previousFeed / 1000., p.bytes, int(p.key));
    timing_.reset(disconnected);
    winFrames_ = winBytes_ = winGated_ = winDrop_ = 0;
    winStart_ = now;
}

bool ScreenStream::detectConfig(const std::vector<uint8_t>& body, core::VideoCodec* codec,
                                std::vector<uint8_t>* codecData)
{
    // Scan for ASCII "hvcC"/"avcC" (bytes after the fourcc = avcC/hvcC box body)
    for (size_t i = 0; i + 4 <= body.size(); ++i) {
        if (std::memcmp(body.data() + i, "hvcC", 4) == 0) {
            *codec = core::VideoCodec::HEVC;
            codecData->assign(body.begin() + i + 4, body.end());
            return true;
        }
        if (std::memcmp(body.data() + i, "avcC", 4) == 0) {
            *codec = core::VideoCodec::H264;
            codecData->assign(body.begin() + i + 4, body.end());
            return true;
        }
    }
    // Fallback: looksLikeAvcC (bare avcC, no fourcc) — decided per the protocol
    if (body.size() >= 9 && (body[5] & 0x1f) >= 1) {
        const uint16_t spsLen = uint16_t((body[6] << 8) | body[7]);
        if (spsLen > 0 && (body[8] & 0x1f) == 7) {
            *codec = core::VideoCodec::H264;
            *codecData = body;
            return true;
        }
    }
    return false;
}

std::vector<uint8_t> ScreenStream::avccToAnnexB(const std::vector<uint8_t>& p)
{
    // already AnnexB -> short-circuit
    if (p.size() >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) return p;

    // Validate: the whole buffer is 4B big-endian length-prefixed NALUs and exactly filled
    size_t off = 0;
    while (off + 4 <= p.size()) {
        const uint32_t n = (uint32_t(p[off]) << 24) | (uint32_t(p[off + 1]) << 16) |
                           (uint32_t(p[off + 2]) << 8) | uint32_t(p[off + 3]);
        if (n == 0 || off + 4 + n > p.size()) return p;   // invalid -> return as-is
        off += 4 + n;
    }
    if (off != p.size()) return p;

    std::vector<uint8_t> out;
    out.reserve(p.size());
    off = 0;
    while (off + 4 <= p.size()) {
        const uint32_t n = (uint32_t(p[off]) << 24) | (uint32_t(p[off + 1]) << 16) |
                           (uint32_t(p[off + 2]) << 8) | uint32_t(p[off + 3]);
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), p.begin() + off + 4, p.begin() + off + 4 + n);
        off += 4 + n;
    }
    return out;
}

bool ScreenStream::isRandomAccess(core::VideoCodec codec, const uint8_t* d, size_t n)
{
    // Must scan the **entire access unit**, not just the first NAL:
    // A keyframe AU is commonly laid out as [SPS][PPS][IDR] (the phone inlines parameter sets at keyframes),
    // so looking only at the first NAL reads SPS(7) and classifies it as a "non-keyframe" — the gate then never opens,
    // with the symptom "config frame received, decoder created, but the screen stays black". Both real and fake phones hit this.
    //
    // Scanning this way is safe: H.264 payloads use emulation prevention bytes,
    // so 00 00 01 cannot appear inside a NAL payload and payload data is never mistaken for a start code.
    size_t i = 0;
    while (i + 3 <= n) {
        size_t sc = 0;
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) sc = 3;
            else if (d[i + 2] == 0 && i + 3 < n && d[i + 3] == 1) sc = 4;
        }
        if (sc == 0) { ++i; continue; }

        const size_t h = i + sc;            // NAL header byte
        if (h >= n) break;
        if (codec == core::VideoCodec::H264) {
            if ((d[h] & 0x1f) == 5) return true;            // IDR
        } else {
            const int type = (d[h] >> 1) & 0x3f;
            if (type >= 16 && type <= 21) return true;      // HEVC IRAP 16..21
        }
        i = h + 1;                          // continue to the next NAL
    }
    return false;
}

}  // namespace core::airplay
