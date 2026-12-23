#include "park_proxy.h"
#include "park_video.h"
#include "port/udp.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <string_view>
#include <thread>
#include <utility>

namespace allplay {
bool parkPublicIp(const in_addr& address) {
    const uint32_t a = ntohl(address.s_addr);
    auto block = [a](uint32_t base, unsigned bits) {
        return (a >> (32 - bits)) == (base >> (32 - bits));
    };
    // Exclude special-use, carrier NAT, documentation, benchmarking,
    // link-local/cloud control, multicast and reserved address space.
    return !block(0,8) && !block(0x0a000000,8) && !block(0x64400000,10) &&
           !block(0x7f000000,8) && a != 0xa83f8110 && !block(0xa9fe0000,16) &&
           !block(0xac100000,12) && !block(0xc0000000,24) && !block(0xc0000200,24) &&
           !block(0xc01fc400,24) && !block(0xc034c100,24) && !block(0xc0586300,24) &&
           !block(0xc0a80000,16) && !block(0xc0af3000,24) && !block(0xc6120000,15) &&
           !block(0xc6336400,24) && !block(0xcb007100,24) && a < 0xe0000000;
}

bool parkPublicIp(const in6_addr& address) {
    const auto* p = address.s6_addr;
    // Only global unicast. Also exclude protocol assignments, transition
    // technologies, documentation, and special-purpose anycast ranges.
    return (p[0] & 0xe0) == 0x20 &&
           !(p[0] == 0x20 && p[1] == 0x01 && (p[2] < 2 || (p[2] == 0x0d && p[3] == 0xb8))) &&
           !(p[0] == 0x20 && p[1] == 0x02) &&
           !(p[0] == 0x3f && p[1] == 0xff && (p[2] & 0xf0) == 0) &&
           std::memcmp(p, "\x26\x20\x00\x4f\x80\x00", 6);
}

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Text = std::string_view;
using Ssl = std::unique_ptr<SSL, decltype(&SSL_free)>;
constexpr size_t blockSize = 16384;

struct Fd {
    int n = -1;
    Fd() = default;
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (n >= 0) close(n); }
};

bool publicName(Text name) {
    if (!name.empty() && name.back() == '.') name.remove_suffix(1);
    if (name.size() > 253 || name.find('.') == Text::npos) return false;
    for (Text suffix : {".localhost", ".local", ".localdomain", ".internal", ".lan", ".home.arpa"})
        if (name.size() >= suffix.size() &&
            !strncasecmp(name.data() + name.size() - suffix.size(), suffix.data(), suffix.size()))
            return false;
    for (;;) {
        auto end = name.find('.');
        auto label = name.substr(0, end);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
            return false;
        for (char c : label)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-')) return false;
        if (end == Text::npos) {
            // No alternate numeric forms that a proxy resolver could interpret as IPs.
            return label.find_first_not_of("0123456789") != Text::npos &&
                   strncasecmp(label.data(), "0x", 2);
        }
        name.remove_prefix(end + 1);
    }
}

// Require the raw URL authority to match curl's interpretation. In particular,
// do not let alternate IPv4 forms or escaped characters name phone loopback.
bool targetFor(const std::string& url, std::string& target, bool& local, uint16_t* cdn = nullptr) {
    if (url.size() > 8192) return false;
    bool tls = !strncasecmp(url.c_str(), "https://", 8);
    if (!tls && strncasecmp(url.c_str(), "http://", 7)) return false;
    for (unsigned char c : url)
        if (c <= 32 || c == 127 || c == '\\') return false;
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER))
        return false;
    auto part = [&](CURLUPart which, unsigned flags = 0) {
        char* p = nullptr;
        if (curl_url_get(parsed.get(), which, &p, flags)) return std::string{};
        std::unique_ptr<char, decltype(&curl_free)> result(p, curl_free);
        return std::string(p);
    };
    auto host = part(CURLUPART_HOST);
    auto port = part(CURLUPART_PORT, CURLU_DEFAULT_PORT);
    if (host.empty() || port.empty() || !part(CURLUPART_ZONEID).empty()) return false;
    target = host + ":" + port;
    Text authority(url);
    authority.remove_prefix(tls ? 8 : 7);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    if (authority != host && authority != target) return false;

    local = host == "127.0.0.1" || host == "[::1]";
    if (local) {
        unsigned n = 0;
        const auto r = std::from_chars(port.data(), port.data() + port.size(), n);
        return r.ec == std::errc{} && r.ptr == port.data() + port.size() &&
               n >= 1024 && n <= 65535 && authority == target;
    }
    if (port != (tls ? "443" : "80")) {
        // Some bilivideo delivery nodes use explicit media ports. Keep
        // this exception out of AirPlay CONNECT and unrelated domains.
        if (!cdn || (port != "4483" && port != "8082" && port != "9305") ||
            !publicName(host)) return false;
        for (const auto suffix : {Text(".bilivideo.cn"), Text(".bilivideo.com")}) {
            if (host.size() > suffix.size() &&
                !strncasecmp(host.data() + host.size() - suffix.size(), suffix.data(), suffix.size())) {
                *cdn = uint16_t(std::stoi(port));
                return true;
            }
        }
        return false;
    }
    in_addr v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) return parkPublicIp(v4);
    if (host.front() != '[') return publicName(host);
    in6_addr v6{};
    return host.back() == ']' &&
           inet_pton(AF_INET6, host.substr(1, host.size() - 2).c_str(), &v6) == 1 &&
           parkPublicIp(v6);
}
} // namespace

