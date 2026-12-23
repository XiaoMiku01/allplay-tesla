// Exercise the actual libcurl transport against a loopback-only fake phone.
// All PSKs, identities, and authorization strings here are test fixtures.
#include "park_proxy.h"
#include "port/udp.h"

#include <arpa/inet.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {
using namespace allplay;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "park proxy failed at line %d: %s\n", __LINE__, #expr); \
    std::abort(); } } while (false)

const Bytes key(32, 0x6d), identity{0, 0x42, 0xfe, 0, 0xc0};
const std::string auth = "Basic dGVzdDp0ZXN0";
const std::string body(128 * 1024 + 7, 'v');

core::UdpPeer peer(const char* address, uint32_t scope = 0) {
    core::UdpPeer p;
    CHECK(inet_pton(AF_INET6, address, p.address.data()) == 1);
    p.scope = scope;
    p.valid = true;
    return p;
}

void checkPolicy(CURL* easy) {
    for (auto port : {4483, 8082, 9305}) {
        auto url = "https://n1.mcdn.bilivideo.cn:" + std::to_string(port) + "/movie.mp4?x=1";
        CHECK(parkPublicUrl(url) && parkCdnPort(url) == port);
    }
    for (auto url : {"https://cdn.bilivideo.cn.attacker.example:4483/a", "http://notbilivideo.cn:8082/",
                     "http://v.bilivideo.cn:9999/", "http://v.bilivideo.cn@192.168.1.1:8082/",
                     "https://127.0.0.1:4483/", "http://cdn.example.org:9305/v"}) {
        CHECK(!parkCdnPort(url) && !parkPublicUrl(url));
    }
    auto v6 = peer("fe80::2", 3);
    auto mapped = peer("::ffff:192.168.22.20");
    auto proxy = ParkProxy::create(v6, "https://[fe80::2]/", 49152, key, identity, auth);
    CHECK(proxy);
    CHECK(ParkProxy::create(v6, "https://[fe80::2%253]", 49152, key, identity, auth));
    CHECK(!ParkProxy::create(v6, "https://[fe80::2%254]", 49152, key, identity, auth));
    CHECK(!ParkProxy::create(peer("fe80::2"), "https://[fe80::2]", 49152, key, identity, auth));
    CHECK(!ParkProxy::create({}, "https://[fe80::2]", 49152, key, identity, auth));
    const auto url = "https://192.168.22.20";
    CHECK(ParkProxy::create(mapped, url, 49152, key, identity, auth));
    for (auto bad : {"http://192.168.22.20", "https://192.168.22.21", "https://phone.local",
                     "https://[::1]", "https://192.168.22.20/path", "https://192.168.22.20:49152"})
        CHECK(!ParkProxy::create(mapped, bad, 49152, key, identity, auth));
    CHECK(!ParkProxy::create(mapped, url, 0, key, identity, auth));
    CHECK(!ParkProxy::create(mapped, url, 49152, {}, identity, auth));
    CHECK(!ParkProxy::create(mapped, url, 49152, key, {}, auth));
    CHECK(!ParkProxy::create(mapped, url, 49152, key, identity, ""));
    CHECK(!ParkProxy::create(mapped, url, 49152, key, identity, "bad\r\nProxy: foo"));

    CHECK(ParkProxy::isPhoneLocal("http://127.0.0.1:49152/path"));
    CHECK(ParkProxy::isPhoneLocal("https://[::1]:49152/path"));
    CHECK(!ParkProxy::isPhoneLocal("https://media.example/"));
    ParkProxyTunnel tunnel;
    CHECK(!tunnel.configure(easy, {}, "http://127.0.0.1:49152", {}));
    CHECK(!tunnel.configure(easy, proxy, "https://media.example/video", [] { return true; }));
    for (auto bad : {"file:///tmp/m.m3u8", "http://127.0.0.1/", "http://127.1:49152/",
                     "http://127.0.0.2:49152/", "http://2130706433:49152/", "http://127.0.0.1./",
                     "http://[::ffff:127.0.0.1]/", "http://[::1]:22/", "https://172.16.0.5/",
                     "https://[fe80::1%253]/", "https://[fc00::3]/", "http://100.64.0.1/",
                     "http://169.254.169.254/", "http://localhost:49152/", "https://a.LOCAL/",
                     "http://u:p@video.example/", "http://video.example:443/",
                     "http://user%0a.example/", "http://host\r\n.example/"}) {
        CHECK(!ParkProxy::isPhoneLocal(bad));
        CHECK(!tunnel.configure(easy, proxy, bad, {}));
    }
    for (auto good : {"http://127.0.0.1:49152/", "https://[::1]:49152/", "https://media.example/",
                      "https://[2606:4700:4700::1111]/", "http://8.8.8.8/"}) {
        CHECK(tunnel.configure(easy, proxy, good, {}));
        curl_easy_reset(easy);
        tunnel.stop();
    }
}

int findPsk(SSL* ssl, const unsigned char* id, size_t length, SSL_SESSION** session) {
    CHECK(length == identity.size() && !std::memcmp(id, identity.data(), length));
    const unsigned char suite[]{0x13, 0x02};
    *session = SSL_SESSION_new();
    CHECK(*session);
    CHECK(SSL_SESSION_set_protocol_version(*session, TLS1_3_VERSION));
    CHECK(SSL_SESSION_set_cipher(*session, SSL_CIPHER_find(ssl, suite)));
    CHECK(SSL_SESSION_set1_master_key(*session, key.data(), key.size()));
    return 1;
}

