#include "dlna_ssdp.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <string_view>

namespace allplay {
namespace {
using Text = std::string_view;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr uint16_t ssdpPort = 1900;
constexpr char multicastHost[] = "239.255.255.250:1900";
constexpr unsigned allTargets = (1u << 6) - 1;
constexpr char server[] = "SERVER: POSIX/1.0 UPnP/1.0 AllPlay/1.0\r\n";

bool parseIP(const std::string& text, in_addr& ip) {
    if (text.find('\0') != text.npos || inet_pton(AF_INET, text.c_str(), &ip) != 1) return false;
    const unsigned first = ntohl(ip.s_addr) >> 24;
    return first > 0 && first < 224;
}

bool validUuid(Text s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!std::strchr("0123456789abcdefABCDEF", s[i]) || !s[i]) return false;
    }
    return true;
}

bool onInterface(in_addr local, unsigned index) {
    char name[IF_NAMESIZE];
    ifaddrs* first = nullptr;
    if (!index || index > INT_MAX || !if_indextoname(index, name) || getifaddrs(&first)) return false;
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> list(first, freeifaddrs);
    for (auto* p = first; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !(p->ifa_flags & IFF_UP) ||
            std::strcmp(p->ifa_name, name)) continue;
        auto* addr = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
        if (addr->sin_addr.s_addr == local.s_addr) return true;
    }
    return false;
}

bool same(Text a, Text b) {
    return a.size() == b.size() && !strncasecmp(a.data(), b.data(), a.size());
}

Text trim(Text s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Return a view only for one complete discovery request. Never copy header
// values from the datagram into our replies.
Text search(Text packet, Text localHost, bool multicast) {
    constexpr Text start = "M-SEARCH * HTTP/1.1\r\n";
    if (packet.substr(0, start.size()) != start) return {};
    packet.remove_prefix(start.size());
    Text host, man, st, mx;
    while (packet != "\r\n") {
        auto end = packet.find("\r\n");
        if (end == Text::npos || !end) return {};
        const Text line = packet.substr(0, end);
        packet.remove_prefix(end + 2);
        for (unsigned char c : line) if ((c < 32 && c != '\t') || c == 127) return {};
        auto colon = line.find(':');
        if (colon == Text::npos || !colon) return {};
        Text key = trim(line.substr(0, colon));
        Text* part = same(key, "HOST") ? &host : same(key, "MAN") ? &man :
                     same(key, "ST") ? &st : same(key, "MX") ? &mx : nullptr;
        if (!part) continue;
        if (!part->empty()) return {};
        *part = trim(line.substr(colon + 1));
        if (part->empty()) return {};
    }
    if ((host != multicastHost && (multicast || host != localHost)) ||
        !same(man, "\"ssdp:discover\"")) return {};
    if (multicast || !mx.empty()) {
        if (mx.empty()) return {};
        unsigned seconds = 0;
        auto r = std::from_chars(mx.data(), mx.data() + mx.size(), seconds);
        if (r.ec != std::errc{} || r.ptr != mx.data() + mx.size() || !seconds) return {};
    }
    return st;
}

bool openSocket(int& fd, in_addr address) {
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0) return false;
    const int on = 1, off = 0;
    sockaddr_in bindTo{};
    bindTo.sin_family = AF_INET;
    bindTo.sin_port = htons(ssdpPort);
    bindTo.sin_addr = address;
    return !setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) &&
           !setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)) &&
           !setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &off, sizeof(off)) &&
           !bind(fd, reinterpret_cast<sockaddr*>(&bindTo), sizeof(bindTo));
}
} // namespace

struct DlnaSsdp::State {
    int groupSocket = -1, localSocket = -1, index = 0;
    in_addr group{}, local{}, phone{};
    std::string localHost;
    struct Target {
        std::string type, alive, bye, reply;
    };
    std::array<Target, 6> targets;
    struct Pending {
        uint16_t port = 0;
        unsigned mask = 0;
        Clock::time_point due{}, expires{};
    };
    std::array<Pending, 8> pending{};
    Clock::time_point nextAlive{}, nextBudget{};
    unsigned budget = 0;
    unsigned searches = 0, replies = 0, replyErrors = 0, announceErrors = 0;