struct ParkProxy::Data {
    sockaddr_in6 peer{};
    std::string name, authorization;
    std::vector<uint8_t> psk, identity;

    ~Data() {
        OPENSSL_cleanse(psk.data(), psk.size());
        OPENSSL_cleanse(identity.data(), identity.size());
        OPENSSL_cleanse(authorization.data(), authorization.size());
    }

    // CarPlay uses an external TLS 1.3 PSK with a binary identity, not a
    // NUL-terminated TLS 1.2 PSK hint. Match Prelude's SHA-384 cipher suite.
    static int usePsk(SSL* ssl, const EVP_MD* md, const unsigned char** id,
                      size_t* length, SSL_SESSION** result) {
        const auto* data = static_cast<const Data*>(SSL_get_app_data(ssl));
        const unsigned char suite[] = {0x13, 0x02}; // TLS_AES_256_GCM_SHA384
        const auto* cipher = SSL_CIPHER_find(ssl, suite);
        if (!data || !cipher || (md && EVP_MD_type(md) != NID_sha384)) return 0;
        std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> session(
            SSL_SESSION_new(), SSL_SESSION_free);
        if (!session ||
            !SSL_SESSION_set_protocol_version(session.get(), TLS1_3_VERSION) ||
            !SSL_SESSION_set_cipher(session.get(), cipher) ||
            !SSL_SESSION_set1_master_key(session.get(), data->psk.data(), data->psk.size()))
            return 0;
        *id = data->identity.data();
        *length = data->identity.size();
        *result = session.release();
        return 1;
    }
};

ParkProxy::ParkProxy(std::unique_ptr<Data> data) : data_(std::move(data)) {}
ParkProxy::~ParkProxy() = default;

bool parkPublicUrl(const std::string& url) {
    std::string target;
    bool local = false;
    uint16_t cdn = 0;
    return targetFor(url, target, local, &cdn) && !local;
}

uint16_t parkCdnPort(const std::string& url) {
    std::string target;
    bool local = false;
    uint16_t cdn = 0;
    return targetFor(url, target, local, &cdn) && !local ? cdn : 0;
}

bool ParkPhoneMedia::matches(const std::string& url) const {
    if (url.size() > 8192 || url.compare(0, origin.size(), origin) ||
        (url.size() > origin.size() && url[origin.size()] != '/' && url[origin.size()] != '?'))
        return false;
    for (unsigned char c : url)
        if (c <= 32 || c == 127 || c == '\\') return false;
    return true;
}

