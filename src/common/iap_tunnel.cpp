#include "iap_tunnel.h"

#include "airplay/control_cipher.h"
#include "crypto/hkdf.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace allplay {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int pollMs = 100;
constexpr size_t headerSize = 32;
constexpr size_t maxPackage = 4 * 1024 * 1024;

uint32_t packageSize(const uint8_t* p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
} // namespace

IapTunnel::IapTunnel(std::unique_ptr<core::ITcpListener> bound,
                     const std::vector<uint8_t>& shared, uint64_t seed,
                     const core::UdpPeer& peer, Notify onOpen, Receive onData, Notify onClose)
    : port_(bound ? bound->port() : 0)
{
    // Unlike the video stream, the iAP DataStream always uses the unsigned
    // SETUP seed, including when streamConnectionID is present.
    auto key = shared.empty() ? std::vector<uint8_t>{} :
        core::crypto::hkdfSha512(shared, "DataStream-Salt" + std::to_string(seed),
                                 "DataStream-Output-Encryption-Key", 32);
    reader_ = std::thread([this, listener = std::move(bound), key = std::move(key), peer,
                           opened = std::move(onOpen), data = std::move(onData),
                           closed = std::move(onClose)]() mutable {
        const char* reason = "invalid_setup";
        unsigned rejected = 0;
        if (port_ && peer.valid && key.size() == 32 && data) {
            const auto deadline = Clock::now() + 15s;
            reason = "accept_timeout";
            while (!stopping_ && Clock::now() < deadline) {
                auto stream = listener->accept(pollMs);
                if (!stream || stopping_) continue;
                const auto source = stream->peerAddress();
                if (!source.valid || source.address != peer.address || source.scope != peer.scope) {
                    ++rejected;
                    stream->close();
                    continue;
                }
                // Do not allow a second connection to restart the same stream.
                listener->stop();
                listener.reset();
                std::fputs("[iAP2] link=projection tunnel=connected\n", stderr);
                if (opened) opened();
                reason = receive(*stream, key, data);
                stream->close();
                break;
            }
        }
        if (listener) listener->stop();
        std::fprintf(stderr, "[iAP2] link=projection tunnel=closed reason=%s "
                     "rejected=%u frames=%u comm=%u ignored=%u\n",
                     stopping_ ? "stop" : reason, rejected, frames_, comm_, ignored_);
        if (!stopping_ && closed) closed();
        finished_ = true;
    });
}

IapTunnel::~IapTunnel() { stop(); }

void IapTunnel::stop()
{
    // Only the reader owns the sockets. A bounded poll avoids closing a file
    // descriptor while another thread is using it.
    stopping_ = true;
    if (reader_.joinable()) reader_.join();
}

const char* IapTunnel::receive(core::ITcpStream& stream, const std::vector<uint8_t>& readKey,
                               const Receive& onData)
{
    // The transport uses the same length-prefixed authenticated frames as
    // AirPlay control, but with a separate key and counter.
    core::airplay::ControlKeys keys{};
    std::copy(readKey.begin(), readKey.end(), keys.readKey.begin());
    core::airplay::ControlCipher cipher(keys);
    std::array<uint8_t, 16384> chunk;
    std::vector<uint8_t> packets, plain;
    const auto deadline = Clock::now() + 15s;
    while (!stopping_) {
        // A quiet connection after identification is normal when there are
        // no subscriptions. Only time out the initial exchange.
        if (!comm_ && Clock::now() >= deadline) return "comm_timeout";
        const int n = stream.read(chunk.data(), chunk.size(), pollMs);
        if (n < 0) return "peer_closed";
        if (!n) continue;
        cipher.feed(chunk.data(), size_t(n));
        while (!stopping_ && cipher.next(&plain)) {
            ++frames_;
            // An APTransportPackage can span several authenticated records,
            // and one record can contain several packages.
            packets.insert(packets.end(), plain.begin(), plain.end());
            size_t offset = 0;
            while (!stopping_ && packets.size() - offset >= 4) {
                const auto* p = packets.data() + offset;
                const size_t size = packageSize(p);
                if (size < headerSize || size > maxPackage) return "invalid_package";
                if (packets.size() - offset < size) break;
                if (size > headerSize && !std::memcmp(p + 16, "comm", 4)) {
                    if (++comm_ == 1) std::fputs("[iAP2] link=projection tunnel=first_comm\n", stderr);
                    onData(std::vector<uint8_t>(p + headerSize, p + size));
                } else {
                    ++ignored_;
                }
                offset += size;
            }
            if (offset) packets.erase(packets.begin(), packets.begin() + offset);
        }
        if (cipher.failed()) return "authentication_failed";
    }
    return "stop";
}

} // namespace allplay