    ~State() {
        if (groupSocket >= 0) close(groupSocket);
        if (localSocket >= 0) close(localSocket);
    }

    void describe(const std::string& ip, const std::string& uuid, uint16_t httpPort) {
        localHost = ip + ":1900";
        const std::string udn = "uuid:" + uuid;
        const std::string location = "LOCATION: http://" + ip + ":" +
                                     std::to_string(httpPort) + "/description.xml\r\n";
        const std::string common = "CACHE-CONTROL: max-age=180\r\n" + location + server;
        const std::string notify = std::string("NOTIFY * HTTP/1.1\r\nHOST: ") + multicastHost + "\r\n";
        targets[0].type = "upnp:rootdevice";
        targets[1].type = udn;
        targets[2].type = "urn:schemas-upnp-org:device:MediaRenderer:1";
        targets[3].type = "urn:schemas-upnp-org:service:AVTransport:1";
        targets[4].type = "urn:schemas-upnp-org:service:RenderingControl:1";
        targets[5].type = "urn:schemas-upnp-org:service:ConnectionManager:1";
        for (auto& t : targets) {
            const auto usn = "USN: " + udn + (t.type == udn ? "" : "::" + t.type) + "\r\n\r\n";
            const auto nt = "NT: " + t.type + "\r\n";
            t.alive = notify + common + nt + "NTS: ssdp:alive\r\n" + usn;
            t.bye = notify + nt + "NTS: ssdp:byebye\r\n" + usn;
            t.reply = "HTTP/1.1 200 OK\r\nEXT:\r\n" + common + "ST: " + t.type + "\r\n" + usn;
        }
    }