std::shared_ptr<ParkResources> parkPhoneMedia(const std::string& url,
        const std::string& phoneIP, const std::string& localIP) {
    auto privateIP = [](const std::string& ip) {
        in_addr v{};
        if (ip.find('\0') != ip.npos || inet_pton(AF_INET, ip.c_str(), &v) != 1) return false;
        auto a = ntohl(v.s_addr);
        return (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8;
    };
    if (phoneIP == localIP || !privateIP(phoneIP) || !privateIP(localIP)) return {};
    // No hostnames, alternative encodings or credentials. Local media may
    // only be served from a non-privileged port chosen by this controller.
    auto prefix = (url.compare(0, 8, "https://") ? "http://" : "https://") + phoneIP + ":";
    if (url.compare(0, prefix.size(), prefix)) return {};
    Text port(url);
    port.remove_prefix(prefix.size());
    port = port.substr(0, port.find_first_of("/?"));
    if (port.empty() || port.size() > 5 || port.front() == '0') return {};
    uint16_t n = 0;
    auto parsed = std::from_chars(port.data(), port.data() + port.size(), n);
    if (parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() || n < 1024) return {};
    auto media = std::make_shared<ParkPhoneMedia>(
        ParkPhoneMedia{prefix + std::string(port), phoneIP, localIP, n});
    if (!media->matches(url)) return {};
    auto resources = std::make_shared<ParkResources>();
    resources->phoneMedia = std::move(media);
    return resources;
}

bool ParkProxy::isPhoneLocal(const std::string& url) {
    std::string target;
    bool local = false;
    return targetFor(url, target, local) && local;
}

std::shared_ptr<const ParkProxy> ParkProxy::create(
        const core::UdpPeer& peer, const std::string& url, uint16_t port,
        const std::vector<uint8_t>& psk, const std::vector<uint8_t>& identity,
        const std::string& authorization) {
    if (!peer.valid || port < 1024 || psk.size() != 32 || identity.empty() ||
        identity.size() > 256 || authorization.empty() || authorization.size() > 2048 ||
        authorization.front() == ' ' || url.size() > 128 ||
        url.compare(0, 8, "https://") != 0 || url.find('\0') != std::string::npos)
        return {};
    for (unsigned char c : authorization) if (c < 32 || c > 126) return {};

    auto name = url.substr(8);
    if (!name.empty() && name.back() == '/') name.pop_back();
    in6_addr addr{};
    if (!name.empty() && name.front() == '[' && name.back() == ']') {
        auto ip = name.substr(1, name.size()-2);
        const auto zone = ip.find('%');
        if (zone != std::string::npos) {
            auto supplied = ip.substr(zone+1);
            if (!peer.scope || (supplied != std::to_string(peer.scope) &&
                                supplied != "25" + std::to_string(peer.scope))) return {};
            ip.resize(zone);
        }
        if (inet_pton(AF_INET6, ip.c_str(), &addr) != 1) return {};
    } else {
        addr.s6_addr[10] = addr.s6_addr[11] = 0xff;
        if (inet_pton(AF_INET, name.c_str(), addr.s6_addr+12) != 1) return {};
    }
    if (std::memcmp(addr.s6_addr, peer.address.data(), peer.address.size()) ||
        IN6_IS_ADDR_UNSPECIFIED(&addr) || IN6_IS_ADDR_MULTICAST(&addr) ||
        bool(IN6_IS_ADDR_LINKLOCAL(&addr)) != bool(peer.scope)) return {};

    auto data = std::make_unique<Data>();
    data->peer.sin6_family = AF_INET6;
    data->peer.sin6_addr = addr;
    data->peer.sin6_scope_id = peer.scope;
    data->peer.sin6_port = htons(port);
    data->name = std::move(name);
    data->psk = psk;
    data->identity = identity;
    data->authorization = authorization;
    return std::shared_ptr<const ParkProxy>(new ParkProxy(std::move(data)));
}

// See usenocturne/prelude, crates/daemon/src/carplay_video/proxy.rs at
// 90a405ba. Keep the original HTTP(S) request, including origin TLS, in
// libcurl. The relay sees only the bytes on one authenticated CONNECT tunnel.
struct ParkProxyTunnel::Impl {
    std::shared_ptr<const ParkProxy> proxy;
    std::string target;
    std::function<bool()> cancelled;
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> route{nullptr, curl_slist_free_all};
    Fd phone, local;
    Ssl ssl{nullptr, SSL_free};
    std::atomic<bool> stopping{false};
    std::thread worker;

    ~Impl() {
        stopping.store(true);
        if (worker.joinable()) worker.join();
    }

    // During setup we run on the demuxer thread and may call its interrupt
    // function. After handoff the relay observes only the stop flag.
    bool active(Clock::time_point until) const {
        return !stopping.load() && Clock::now() < until && (!cancelled || !cancelled());
    }

    bool waitFor(int fd, short events, Clock::time_point until) const {
        pollfd p{fd, events, 0};
        while (active(until)) {
            int n = poll(&p, 1, 25);
            if (n > 0) return (p.revents & events) != 0;
            if (n < 0 && errno != EINTR) break;
        }
        return false;
    }

    bool retry(int result, Clock::time_point until) const {
        switch (SSL_get_error(ssl.get(), result)) {
            case SSL_ERROR_WANT_READ: return waitFor(phone.n, POLLIN, until);
            case SSL_ERROR_WANT_WRITE: return waitFor(phone.n, POLLOUT, until);
            default: return false;
        }
    }

    bool writePhone(Text data, Clock::time_point until) const {
        while (!data.empty() && active(until)) {
            ERR_clear_error();
            int n = SSL_write(ssl.get(), data.data(), int(data.size()));
            if (n > 0) data.remove_prefix(size_t(n));
            else if (!retry(n, until)) return false;
        }
        return data.empty();
    }

    bool writeLocal(Text data) const {
        while (!data.empty() && !stopping.load()) {
            ssize_t n = send(local.n, data.data(), data.size(), MSG_NOSIGNAL);
            if (n > 0) data.remove_prefix(size_t(n));
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // Decoder backpressure can last for the whole user pause.
                if (!waitFor(local.n, POLLOUT, Clock::time_point::max())) return false;
            } else if (n == 0 || errno != EINTR) return false;
        }
        return data.empty();
    }

    bool establish(std::string& early, const char*& stage, int& status) {
        const auto& data = *proxy->data_;
        const auto until = Clock::now() + 4s;
        stage = "tcp";
        phone.n = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
        if (phone.n < 0 || !active(until)) return false;
        int on = 1;
        setsockopt(phone.n, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        if (connect(phone.n, reinterpret_cast<const sockaddr*>(&data.peer), sizeof(data.peer))) {
            if (errno != EINPROGRESS || !waitFor(phone.n, POLLOUT, until)) return false;
            int error = 0;
            socklen_t len = sizeof(error);
            if (getsockopt(phone.n, SOL_SOCKET, SO_ERROR, &error, &len) || error) return false;
        }

        stage = "tls";
        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(
            SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
        if (!ctx || !SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION) ||
            !SSL_CTX_set_max_proto_version(ctx.get(), TLS1_3_VERSION) ||
            !SSL_CTX_set_ciphersuites(ctx.get(), "TLS_AES_256_GCM_SHA384")) return false;
        // Never send authorization over a certificate-based fallback session.
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, [](int, X509_STORE_CTX*) { return 0; });
        ssl.reset(SSL_new(ctx.get()));
        if (!ssl || !SSL_set_fd(ssl.get(), phone.n) ||
            !SSL_set_tlsext_host_name(ssl.get(), data.name.c_str()) ||
            !SSL_set_app_data(ssl.get(), proxy->data_.get())) return false;
        SSL_set_psk_use_session_callback(ssl.get(), ParkProxy::Data::usePsk);
        for (;;) {
            if (!active(until)) return false;
            ERR_clear_error();
            int n = SSL_connect(ssl.get());
            if (n == 1) break;
            if (!retry(n, until)) return false;
        }
        if (SSL_session_reused(ssl.get()) != 1) return false;

        stage = "connect";
        std::string request = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target +
                              "\r\nProxy-Authorization: ";
        request.reserve(request.size() + data.authorization.size() + 4);
        request.append(data.authorization).append("\r\n\r\n");
        const bool sent = writePhone(request, until);
        OPENSSL_cleanse(request.data(), request.size());
        if (!sent) return false;

        stage = "response";
        std::array<char, blockSize> response;
        size_t size = 0;
        while (size < response.size() && active(until)) {
            ERR_clear_error();
            int n = SSL_read(ssl.get(), response.data()+size, int(response.size()-size));
            if (n <= 0) {
                if (!retry(n, until)) return false;
                continue;
            }
            size += size_t(n);
            Text reply(response.data(), size);
            const auto end = reply.find("\r\n\r\n");
            if (end == Text::npos) continue;
            if (end < 12 || (reply.substr(0, 9) != "HTTP/1.1 " &&
                             reply.substr(0, 9) != "HTTP/1.0 ") ||
                (end != 12 && reply[12] != ' ')) return false;
            int code = 0;
            const auto r = std::from_chars(reply.data()+9, reply.data()+12, code);
            if (r.ec != std::errc{} || r.ptr != reply.data()+12 || code < 100 || code > 599)
                return false;
            status = code;
            if (status != 200) return false;
            early.assign(reply.substr(end + 4));
            return true;
        }
        return false;
    }

    void relay(const std::string& early) const {
        if (!writeLocal(early)) return;
        std::array<char, blockSize> buf;
        pollfd fds[2]{{phone.n, POLLIN, 0}, {local.n, POLLIN, 0}};
        while (!stopping.load()) {
            const bool pending = SSL_pending(ssl.get()) > 0;
            int ready = poll(fds, 2, pending ? 0 : 25);
            if (ready < 0) {
                if (errno == EINTR) continue;
                return;
            }
            if (fds[1].revents) {
                ssize_t n = recv(local.n, buf.data(), buf.size(), 0);
                if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
                if (n <= 0 || !writePhone(Text(buf.data(), size_t(n)), Clock::now() + 10s))
                    return;
            }
            if (pending || fds[0].revents) {
                ERR_clear_error();
                int n = SSL_read(ssl.get(), buf.data(), int(buf.size()));
                if (n > 0) {
                    if (!writeLocal(Text(buf.data(), size_t(n)))) return;
                    fds[0].events = POLLIN;
                } else {
                    // Post-handshake tickets may arrive before the GET. Keep
                    // servicing both directions on WANT_READ.
                    switch (SSL_get_error(ssl.get(), n)) {
                        case SSL_ERROR_WANT_READ: fds[0].events = POLLIN; break;
                        case SSL_ERROR_WANT_WRITE: fds[0].events = POLLOUT; break;
                        default: return;
                    }
                }
            }
        }
    }

    static curl_socket_t openSocket(void* opaque, curlsocktype purpose, curl_sockaddr*) noexcept {
        auto& s = *static_cast<Impl*>(opaque);
        if (purpose != CURLSOCKTYPE_IPCXN || s.phone.n >= 0) return CURL_SOCKET_BAD;
        Fd client;
        try {
            std::string early;
            const char* stage = "setup";
            int status = 0;
            if (!s.establish(early, stage, status)) {
                if (!s.cancelled || !s.cancelled())
                    std::fprintf(stderr, "[ParkVideo] proxy_error=%s status=%d\n", stage, status);
                return CURL_SOCKET_BAD;
            }
            int pair[2];
            if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair))
                return CURL_SOCKET_BAD;
            client.n = pair[0];
            s.local.n = pair[1];
            s.cancelled = {};
            s.worker = std::thread([&s, early = std::move(early)] {
                s.relay(early);
                shutdown(s.local.n, SHUT_RDWR);
                shutdown(s.phone.n, SHUT_RDWR);
            });
            return std::exchange(client.n, -1);
        } catch (...) {
            return CURL_SOCKET_BAD;
        }
    }

    static int connected(void* opaque, curl_socket_t, curlsocktype purpose) {
        return purpose == CURLSOCKTYPE_IPCXN && static_cast<Impl*>(opaque)->worker.joinable()
            ? CURL_SOCKOPT_ALREADY_CONNECTED : CURL_SOCKOPT_ERROR;
    }

    static int checkTunnel(void* opaque, char*, char*, int, int) {
        return static_cast<Impl*>(opaque)->worker.joinable()
            ? CURL_PREREQFUNC_OK : CURL_PREREQFUNC_ABORT;
    }
};

