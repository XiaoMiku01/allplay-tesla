#include "dlna_http.h"
#include "dlna_renderer.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <list>
#include <map>
#include <string_view>
#include <utility>

namespace allplay {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Text = std::string_view;
constexpr size_t maxClients = 12, maxSubscriptions = 8;
constexpr size_t maxHeaders = 16384, maxBody = 256 * 1024;
constexpr unsigned leaseSeconds = 1800;
constexpr char server[] = "POSIX/1.0 UPnP/1.0 AllPlay/1.0";

struct Socket {
    int fd = -1;
    explicit Socket(int value = -1) : fd(value) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    void reset(int value = -1) {
        if (fd >= 0) ::close(fd);
        fd = value;
    }
    ~Socket() { reset(); }
};

bool unicast(const std::string& ip, sockaddr_in& address) {
    address.sin_family = AF_INET;
    if (ip.find('\0') != ip.npos || inet_pton(AF_INET, ip.c_str(), &address.sin_addr) != 1) return false;
    const auto first = ntohl(address.sin_addr.s_addr) >> 24;
    return first > 0 && first < 224;
}

bool wouldBlock() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

// Each pass performs at most one read and one write per socket.
bool receive(int fd, std::string& input) {
    char buffer[16384];
    const auto n = recv(fd, buffer, sizeof buffer, MSG_DONTWAIT);
    if (n <= 0) return n < 0 && wouldBlock();
    input.append(buffer, size_t(n));
    return true;
}

bool flush(int fd, std::string& output) {
    const auto n = send(fd, output.data(), std::min<size_t>(32768, output.size()), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n <= 0) return n < 0 && wouldBlock();
    output.erase(0, size_t(n));
    return true;
}

std::string lower(Text value) {
    std::string result(value);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

bool number(Text text, unsigned& value) {
    if (text.empty()) return false;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

const char* reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Payload Too Large";
        case 417: return "Expectation Failed";
        case 431: return "Request Header Fields Too Large";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "Internal Server Error";
    }
}

// Return only compiled-in names. Never print a sender-provided string.
const char* actionName(Text header) {
    const auto marker = header.rfind('#');
    if (marker == Text::npos) return "other";
    auto action = header.substr(marker + 1);
    if (!action.empty() && action.back() == '"') action.remove_suffix(1);
    for (auto name : {"SetAVTransportURI", "SetNextAVTransportURI", "Play", "Stop", "Pause",
                      "Seek", "Next", "Previous", "SetPlayMode", "GetMediaInfo", "GetPositionInfo",
                      "GetTransportInfo", "GetTransportSettings", "GetDeviceCapabilities",
                      "GetCurrentTransportActions", "GetVolume", "GetMute", "SetVolume", "SetMute",
                      "ListPresets", "SelectPreset", "GetProtocolInfo", "GetCurrentConnectionIDs",
                      "GetCurrentConnectionInfo"})
        if (action == name) return name;
    return "other";
}

struct Client {
    Socket socket;
    Time deadline;
    std::string input, output, method, path, initialSid;
    std::map<std::string, std::string> fields;
    unsigned length = 0;
    bool parsed = false, final = false;

    Client(int fd, Time now) : socket(fd), deadline(now + 5s) {}

    const std::string& header(const char* key) const {
        static const std::string missing;
        auto it = fields.find(key);
        return it == fields.end() ? missing : it->second;
    }

    void reply(int code, const std::string& body = {}, const std::string& extra = {}) {
        if (body.size() > maxBody) { reply(500); return; }
        output = "HTTP/1.1 " + std::to_string(code) + " " + reason(code) +
                 "\r\nSERVER: " + server + "\r\nConnection: close\r\nContent-Length: " +
                 std::to_string(body.size()) + "\r\n" + extra;
        if (!body.empty()) output += "Content-Type: text/xml; charset=\"utf-8\"\r\n";
        output += "\r\n";
        if (method != "HEAD") output += body;
        final = true;
    }