    bool send(in_addr dst, uint16_t port, const std::string& packet) const {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr = dst;
        addr.sin_port = htons(port);
        iovec iov{const_cast<char*>(packet.data()), packet.size()};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(in_pktinfo))]{};
        msghdr msg{};
        msg.msg_name = &addr;
        msg.msg_namelen = sizeof(addr);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        auto* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = IPPROTO_IP;
        cm->cmsg_type = IP_PKTINFO;
        cm->cmsg_len = CMSG_LEN(sizeof(in_pktinfo));
        in_pktinfo info{};
        info.ipi_ifindex = index;
        info.ipi_spec_dst = local;
        std::memcpy(CMSG_DATA(cm), &info, sizeof(info));
        return sendmsg(localSocket, &msg, MSG_DONTWAIT) == ssize_t(packet.size());
    }

    void report(Clock::time_point now) {
        // Keep this limit across restarts on the same service thread. Log
        // aggregate counts only, never fields from a packet.
        static thread_local Clock::time_point nextReport{};
        if (now < nextReport || !(replies || replyErrors || announceErrors)) return;
        std::fprintf(stderr, "[DLNA] ssdp_searches=%u replies=%u reply_errors=%u announce_errors=%u\n",
                     searches, replies, replyErrors, announceErrors);
        searches = replies = replyErrors = announceErrors = 0;
        nextReport = now + 10s;
    }

    void announce(bool alive) {
        for (const auto& t : targets)
            if (!send(group, ssdpPort, alive ? t.alive : t.bye)) ++announceErrors;
        if (announceErrors) report(Clock::now());
    }

    void receive(int fd, bool multicast, Clock::time_point now) {
        // Limit work per poll even when unrelated devices are advertising.
        for (int i = 0; i < 16; ++i) {
            char packet[2048];
            iovec iov{packet, sizeof(packet)};
            sockaddr_in from{};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(in_pktinfo))]{};
            msghdr msg{};
            msg.msg_name = &from;
            msg.msg_namelen = sizeof(from);
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof(control);
            ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
            if (n < 0) return;
            uint16_t port = ntohs(from.sin_port);
            if (!n || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || from.sin_family != AF_INET ||
                from.sin_addr.s_addr != phone.s_addr || port < 1024) continue;
            in_pktinfo info{};
            for (auto* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm))
                if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO &&
                    cm->cmsg_len >= CMSG_LEN(sizeof(info))) {
                    std::memcpy(&info, CMSG_DATA(cm), sizeof(info));
                    break;
                }
            if (info.ipi_ifindex != index ||
                info.ipi_addr.s_addr != (multicast ? group : local).s_addr) continue;
            const Text st = search(Text(packet, size_t(n)), localHost, multicast);
            unsigned mask = same(st, "ssdp:all") ? allTargets : 0;
            for (size_t j = 0; j < targets.size(); ++j)
                if (same(st, targets[j].type)) mask |= 1u << j;
            if (!mask) continue;
            ++searches;

            // Coalesce repeated searches from one source port. A short
            // stagger stays inside even MX: 1 without blocking this thread.
            Pending* slot = nullptr;
            for (auto& p : pending) {
                if (p.mask && p.port == port && now < p.expires) { slot = &p; break; }
                if (!p.mask || now >= p.expires) slot = &p;
            }
            if (!slot) continue;
            if (!slot->mask || slot->port != port || now >= slot->expires) {
                const auto delay = multicast ? (now.time_since_epoch() % 100ms) : 0ms;
                *slot = {port, 0, now + delay, now + 1s};
            }
            slot->mask |= mask;
        }
    }

    void poll() {
        const auto now = Clock::now();
        if (now >= nextAlive) {
            announce(true);
            nextAlive = now + 75s;
        }
        if (now >= nextBudget) {
            budget = 24;
            nextBudget = now + 1s;
        }
        receive(groupSocket, true, now);
        receive(localSocket, false, now);
        for (auto& p : pending) {
            if (!p.mask || now < p.due) continue;
            if (now < p.expires) {
                for (size_t i = 0; i < targets.size() && budget; ++i) {
                    if (!(p.mask & (1u << i))) continue;
                    if (send(phone, p.port, targets[i].reply)) ++replies;
                    else ++replyErrors;
                    --budget;
                }
            }
            p.mask = 0;
        }
        report(now);
    }
};

DlnaSsdp::DlnaSsdp() = default;
DlnaSsdp::~DlnaSsdp() { stop(); }

bool DlnaSsdp::start(const std::string& localIPv4, unsigned ifindex,
                     const std::string& pairedPhoneIPv4, const std::string& uuid,
                     uint16_t httpPort) {
    stop();
    auto s = std::make_unique<State>();
    if (!httpPort || !validUuid(uuid) || !parseIP(localIPv4, s->local) ||
        !parseIP(pairedPhoneIPv4, s->phone) || s->local.s_addr == s->phone.s_addr ||
        !onInterface(s->local, ifindex)) return false;
    s->index = int(ifindex);
    inet_pton(AF_INET, "239.255.255.250", &s->group);
    if (!openSocket(s->groupSocket, s->group) || !openSocket(s->localSocket, s->local))
        return false;
    ip_mreqn membership{};
    membership.imr_multiaddr = s->group;
    membership.imr_address = s->local;
    membership.imr_ifindex = s->index;
    const int ttl = 1;
    if (setsockopt(s->groupSocket, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)) ||
        setsockopt(s->localSocket, IPPROTO_IP, IP_MULTICAST_IF, &membership, sizeof(membership)) ||
        setsockopt(s->localSocket, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl))) return false;
    s->describe(localIPv4, uuid, httpPort);
    s->announce(true);
    s->nextAlive = Clock::now() + 1s; // repeat the initial set once for packet loss
    state_ = std::move(s);
    return true;
}

void DlnaSsdp::poll() {
    if (state_) state_->poll();
}

void DlnaSsdp::stop() {
    if (state_) state_->announce(false);
    state_.reset();
}
} // namespace allplay