ParkProxyTunnel::ParkProxyTunnel() = default;
ParkProxyTunnel::~ParkProxyTunnel() = default;
void ParkProxyTunnel::stop() { impl_.reset(); }

bool ParkProxyTunnel::configure(CURL* easy, const std::shared_ptr<const ParkProxy>& proxy,
                                const std::string& url, std::function<bool()> cancelled) {
    if (!easy || !proxy || impl_ || (cancelled && cancelled())) return false;
    auto s = std::make_unique<Impl>();
    bool local = false;
    if (!targetFor(url, s->target, local)) return false;
    s->proxy = proxy;
    s->cancelled = std::move(cancelled);
    // Numeric placeholder avoids origin DNS on the receiver. The open
    // callback never connects to this address and can only return a private
    // socketpair. Forbid reuse in either direction across redirects/seeks.
    s->route.reset(curl_slist_append(nullptr, "::192.0.2.1:1"));
    if (!s->route ||
        curl_easy_setopt(easy, CURLOPT_URL, url.c_str()) ||
        curl_easy_setopt(easy, CURLOPT_PROXY, "") ||
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L) ||
        curl_easy_setopt(easy, CURLOPT_FRESH_CONNECT, 1L) ||
        curl_easy_setopt(easy, CURLOPT_FORBID_REUSE, 1L) ||
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L) ||
        curl_easy_setopt(easy, CURLOPT_CONNECT_TO, s->route.get()) ||
        curl_easy_setopt(easy, CURLOPT_OPENSOCKETDATA, s.get()) ||
        curl_easy_setopt(easy, CURLOPT_OPENSOCKETFUNCTION, Impl::openSocket) ||
        curl_easy_setopt(easy, CURLOPT_SOCKOPTDATA, s.get()) ||
        curl_easy_setopt(easy, CURLOPT_SOCKOPTFUNCTION, Impl::connected) ||
        curl_easy_setopt(easy, CURLOPT_PREREQDATA, s.get()) ||
        curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, Impl::checkTunnel))
        return false;
    impl_ = std::move(s);
    return true;
}
} // namespace allplay