    // Accept exactly one bounded, length-delimited HTTP request. No
    // pipelining, chunked encoding, trailers or duplicate header fields.
    int parse(Text head) {
        for (unsigned char c : head)
            if ((c < 32 && c != '\r' && c != '\n' && c != '\t') || c == 127) return 400;
        auto line = [&] {
            auto pos = head.find("\r\n");
            auto value = head.substr(0, pos);
            head.remove_prefix(pos == Text::npos ? head.size() : pos + 2);
            return value;
        };
        auto request = line();
        const auto first = request.find(' '), last = request.rfind(' ');
        if (!first || first == last || request.find_first_of("\t\r\n") != Text::npos) return 400;
        const auto version = request.substr(last + 1);
        if (version != "HTTP/1.1" && version != "HTTP/1.0") return 400;
        method = request.substr(0, first);
        path = request.substr(first + 1, last - first - 1);
        if (path.empty() || path.front() != '/' || path.size() > 256 ||
            path.find_first_of(" #?") != path.npos) return 400;
        while (!head.empty()) {
            auto field = line();
            const auto colon = field.find(':');
            if (!colon || colon == Text::npos || field.find_first_of("\r\n") != Text::npos) return 400;
            auto name = lower(field.substr(0, colon));
            if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != name.npos) return 400;
            auto value = field.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
            if (fields.size() >= 64) return 431;
            if (!fields.emplace(std::move(name), value).second) return 400;
        }
        if (fields.count("transfer-encoding")) return 501;
        if (fields.count("content-length") && !number(header("content-length"), length)) return 400;
        if (length > maxBody) return 413;
        if (method == "POST" && !fields.count("content-length")) return 411;
        if (method != "POST" && length) return 400;
        if (fields.count("expect") && lower(header("expect")) != "100-continue") return 417;
        return 0;
    }
};

std::string newSid() {
    unsigned char random[16];
    if (getrandom(random, sizeof random, GRND_NONBLOCK) != sizeof random) return {};
    random[6] = (random[6] & 0x0f) | 0x40;
    random[8] = (random[8] & 0x3f) | 0x80;
    std::string sid = "uuid:";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < sizeof random; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) sid += '-';
        sid += hex[random[i] >> 4];
        sid += hex[random[i] & 15];
    }
    return sid;
}

struct Subscription {
    std::string sid, path, target, host;
    sockaddr_in peer{};
    uint32_t seq = 0;
    Time expires, next{}, deadline{};
    bool ready = false, connecting = false;
    Socket socket;
    std::string last, output, reply;

    // Exactly one numeric HTTP callback. No DNS, credentials, redirects,
    // cross-device delivery or requests to privileged phone ports.
    bool callback(Text value, const std::string& phone, const sockaddr_in& paired) {
        if (value.size() > 2048 || value.empty() || value.back() != '>' ||
            lower(value.substr(0, 8)) != "<http://") return false;
        value.remove_prefix(8);
        value.remove_suffix(1);
        for (unsigned char c : value)
            if (c <= 32 || c >= 127 || c == '<' || c == '>' || c == '#' || c == '\\') return false;
        const auto slash = value.find('/');
        const auto address = value.substr(0, slash);
        const auto colon = address.find(':');
        if (colon == Text::npos || address.substr(0, colon) != phone) return false;
        unsigned port;
        if (!number(address.substr(colon + 1), port) || port < 1024 || port > 65535) return false;
        target = slash == Text::npos ? "/" : value.substr(slash);
        host = address;
        peer = paired;
        peer.sin_port = htons(uint16_t(port));
        return true;
    }

    bool notify(const sockaddr_in& local, const std::string& body, Time now) {
        if (body.empty() || body.size() > maxBody) return false;
        if (last == body) return true;
        socket.reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        int fd = socket.fd;
        if (fd < 0 || bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof local) < 0) return false;
        connecting = connect(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof peer) < 0;
        if (connecting && errno != EINPROGRESS) return false;
        deadline = now + 3s;
        last = body;
        output = "NOTIFY " + target + " HTTP/1.1\r\nHost: " + host +
                 "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: " +
                 sid + "\r\nSEQ: " + std::to_string(seq) + "\r\nConnection: close\r\nContent-Length: " +
                 std::to_string(body.size()) + "\r\n\r\n" + body;
        return true;
    }

    bool progress(Time now) {
        if (socket.fd < 0) return true;
        if (now >= deadline) return false;
        if (connecting) {
            pollfd fd{socket.fd, POLLOUT, 0};
            const auto n = ::poll(&fd, 1, 0);
            if (n <= 0) return !n || errno == EINTR;
            int error = 0;
            socklen_t size = sizeof error;
            if (getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) return false;
            connecting = false;
        }
        if (!output.empty()) return flush(socket.fd, output);
        if (!receive(socket.fd, reply) || reply.size() > maxHeaders) return false;
        if (reply.find("\r\n\r\n") == reply.npos) return true;
        // A non-2xx response retires the subscription. Never follow Location.
        unsigned code;
        if ((reply.compare(0, 9, "HTTP/1.1 ") && reply.compare(0, 9, "HTTP/1.0 ")) ||
            !number(Text(reply).substr(9, 3), code) || code < 200 || code >= 300) return false;
        socket.reset();
        reply.clear();
        if (++seq == 0) seq = 1;
        return true;
    }
};
} // namespace

