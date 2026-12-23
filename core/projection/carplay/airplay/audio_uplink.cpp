#include "airplay/audio_uplink.h"
#include "common/log.h"
#include "crypto/chacha20poly1305.h"
#include "crypto/hkdf.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <opus/opus.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <system_error>

namespace core::airplay {
namespace {

// RTP timestamps count samples in the negotiated profile. In particular,
// Siri uses a 24 kHz clock even when the host mixer runs at 48 kHz.
int monoRate(uint64_t format) {
    switch (format) {
    case 0x0004: return 8000;
    case 0x0010: case 0x10000000: return 16000;
    case 0x0040: case 0x20000000: return 24000;
    case 0x0100: return 32000;
    case 0x4000: case 0x40000000: return 48000;
    default: return 0; // Never guess a channel count or a compressed format.
    }
}

bool validFrame(int rate, uint64_t samples, bool opus) {
    if (!samples || samples > 2880) return false;
    if (!opus) return samples <= 1024;
    for (int us : {2500, 5000, 10000, 20000, 40000, 60000})
        if (samples * 1000000 == uint64_t(rate) * us) return true;
    return false;
}

} // namespace

std::unique_ptr<AudioUplink> AudioUplink::prepare(
        MakeAudioInput make, const UdpPeer& peer, IUdpSocket& socket,
        const bplist::NodePtr& setup, const std::vector<uint8_t>& secret) {
    using namespace bplist;
    auto get = [&](const char* name) { return dictGet(setup, name); };
    const auto input = get("input");
    const bool requested = boolOf(input) || (input && input->type == NodeType::Uint && input->u == 1);
    if (!requested || uintOf(get("type")) != 100 || !make) return {};
    const auto kind = get("audioType");
    const auto role = strOf(kind);
    const uint64_t port = uintOf(get("dataPort"));
    const uint64_t id = uintOf(get("streamConnectionID"));
    const uint64_t format = uintOf(get("audioFormat"));
    const bool opus = format >= 0x10000000;
    const int rate = monoRate(format);
    const auto spf = get("spf");
    const uint64_t samples = spf ? uintOf(spf) : rate / (opus ? 50 : 100);
    const bool voice = !kind || role == "speechRecognition" || role == "telephony" ||
                       role == "default" || role == "compatibility";
    if (!voice || !peer.valid || secret.empty() || !id || port < 1024 || port > 65535 ||
        !rate || !validFrame(rate, samples, opus)) {
        LOG_WARN("Microphone request declined: peer=%d voice=%d portValid=%d format=0x%llx spf=%llu",
                 int(peer.valid), int(voice), int(port >= 1024 && port <= 65535),
                 (unsigned long long)format, (unsigned long long)samples);
        return {};
    }
    auto result = std::unique_ptr<AudioUplink>(new AudioUplink(socket));
    result->peer_ = peer;
    result->port_ = static_cast<uint16_t>(port);
    result->rate_ = rate;
    result->samples_ = static_cast<int>(samples);
    result->opus_ = opus;
    result->make_ = make;
    result->key_ = crypto::hkdfSha512(secret, "DataStream-Salt" + std::to_string(id),
                                      "DataStream-Input-Encryption-Key", 32);
    if (result->key_.size() != 32) return {};
    return result;
}

AudioUplink::~AudioUplink() {
    pause();
    OPENSSL_cleanse(key_.data(), key_.size());
}

void AudioUplink::pause() {
    stopping_ = true;
    if (worker_.joinable()) worker_.join();
}

void AudioUplink::start() {
    if (running_) return;
    if (worker_.joinable()) worker_.join();
    stopping_ = false;
    running_ = true;
    try {
        worker_ = std::thread([this] {
            try { run(); }
            catch (...) { LOG_WARN("Microphone stopped after an input or transport error"); }
            running_ = false;
        });
    } catch (const std::system_error&) {
        running_ = false;
        LOG_WARN("Cannot start microphone worker");
    }
}

void AudioUplink::run() {
    using namespace std::chrono;
    using Clock = steady_clock;
    const int captureRate = opus_ ? 48000 : rate_;
    const int frameSize = samples_ * captureRate / rate_;
    const auto period = nanoseconds(int64_t(samples_) * 1000000000 / rate_);
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(nullptr, opus_encoder_destroy);
    if (opus_) {
        int error = 0;
        encoder.reset(opus_encoder_create(captureRate, 1, OPUS_APPLICATION_VOIP, &error));
        int band = rate_ == 16000 ? OPUS_BANDWIDTH_WIDEBAND :
                   rate_ == 24000 ? OPUS_BANDWIDTH_SUPERWIDEBAND : OPUS_BANDWIDTH_FULLBAND;
        if (!encoder || error != OPUS_OK ||
            opus_encoder_ctl(encoder.get(), OPUS_SET_MAX_BANDWIDTH(band)) != OPUS_OK ||
            opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(32000)) != OPUS_OK) {
            LOG_WARN("Cannot initialize microphone Opus encoder");
            return;
        }
    }

