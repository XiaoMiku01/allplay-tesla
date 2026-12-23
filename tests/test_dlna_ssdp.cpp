// Only use the loopback interface. The fake phone and another station use
// distinct 127/8 addresses. No external network or live receiver is needed.
#include "dlna_ssdp.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "SSDP test failed on line %d: %s\n", __LINE__, #x); \
    std::abort(); } } while (false)

constexpr char group[] = "239.255.255.250";
constexpr char local[] = "127.0.0.1";
constexpr char phone[] = "127.0.0.2";
constexpr char uuid[] = "5119e4fa-1c23-4aca-8da9-097774edec1d";
const std::string udn = std::string("uuid:") + uuid;
const std::string location = "LOCATION: http://127.0.0.1:18999/description.xml\r\n";
const std::set<std::string> targets = {
    "upnp:rootdevice", udn,
    "urn:schemas-upnp-org:device:MediaRenderer:1",
    "urn:schemas-upnp-org:service:AVTransport:1",
    "urn:schemas-upnp-org:service:RenderingControl:1",
    "urn:schemas-upnp-org:service:ConnectionManager:1"
};

sockaddr_in address(const char* ip, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, ip, &addr.sin_addr) == 1);
    addr.sin_port = htons(port);
    return addr;
}

struct Socket {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    Socket(const char* ip, unsigned index, bool listener = false) {
        CHECK(fd >= 0);
        const int on = 1;
        CHECK(!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)));
        CHECK(!setsockopt(fd, IPPROTO_IP, IP_RECVTTL, &on, sizeof(on)));
        sockaddr_in src = address(ip, listener ? 1900 : 0);
        CHECK(!bind(fd, reinterpret_cast<sockaddr*>(&src), sizeof(src)));
        ip_mreqn membership{};
        membership.imr_ifindex = int(index);
        membership.imr_address = address(local, 0).sin_addr;
        membership.imr_multiaddr = address(group, 0).sin_addr;
        CHECK(!setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &membership, sizeof(membership)));
        if (listener)
            CHECK(!setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)));
    }
    ~Socket() { close(fd); }

    void send(const std::string& text, const char* dest = local) const {
        auto to = address(dest, 1900);
        CHECK(sendto(fd, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&to),
                     sizeof(to)) == ssize_t(text.size()));
    }

    std::string read(bool notify = false) const {
        for (;;) {
            char data[2048];
            iovec iov{data, sizeof(data)};
            sockaddr_in source{};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
            msghdr msg{};
            msg.msg_name = &source;
            msg.msg_namelen = sizeof(source);
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof(control);
            auto n = recvmsg(fd, &msg, MSG_DONTWAIT);
            if (n < 0) break;
            if (source.sin_addr.s_addr != address(local, 0).sin_addr.s_addr) continue;
            CHECK(ntohs(source.sin_port) == 1900);
            if (notify) {
                auto* cm = CMSG_FIRSTHDR(&msg);
                CHECK(cm && cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_TTL);
                int ttl = 0;
                std::memcpy(&ttl, CMSG_DATA(cm), sizeof(ttl));
                CHECK(ttl == 1);
            }
            CHECK(n >= 4 && !std::memcmp(data + n - 4, "\r\n\r\n", 4));
            return std::string(data, size_t(n));
        }
        return {};
    }
};

std::string query(const std::string& st, bool multicast = false) {
    return std::string("M-SEARCH * HTTP/1.1\r\nhOSt: ") + (multicast ? group : local) +
        ":1900\r\nman: \"ssdp:discover\"\r\n" + (multicast ? "MX: 1\r\n" : "") +
        "sT:\t" + st + "\r\nUser-Agent: AllPlayTest\r\n\r\n";
}

std::string type(const std::string& packet, const std::string& field) {
    auto start = packet.find("\r\n" + field + ": ");
    CHECK(start != packet.npos);
    start += field.size() + 4;
    auto end = packet.find("\r\n", start);
    CHECK(end != packet.npos && end > start);
    auto name = packet.substr(start, end - start);
    CHECK(packet.find("USN: " + udn + (name == udn ? "" : "::" + name) + "\r\n") != packet.npos);
    return name;
}

