#pragma once

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace allplay {
// Rootd needs the AirPlay session state even when the viewer is restarted.
// Use unconnected datagrams so replacing rootd's socket needs no handshake.
class ReceiverStatus {
    using Clock = std::chrono::steady_clock;
    sockaddr_un destination{};
    int fd = -1;
    std::string_view previous;
    Clock::time_point next{};
    Clock::time_point nextInputs{};
    bool inputReady = false;

    void send(std::string_view message) {
        if (!destination.sun_path[0]) return;
        if (fd < 0) fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) return;
        // A full or absent daemon must never stall the video pump. The next
        // heartbeat publishes the current state again, without stale events.
        ::sendto(fd, message.data(), message.size(), MSG_DONTWAIT | MSG_NOSIGNAL,
                 reinterpret_cast<const sockaddr *>(&destination), sizeof destination);
    }

public:
    ReceiverStatus() {
        const char *path = std::getenv("ALLPLAY_ROOTD_SOCK");
        if (!path || !*path) path = "/run/allplay-rootd.sock";
        destination.sun_family = AF_UNIX;
        if (std::strlen(path) < sizeof destination.sun_path)
            std::strcpy(destination.sun_path, path);
    }
    ReceiverStatus(const ReceiverStatus &) = delete;
    ReceiverStatus &operator=(const ReceiverStatus &) = delete;
    ~ReceiverStatus() {
        if (fd >= 0) {
            send("rx stopped");
            ::close(fd);
        }
    }

    void update(bool active, bool connecting, Clock::time_point now = Clock::now()) {
        const std::string_view message = active ? "rx active" : connecting ? "rx connecting" : "rx idle";
        if (message == previous && now < next) return;
        previous = message;
        next = now + std::chrono::seconds(2);
        send(message);
    }
    void inputs(bool ready, Clock::time_point now = Clock::now()) {
        if (ready == inputReady && now < nextInputs) return;
        nextInputs = now + std::chrono::seconds(2);
        inputReady = ready;
        send(ready ? "rx inputs ready" : "rx inputs waiting");
    }
};
} // namespace allplay