std::string readHeader(SSL* ssl) {
    std::string data;
    while (data.find("\r\n\r\n") == std::string::npos) {
        char buf[2048];
        int n = SSL_read(ssl, buf, sizeof(buf));
        CHECK(n > 0 && data.size() < 8192);
        data.append(buf, size_t(n));
    }
    return data;
}

void sendText(SSL* ssl, const std::string& s) {
    CHECK(SSL_write(ssl, s.data(), int(s.size())) == int(s.size()));
}

enum class Case { Local, Public, OriginTLS, WrongPsk, Refused, Oversize, Stall };

void serve(int fd, const std::string& target, Case mode) {
    const timeval timeout{3, 0};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)));
    if (mode == Case::Stall) {
        // Wait until the receiver interrupts the pending handshake.
        char buf[4096];
        while (recv(fd, buf, sizeof(buf), 0) > 0) {}
        return;
    }
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(
        SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    CHECK(ctx && SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION));
    CHECK(SSL_CTX_set_ciphersuites(ctx.get(), "TLS_AES_256_GCM_SHA384"));
    SSL_CTX_set_psk_find_session_callback(ctx.get(), findPsk);
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(ctx.get()), SSL_free);
    auto* s = ssl.get();
    CHECK(s && SSL_set_fd(s, fd));
    int accepted = SSL_accept(s);
    if (mode == Case::WrongPsk) {
        CHECK(accepted != 1);
        return;
    }
    CHECK(accepted == 1 && SSL_session_reused(s));
    CHECK(readHeader(s) == "CONNECT " + target + " HTTP/1.1\r\nHost: " + target +
                           "\r\nProxy-Authorization: " + auth + "\r\n\r\n");
    if (mode == Case::Refused) {
        sendText(s, "HTTP/1.1 407 Proxy Authentication Required\r\n\r\n");
        return;
    }
    if (mode == Case::Oversize) {
        sendText(s, "HTTP/1.1 200 OK\r\nX: " + std::string(16384, 'a') + "\r\n\r\n");
        return;
    }
    sendText(s, "HTTP/1.1 200 Connection ");
    sendText(s, "established\r\n\r\n");
    if (mode == Case::OriginTLS) {
        // Curl must send an inner TLS ClientHello, never plaintext HTTP.
        unsigned char bytes[4096];
        CHECK(SSL_read(s, bytes, sizeof(bytes)) >= 6 && bytes[0] == 22 && bytes[5] == 1);
        return;
    }
    const auto get = readHeader(s);
    const auto host = mode == Case::Local ? target : "media.invalid";
    CHECK(get.find("GET /video?a=b HTTP/1.1\r\n") == 0);
    CHECK(get.find("\r\nHost: " + host + "\r\n") != std::string::npos);
    CHECK(get.find("\r\nRange: bytes=7-\r\n") != std::string::npos);
    CHECK(get.find("Authorization") == std::string::npos && get.find(auth) == std::string::npos);
    sendText(s, "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body);
    SSL_shutdown(s);
}

size_t collect(char* data, size_t size, size_t count, void* opaque) {
    static_cast<std::string*>(opaque)->append(data, size * count);
    return size * count;
}

void exchange(CURL* easy, Case mode) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    CHECK(!listen(listener, 1));
    socklen_t length = sizeof(addr);
    CHECK(!getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &length));
    const std::string target = mode == Case::Local ? "127.0.0.1:49152" :
        mode == Case::OriginTLS ? "media.invalid:443" : "media.invalid:80";
    const std::string url = (mode == Case::OriginTLS ? "https://" : "http://") +
        (mode == Case::Local ? target : "media.invalid") + "/video?a=b";
    std::thread phone([&] {
        pollfd p{listener, POLLIN, 0};
        CHECK(poll(&p, 1, 3000) > 0);
        int fd = accept(listener, nullptr, nullptr);
        CHECK(fd >= 0);
        serve(fd, target, mode);
        close(fd);
    });

    auto proxy = ParkProxy::create(peer("::ffff:127.0.0.1"), "https://127.0.0.1",
        ntohs(addr.sin_port), mode == Case::WrongPsk ? Bytes(32, 0x01) : key, identity, auth);
    CHECK(proxy);
    ParkProxyTunnel tunnel;
    std::string result;
    curl_easy_reset(easy);
    CHECK(!curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L));
    CHECK(!curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1));
    CHECK(!curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L));
    CHECK(!curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, collect));
    CHECK(!curl_easy_setopt(easy, CURLOPT_WRITEDATA, &result));
    CHECK(!curl_easy_setopt(easy, CURLOPT_RANGE, "7-"));
    const auto start = Clock::now();
    CHECK(tunnel.configure(easy, proxy, url, [&] {
        return mode == Case::Stall && Clock::now() >= start + 100ms;
    }));
    const auto code = curl_easy_perform(easy);
    tunnel.stop();
    if (mode == Case::Stall) CHECK(Clock::now() - start < 1s);
    if (mode == Case::Local || mode == Case::Public) {
        CHECK(code == CURLE_OK && result == body);
    } else {
        CHECK(code != CURLE_OK && result.empty());
    }
    phone.join();
    close(listener);
}
} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);
    CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    CURL* easy = curl_easy_init();
    CHECK(easy);
    checkPolicy(easy);
    for (auto mode : {Case::Local, Case::Public, Case::OriginTLS, Case::WrongPsk,
                      Case::Refused, Case::Oversize, Case::Stall})
        exchange(easy, mode);
    curl_easy_cleanup(easy);
    curl_global_cleanup();
}
