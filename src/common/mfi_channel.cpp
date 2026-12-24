#include "mfi_channel.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace allplay {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;

struct Connection {
    int fd = -1;
    ~Connection() { if (fd >= 0) close(fd); }
    bool open(const char* path, uid_t owner, Clock::time_point deadline) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (!path || *path != '/' || std::strlen(path) >= sizeof addr.sun_path) return false;
        std::strcpy(addr.sun_path, path);
        // Allow time for rootd's power-on self-test, including during restarts.
        while (Clock::now() < deadline) {
            fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (fd < 0) return false;
            if (!connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr)) {
                ucred peer{};
                socklen_t len = sizeof peer;
                return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) &&
                       len == sizeof peer && peer.uid == owner;
            }
            if (errno != ENOENT && errno != ECONNREFUSED && errno != EAGAIN) return false;
            close(fd);
            fd = -1;
            std::this_thread::sleep_for(25ms);
        }
        return false;
    }

    Bytes receive(size_t limit, Clock::time_point deadline) const {
        pollfd p{fd, POLLIN, 0};
        while (Clock::now() < deadline) {
            auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (left <= 0ms) break;
            int n = poll(&p, 1, int(left.count()));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0 || !(p.revents & POLLIN)) break;
            Bytes data(limit);
            auto len = recv(fd, data.data(), data.size(), MSG_TRUNC);
            if (len <= 0 || size_t(len) > limit) break;
            data.resize(size_t(len));
            return data;
        }
        return {};
    }
};

class ChannelIdentity final : public core::mfi::IMfiIdentity {
    const std::string path_;
    const uid_t owner_;
    const Bytes cert_;
public:
    ChannelIdentity(const char* path, uid_t owner, Bytes cert)
        : path_(path), owner_(owner), cert_(std::move(cert)) {}
    const Bytes& certificate() const override { return cert_; }

    Bytes signDigest(const uint8_t* digest, size_t len, bool* ok) const override {
        if (ok) *ok = false;
        if (!digest || len != 32) return {};
        // No shared descriptors, retries of submitted challenges or identity
        // changes within a receiver lifetime, even when rootd restarts.
        Connection c;
        const auto deadline = Clock::now() + 4500ms;
        if (!c.open(path_.c_str(), owner_, Clock::now() + 1200ms) ||
            c.receive(kMfiMaxCertificate, deadline) != cert_ ||
            send(c.fd, digest, len, MSG_NOSIGNAL) != ssize_t(len)) return {};
        auto response = c.receive(64, deadline);
        if (response.size() != 64) return {};
        if (ok) *ok = true;
        return response;
    }
};
} // namespace

std::unique_ptr<core::mfi::IMfiIdentity> connectMfiChannel(const char* path, uid_t owner) {
    Connection c;
    const auto deadline = Clock::now() + 1200ms;
    if (!c.open(path, owner, deadline)) return nullptr;
    auto cert = c.receive(kMfiMaxCertificate, deadline);
    if (cert.empty()) return nullptr;
    return std::make_unique<ChannelIdentity>(path, owner, std::move(cert));
}
} // namespace allplay