struct DlnaHttp::Impl {
    Socket listener;
    sockaddr_in local{}, paired{};
    uint16_t port = 0;
    std::string phone, uuid;
    DlnaRenderer& renderer;
    std::list<Client> clients;
    std::list<Subscription> subscriptions;
    std::map<std::pair<Text, int>, Time> nextLog; // only static names and local response codes
    Time window{};
    unsigned logged = 0;

    explicit Impl(DlnaRenderer& r) : renderer(r) {}

    void log(const char* name, int status, Time now, const DlnaReply* result = nullptr) {
        if (now >= window) { window = now + 1s; logged = 0; }
        auto& next = nextLog[{name, status}];
        if (logged >= 12 || now < next) return;
        const bool query = Text(name).substr(0, 3) == "Get" ||
                           Text(name) == "description" || Text(name) == "other";
        next = now + (query ? 15s : 200ms);
        ++logged;
        if (result && result->status >= 400)
            std::fprintf(stderr, "[DLNA] http=%s status=%d upnp=%u reason=%s didl_http=%d\n",
                         name, status, result->upnpCode, result->reason ? result->reason : "other",
                         int(result->publicDidlResource));
        else std::fprintf(stderr, "[DLNA] http=%s status=%d\n", name, status);
    }

    void subscribe(Client& c, Time now) {
        const auto& sid = c.header("sid");
        auto it = std::find_if(subscriptions.begin(), subscriptions.end(), [&](const auto& s) {
            return s.sid == sid && s.path == c.path && s.expires > now && s.ready;
        });
        if (c.method == "UNSUBSCRIBE") {
            if (c.fields.count("callback") || c.fields.count("nt")) return c.reply(400);
            if (it == subscriptions.end()) return c.reply(412);
            subscriptions.erase(it);
            return c.reply(200);
        }
        unsigned duration = leaseSeconds;
        if (c.fields.count("timeout")) {
            auto timeout = lower(c.header("timeout"));
            if (timeout != "second-infinite") {
                if (timeout.compare(0, 7, "second-") || !number(Text(timeout).substr(7), duration) ||
                    !duration) return c.reply(400);
                duration = std::min(duration, leaseSeconds);
            }
        }
        if (c.fields.count("sid")) {
            if (c.fields.count("callback") || c.fields.count("nt")) return c.reply(400);
            if (it == subscriptions.end()) return c.reply(412);
        } else {
            if (lower(c.header("nt")) != "upnp:event" || !c.fields.count("callback")) return c.reply(412);
            if (renderer.event(c.path).empty()) return c.reply(404);
            if (subscriptions.size() >= maxSubscriptions) return c.reply(503);
            it = subscriptions.emplace(subscriptions.end());
            if (!it->callback(c.header("callback"), phone, paired)) {
                subscriptions.erase(it);
                return c.reply(412);
            }
            it->sid = newSid();
            if (it->sid.empty()) { subscriptions.erase(it); return c.reply(503); }
            it->path = c.path;
            c.initialSid = it->sid;
        }
        it->expires = now + std::chrono::seconds(duration);
        c.reply(200, {}, "SID: " + it->sid + "\r\nTIMEOUT: Second-" + std::to_string(duration) + "\r\n");
    }

