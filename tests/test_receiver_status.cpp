#include "receiver_status.h"
#include <cerrno>
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "receiver status test failure on line %d: %s\n", __LINE__, #expr); \
    std::abort(); \
} } while (false)

int main() {
    using namespace std::chrono_literals;
    ::alarm(5);
    char dir[] = "/tmp/allplay-status-XXXXXX";
    CHECK(::mkdtemp(dir));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof address.sun_path, "%s/rootd.sock", dir);
    CHECK(!::setenv("ALLPLAY_ROOTD_SOCK", address.sun_path, 1));
    auto start = [&] {
        int s = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        CHECK(s >= 0 && !::bind(s, reinterpret_cast<sockaddr *>(&address), sizeof address));
        return s;
    };
    int server = start();
    auto expect = [&](std::string_view message) {
        char buf[64];
        const auto count = ::recv(server, buf, sizeof buf, MSG_DONTWAIT);
        if (message.empty()) CHECK(count == -1 && errno == EAGAIN);
        else CHECK(count == ssize_t(message.size()) && !std::memcmp(buf, message.data(), message.size()));
    };
    const auto t = std::chrono::steady_clock::now();
    {
        allplay::ReceiverStatus status;
        status.update(false, false, t);
        expect("rx idle");
        status.inputs(false,t);
        expect("rx inputs waiting");
        status.inputs(true,t+10ms);
        expect("rx inputs ready");
        status.inputs(true,t+300ms);
        expect("");
        status.inputs(true,t+2010ms);
        expect("rx inputs ready");
        status.update(false, false, t + 1999ms);
        expect("");
        status.update(false, false, t + 2s);
        expect("rx idle");
        status.update(false, true, t + 2001ms);
        expect("rx connecting");
        status.update(true, false, t + 2002ms);
        expect("rx active");
        CHECK(!::close(server) && !::unlink(address.sun_path));
        status.update(true, false, t + 5s);
        server = start();
        status.update(true, false, t + 7s);
        expect("rx active");
        status.update(false, false, t + 7001ms);
        expect("rx idle");
    }
    expect("rx stopped");
    {
        // Leave the receiving queue full. A blocking send would trip the alarm.
        allplay::ReceiverStatus status;
        for (int i = 0; i < 1000; ++i) status.update(i % 2, false, t);
    }
    CHECK(!::close(server) && !::unlink(address.sun_path) && !::rmdir(dir));
    std::puts("PASS receiver state transitions, heartbeat, rootd restart and full queue");
}
