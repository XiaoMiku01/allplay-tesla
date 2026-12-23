#include "iap_tunnel.h"

#include "airplay/control_cipher.h"
#include "crypto/hkdf.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <thread>
#include <utility>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "iAP tunnel test failed line %d: %s\n", __LINE__, #condition); \
    std::abort(); \
} } while (false)

namespace {
using namespace std::chrono_literals;
using Bytes = std::vector<uint8_t>;
const Bytes shared(32, 0x75);
const core::UdpPeer phone{{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 7, true};

struct Stream final : core::ITcpStream {
    core::UdpPeer source;
    Bytes bytes;
    size_t offset = 0;
    size_t fragment = 0;
    Stream(core::UdpPeer peer, Bytes input, size_t step)
        : source(peer), bytes(std::move(input)), fragment(step) {}
    core::UdpPeer peerAddress() const override { return source; }
    int read(uint8_t* buffer, size_t n, int) override {
        CHECK(source.valid && source.address == phone.address && source.scope == phone.scope);
        if (offset == bytes.size()) return -1;
        n = std::min({n, bytes.size() - offset, fragment});
        std::copy_n(bytes.data() + offset, n, buffer);
        offset += n;
        return int(n);
    }
    bool writeAll(const uint8_t*, size_t) override { std::abort(); }
    void close() override {}
};

struct Listener final : core::ITcpListener {
    std::deque<std::unique_ptr<core::ITcpStream>> clients;
    bool start(const std::string&, uint16_t, std::string*) override { std::abort(); }
    uint16_t port() const override { return 12345; }
    std::unique_ptr<core::ITcpStream> accept(int ms) override {
        if (clients.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return nullptr;
        }
        auto client = std::move(clients.front());
        clients.pop_front();
        return client;
    }
    void stop() override {}
};

Bytes record(const Bytes& body, const char* type = "comm")
{
    Bytes p(32);
    const auto size = uint32_t(p.size() + body.size());
    for (size_t i = 0; i < 4; ++i) p[i] = uint8_t(size >> (24 - i * 8));
    std::copy_n(type, 4, p.data() + 16);
    p.insert(p.end(), body.begin(), body.end());
    return p;
}

Bytes frames(const std::vector<Bytes>& blocks)
{
    const auto key = core::crypto::hkdfSha512(shared, "DataStream-Salt18446744073709551615",
                                              "DataStream-Output-Encryption-Key");
    core::airplay::ControlKeys keys{};
    std::copy(key.begin(), key.end(), keys.writeKey.begin());
    core::airplay::ControlCipher sender(keys);
    Bytes bytes;
    for (const auto& b : blocks) {
        auto frame = sender.encrypt(b.data(), b.size());
        bytes.insert(bytes.end(), frame.begin(), frame.end());
    }
    return bytes;
}

void exchange(const Bytes& bytes, const std::vector<Bytes>& expected, size_t fragment = 4096)
{
    auto listener = std::make_unique<Listener>();
    auto wrongScope = phone;
    ++wrongScope.scope;
    auto wrongAddress = phone;
    ++wrongAddress.address.back();
    for (auto peer : {core::UdpPeer{}, wrongAddress, wrongScope, phone})
        listener->clients.push_back(std::make_unique<Stream>(peer, bytes, fragment));
    bool opened = false, closed = false;
    std::vector<Bytes> got;
    allplay::IapTunnel tunnel(std::move(listener), shared, UINT64_MAX, phone,
        [&] { CHECK(!opened); opened = true; },
        [&](const Bytes& p) { CHECK(opened && !closed); got.push_back(p); },
        [&] { CHECK(!closed); closed = true; });
    CHECK(tunnel.port() == 12345);
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (!tunnel.finished() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(1ms);
    CHECK(tunnel.finished());
    tunnel.stop();
    CHECK(opened && closed && got == expected);
}
} // namespace

int main()
{
    const Bytes first{0xff, 0x55, 2, 0, 0xee, 0x10}, second{1, 2, 3, 4};
    auto packages = record(first);
    for (const auto& p : {record({5}, "sync"), record({}), record(second)})
        packages.insert(packages.end(), p.begin(), p.end());
    // Split the first package header between records, then fragment the TCP
    // stream at every byte, including within the length and authentication tag.
    auto wire = frames({Bytes(packages.begin(), packages.begin() + 3),
                        Bytes(packages.begin() + 3, packages.end())});
    exchange(wire, {first, second}, 1);
    exchange(wire, {first, second});
    const Bytes longBody(66000, 42);
    exchange(frames({record(longBody)}), {longBody});

    wire.back() ^= 1;
    exchange(wire, {});
    exchange(frames({{0, 0, 0, 31}, record(first)}), {});
    exchange(frames({{0, 64, 0, 1}, record(first)}), {});
    auto truncated = frames({record(first)});
    truncated.pop_back();
    exchange(truncated, {});

    allplay::IapTunnel pending(std::make_unique<Listener>(), shared, 0, phone,
        [] { std::abort(); }, [](const Bytes&) { std::abort(); }, [] { std::abort(); });
    pending.stop();
    CHECK(pending.finished());
    std::puts("iAP tunnel framing, peer binding, authentication and shutdown passed");
}
