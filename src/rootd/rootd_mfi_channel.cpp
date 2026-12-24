#include "mfi_channel.h"
#include "rootd_control.h"

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace allplay {
namespace {
int listener = -1, cancel = -1;
char socketPath[sizeof(sockaddr_un::sun_path)];
std::thread worker;

// Each accepted connection gets the certificate and may submit exactly one
// MFi challenge. Pin the sender as well as the opener of the connection.
void exchange(int fd, const ucred& peer, const core::mfi::IMfiIdentity& identity) {
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes)) return;
    const auto& cert = identity.certificate();
    if (cert.empty() || cert.size() > kMfiMaxCertificate ||
        send(fd, cert.data(), cert.size(), MSG_NOSIGNAL) != ssize_t(cert.size())) return;

    pollfd ready[] = {{fd, POLLIN, 0}, {cancel, POLLIN, 0}};
    if (poll(ready, 2, 500) != 1 || !(ready[0].revents & POLLIN)) return;
    uint8_t challenge[32];
    iovec io{challenge, sizeof challenge};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(ucred))];
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    if (recvmsg(fd, &msg, MSG_CMSG_CLOEXEC) != sizeof challenge ||
        (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) return;
    auto* c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_CREDENTIALS ||
        c->cmsg_len != CMSG_LEN(sizeof(ucred))) return;
    ucred sender{};
    std::memcpy(&sender, CMSG_DATA(c), sizeof sender);
    if (sender.pid != peer.pid || sender.uid != peer.uid) return;

    bool ok = false;
    auto signature = identity.signDigest(challenge, sizeof challenge, &ok);
    if (ok && signature.size() == 64)
        send(fd, signature.data(), signature.size(), MSG_NOSIGNAL);
}

// Serialize access on a dedicated thread. Slow hardware never blocks control
// heartbeats, and cancellation interrupts both the accept and request waits.
void serve(const core::mfi::IMfiIdentity* identity) {
    pollfd ready[] = {{listener, POLLIN, 0}, {cancel, POLLIN, 0}};
    for (;;) {
        int n = poll(ready, 2, -1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || ready[1].revents || !(ready[0].revents & POLLIN)) return;
        ucred peer{};
        int fd = rootd_control_receiver_accept(listener, &peer);
        if (fd < 0) {
            if (errno == EACCES || errno == EAGAIN || errno == EINTR || errno == ECONNABORTED)
                continue;
            return;
        }
        try {
            exchange(fd, peer, *identity);
        } catch (...) {
            // Close without a response. Never report the challenge or identity.
        }
        close(fd);
    }
}
} // namespace

bool startMfiChannel(gid_t group, const core::mfi::IMfiIdentity& identity, const char* path) {
    if (listener >= 0 || identity.certificate().empty() ||
        identity.certificate().size() > kMfiMaxCertificate) return false;
    listener = rootd_control_info_listen(path, group);
    if (listener < 0) return false;
    std::strcpy(socketPath, path); // length checked before bind
    cancel = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (cancel >= 0) {
        try {
            worker = std::thread(serve, &identity);
            return true;
        } catch (...) {}
    }
    stopMfiChannel();
    return false;
}

void stopMfiChannel() {
    if (listener < 0) return;
    if (worker.joinable()) {
        while (eventfd_write(cancel, 1) < 0 && errno == EINTR) {}
        worker.join();
    }
    if (cancel >= 0) close(cancel);
    close(listener);
    unlink(socketPath);
    listener = cancel = -1;
}
} // namespace allplay