void advertisements(const Socket& watcher, bool alive) {
    auto missing = targets;
    for (size_t i = 0; i < targets.size(); ++i) {
        auto packet = watcher.read(true);
        CHECK(packet.find("NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n") == 0);
        CHECK(packet.find(alive ? "NTS: ssdp:alive\r\n" : "NTS: ssdp:byebye\r\n") != packet.npos);
        CHECK((packet.find(location) != packet.npos) == alive);
        CHECK(missing.erase(type(packet, "NT")) == 1);
    }
    CHECK(missing.empty());
}

std::string response(allplay::DlnaSsdp& service, const Socket& sender) {
    auto limit = Clock::now() + 500ms;
    do {
        service.poll();
        const auto packet = sender.read();
        if (packet.empty()) {
            std::this_thread::sleep_for(1ms);
            continue;
        }
        CHECK(packet.find("HTTP/1.1 200 OK\r\n") == 0);
        CHECK(packet.find("EXT:\r\n") != packet.npos);
        CHECK(packet.find(location) != packet.npos);
        CHECK(packet.find("CACHE-CONTROL: max-age=180\r\n") != packet.npos);
        CHECK(packet.find("UPnP/1.0 AllPlay/1.0\r\n") != packet.npos);
        return type(packet, "ST");
    } while (Clock::now() < limit);
    CHECK(false);
    return {};
}

} // namespace

int main() {
    const unsigned index = if_nametoindex("lo");
    CHECK(index);
    Socket watcher(group, index, true), paired(phone, index), other("127.0.0.3", index);
    allplay::DlnaSsdp service;
    service.poll();
    CHECK(!service.start(local, 0, phone, uuid, 18999));
    CHECK(!service.start(local, unsigned(-1), phone, uuid, 18999));
    CHECK(!service.start("127.0.0.4", index, phone, uuid, 18999));
    CHECK(!service.start(local, index, local, uuid, 18999));
    CHECK(!service.start(local, index, group, uuid, 18999));
    CHECK(!service.start(local, index, phone, "bad\r\n", 18999));
    CHECK(!service.start(local, index, phone, uuid, 0));
    CHECK(service.start(local, index, phone, uuid, 18999));
    auto start = Clock::now();
    advertisements(watcher, true);

    // Multicast discovery yields six distinct unicast replies, only to the
    // paired sender's port. Devices not paired over CarPlay get none.
    paired.send(query("ssdp:all", true), group);
    other.send(query("ssdp:all", true), group);
    other.send(query("ssdp:all"));
    auto missing = targets;
    for (size_t i = 0; i < targets.size(); ++i)
        CHECK(missing.erase(response(service, paired)) == 1);
    CHECK(missing.empty() && paired.read().empty() && other.read().empty());
    for (const auto& name : targets) {
        paired.send(query(name));
        CHECK(response(service, paired) == name);
    }

    paired.send(query("urn:schemas-upnp-org:device:MediaServer:1"));
    paired.send(query("ssdp:all\r\nST: upnp:rootdevice"));
    paired.send(query("ssdp:all\r\nMX: 0"));
    paired.send(query("ssdp:all\r\nMX: bad"));
    paired.send(query("ssdp:all") + "body");
    paired.send(query("ssdp:all") + std::string(2100, 'x'));
    paired.send("M-SEARCH * HTTP/1.1\r\nHOST: 127.0.0.1:1900\r\nST: ssdp:all\r\n\r\n");
    paired.send("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                "MAN: \"ssdp:discover\"\r\nST: ssdp:all\r\n\r\n", group);
    service.poll();
    std::this_thread::sleep_until(start + 1050ms);
    service.poll();
    CHECK(paired.read().empty() && other.read().empty());
    advertisements(watcher, true);
    service.stop();
    service.stop();
    advertisements(watcher, false);
    CHECK(watcher.read().empty());

    CHECK(service.start(local, index, "127.0.0.3", uuid, 18999));
    paired.send(query("upnp:rootdevice"));
    other.send(query("upnp:rootdevice"));
    CHECK(response(service, other) == "upnp:rootdevice");
    CHECK(paired.read().empty());
    service.stop();
}