    void dispatch(Client& c, Time now) {
        if (c.method == "GET" || c.method == "HEAD") {
            auto doc = renderer.description(c.path, uuid, "AllPlay");
            if (c.path == "/description.xml" || c.path == "/dlna/device.xml")
                log("description", doc.empty() ? 404 : 200, now);
            if (doc.empty()) return c.reply(404);
            return c.reply(200, doc);
        }
        if (c.method == "POST") {
            const auto& action = c.header("soapaction");
            if (action.empty()) { log("other", 400, now); return c.reply(400); }
            auto result = renderer.soap(c.path, action, c.input);
            log(actionName(action), result.status, now, &result);
            return c.reply(result.status, result.body, "EXT:\r\n");
        }
        if (c.method == "SUBSCRIBE" || c.method == "UNSUBSCRIBE") return subscribe(c, now);
        c.reply(405);
    }

    bool service(Client& c, Time now) {
        if (now >= c.deadline) return false;
        if (!c.output.empty() && !flush(c.socket.fd, c.output)) return false;
        if (!c.output.empty()) return true;
        if (c.final) {
            // Send the initial event only after the SID response has gone out.
            if (!c.initialSid.empty()) {
                for (auto& s : subscriptions) if (s.sid == c.initialSid) s.ready = true;
                c.initialSid.clear();
            }
            return false;
        }
        if (!receive(c.socket.fd, c.input)) return false;
        if (!c.parsed) {
            auto end = c.input.find("\r\n\r\n");
            if (end == c.input.npos) {
                if (c.input.size() > maxHeaders) c.reply(431);
                return true;
            }
            const int error = end > maxHeaders ? 431 : c.parse(Text(c.input).substr(0, end));
            if (error) { c.reply(error); return true; }
            c.input.erase(0, end + 4);
            c.parsed = true;
            if (c.input.size() < c.length && c.fields.count("expect"))
                c.output = "HTTP/1.1 100 Continue\r\n\r\n";
        }
        if (c.input.size() > c.length) c.reply(400);
        else if (c.input.size() == c.length) dispatch(c, now);
        return true;
    }

    void step() {
        const auto now = Clock::now();
        for (int n = 0; n < 6 && clients.size() < maxClients; ++n) {
            sockaddr_in source{};
            socklen_t size = sizeof source;
            int fd = accept4(listener.fd, reinterpret_cast<sockaddr*>(&source), &size,
                             SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) break;
            if (source.sin_family != AF_INET || source.sin_addr.s_addr != paired.sin_addr.s_addr) {
                ::close(fd);
                continue;
            }
            clients.emplace_back(fd, now);
        }
        clients.remove_if([&](Client& c) {
            if (service(c, now)) return false;
            if (!c.initialSid.empty())
                subscriptions.remove_if([&](const auto& s) { return s.sid == c.initialSid; });
            return true;
        });
        subscriptions.remove_if([&](Subscription& s) {
            if (now >= s.expires || !s.progress(now)) return true;
            if (s.ready && s.socket.fd < 0 && now >= s.next) {
                s.next = now + 250ms;
                if (!s.notify(local, renderer.event(s.path), now)) return true;
            }
            return false;
        });
    }
};

DlnaHttp::DlnaHttp() = default;
DlnaHttp::~DlnaHttp() { stop(); }

bool DlnaHttp::start(const std::string& localIPv4, const std::string& pairedPhoneIPv4,
                     const std::string& uuid, DlnaRenderer& renderer) {
    stop();
    auto state = std::make_unique<Impl>(renderer);
    if (!unicast(localIPv4, state->local) || !unicast(pairedPhoneIPv4, state->paired) ||
        localIPv4 == pairedPhoneIPv4 || uuid.empty() || uuid.size() > 64) return false;
    state->phone = pairedPhoneIPv4;
    state->uuid = uuid;
    state->listener.reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    int fd = state->listener.fd;
    int reuse = 1;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0) return false;
    auto address = state->local;
    address.sin_port = htons(8192);
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) < 0) {
        if (errno != EADDRINUSE) return false;
        address.sin_port = 0;
        if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) < 0) return false;
    }
    socklen_t size = sizeof address;
    if (listen(fd, 8) < 0 || getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) < 0)
        return false;
    state->port = ntohs(address.sin_port);
    impl_ = std::move(state);
    return true;
}

void DlnaHttp::poll() { if (impl_) impl_->step(); }
void DlnaHttp::stop() { impl_.reset(); }
uint16_t DlnaHttp::port() const { return impl_ ? impl_->port : 0; }
} // namespace allplay