    // Each packet carries its own nonce suffix. Also avoid starting at the
    // same counter if the phone reuses a stream ID during a reconnect.
    uint64_t counter = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&counter), sizeof counter) != 1) return;
    std::vector<int16_t> pcm(frameSize);
    std::array<uint8_t, 2048> payload{};
    std::vector<uint8_t> packet;
    packet.reserve(12 + payload.size() + 24);
    const auto initialPackets = packets_;
    int peak = 0;
    unsigned sendFailures = 0;
    auto source = make_();
    if (stopping_ || !source || !source->open(captureRate)) return;
    LOG_INFO("Microphone opened codec=%s rate=%d spf=%d capture=%d",
             opus_ ? "Opus" : "LPCM", rate_, samples_, captureRate);
    auto next = Clock::now();
    while (!stopping_) {
        if (!source->read(pcm.data(), pcm.size(), stopping_) || stopping_) break;
        int bytes = frameSize * 2;
        if (encoder) {
            bytes = opus_encode(encoder.get(), pcm.data(), frameSize, payload.data(), 1275);
            if (bytes <= 0) { LOG_WARN("Microphone encode failed"); break; }
        } else {
            for (int i = 0; i < frameSize; ++i) {
                payload[2*i] = uint8_t(uint16_t(pcm[i]) >> 8);
                payload[2*i+1] = uint8_t(pcm[i]);
            }
        }
        // Pace a bursty capture device without queuing stale speech.
        auto now = Clock::now();
        if (now > next + period) next = now;
        while (!stopping_ && Clock::now() < next)
            std::this_thread::sleep_until(std::min(next, Clock::now() + milliseconds(5)));
        next += period;
        if (stopping_) break;

        packet.assign(12, 0);
        packet[0] = 0x80;
        packet[1] = 100; // MainAudio, zero SSRC
        packet[2] = uint8_t(packets_ >> 8);
        packet[3] = uint8_t(packets_);
        for (int i = 0; i < 4; ++i) packet[4+i] = uint8_t(timestamp_ >> (24 - 8*i));
        const auto nonce = crypto::nonce64(counter++);
        const auto sealed = crypto::chachaSeal(key_.data(), nonce, packet.data()+4, 8,
                                                payload.data(), size_t(bytes));
        if (sealed.size() != size_t(bytes) + 16) break;
        packet.insert(packet.end(), sealed.begin(), sealed.end());
        packet.insert(packet.end(), nonce.begin()+4, nonce.end());
        if (stopping_) break;
        timestamp_ += samples_;
        if (!socket_.sendTo(peer_, port_, packet.data(), packet.size())) {
            // Drop stale speech on a transient send error. Bound the time
            // that a broken transport can keep the capture device open.
            if (++sendFailures < 3) continue;
            LOG_WARN("Microphone UDP send failed repeatedly");
            break;
        }
        sendFailures = 0;
        // The transport can succeed even when a virtual source produces only zeroes.
        for (int16_t sample : pcm) peak = std::max(peak, std::abs(int(sample)));
        ++packets_;
    }
    source.reset();
    LOG_INFO("Microphone closed packets=%u peak=%d", packets_ - initialPackets, peak);
}

} // namespace core::airplay
