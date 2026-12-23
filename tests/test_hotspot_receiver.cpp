// Real Linux dual-stack sockets, with loopback addresses standing in for
// two successive hotspots. The shared subnet validator has its own tests.
#include "hotspot.h"
#include "posix/posix.h"

#include <arpa/inet.h>
#include <cassert>
#include <cstring>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace allplay::posix {
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

static Hotspot selected{};
static const char *phone = nullptr;

bool hotspot_read(const char *path, Hotspot *out) {
    assert(!std::strcmp(path, HOTSPOT_PATH));
    *out = selected;
    return selected.ip[0] != 0;
}

bool hotspot_contains(const Hotspot *ap, const char *peer) {
    assert(!std::strcmp(ap->ip, selected.ip) && ap->prefix == 24);
    return phone && !std::strcmp(peer, phone);
}

static void check(core::ITcpListener& listener, const char *local, const char *peer, bool allow) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    assert(fd >= 0 && inet_pton(AF_INET, peer, &addr.sin_addr) == 1);
    assert(!bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr));
    addr.sin_port = htons(listener.port());
    assert(inet_pton(AF_INET, local, &addr.sin_addr) == 1);
    assert(!connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr));
    auto stream = listener.accept(1000);
    assert(bool(stream) == allow);
    if (allow) {
        assert(stream->peerAddress().valid);
        stream->close();
    }
    // A refused connection must also release the accepted descriptor.
    pollfd p{fd, POLLIN, 0};
    char c;
    assert(poll(&p, 1, 1000) == 1 && read(fd, &c, 1) == 0);
    close(fd);
}

int main() {
    auto control = allplay::posix::makeTcpListener();
    std::string error;
    assert(control->start("::", 0, &error) && control->port());
    check(*control, "127.0.0.1", "127.0.0.2", false);

    selected = {"lo", "127.0.0.1", 24, if_nametoindex("lo")};
    assert(selected.index);
    phone = "127.0.0.2";
    check(*control, selected.ip, phone, true);
    check(*control, "127.0.1.1", phone, false);
    check(*control, selected.ip, "127.0.1.2", false);
    ++selected.index;
    check(*control, selected.ip, phone, false);
    --selected.index;

    // The advertised IPv4 endpoint never authorizes a native IPv6 client.
    const int fd = socket(AF_INET6, SOCK_STREAM, 0);
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_loopback;
    v6.sin6_port = htons(control->port());
    assert(fd >= 0 && !connect(fd, reinterpret_cast<sockaddr*>(&v6), sizeof v6));
    assert(!control->accept(1000));
    close(fd);

    // Change the endpoint without restarting the listener.
    std::strcpy(selected.ip, "127.0.1.1");
    phone = "127.0.1.2";
    check(*control, "127.0.0.1", phone, false);
    check(*control, selected.ip, phone, true);
    selected = {};
    check(*control, "127.0.1.1", phone, false);

    auto media = allplay::posix::makeTcpListener();
    assert(media->start("", 0, &error) && media->port());
    check(*media, "127.0.0.1", "127.0.0.2", true);
}
