// Private BlueZ service -> production dispatcher -> real WirelessTrigger.
// No external radio, root privileges, or operational identity needed.
#include "rootd_bluetooth.h"
#include "test_rootd_bluez.h"
#include "test_rootd_fixture.h"
#include <cerrno>
#include <sys/wait.h>

namespace {
void start(Bluez &b, Fixture &fixture) {
    b.threaded = true;
    b.owner.clear();
    b.attempts = 0;
    fixture.configure();
    b.serve([] {
        CHECK(rootd_bluetooth_start(&testAdapter));
        CHECK(rootd_bluetooth_start(&testAdapter));
        auto replaced = testAdapter;
        replaced.address[16] = '2';
        CHECK(!rootd_bluetooth_start(&replaced));
        CHECK(!rootd_bluetooth_start(nullptr));
    });
    CHECK(b.attempts == 3 && b.registered && b.isDefault && rootd_bluetooth_running());
}

int connectPhone(Bluez &b, const char *path) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    b.call(b.bus, path, "NewConnection", true, pair[0]);
    pollfd p{pair[1], POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 1);
    unsigned char marker[6];
    CHECK(recv(pair[1], marker, sizeof marker, MSG_DONTWAIT) == 6);
    CHECK(!std::memcmp(marker, "\xff\x55\x02\x00\xee\x10", sizeof marker));
    CHECK(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);
    return pair[1];
}

void closed(int fd) {
    pollfd p{fd, POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 1);
    char c;
    CHECK(recv(fd, &c, 1, MSG_DONTWAIT) == 0);
    close(fd);
}

void stop(Bluez &b) {
    b.serve([] {
        rootd_bluetooth_stop();
        rootd_bluetooth_stop();
    });
    CHECK(!rootd_bluetooth_running() && !b.registered && b.profiles.empty());
}
} // namespace

int main(int argc, char **argv) {
    if (!usePrivateBus(argc, argv)) return 2;
    Fixture fixture;
    int lost;
    {
        Bluez b;
        // Bluetooth can be enabled before hotspot settings are available.
        b.threaded = true;
        b.serve([] { CHECK(rootd_bluetooth_start(&testAdapter)); });
        CHECK(b.isDefault && b.profiles.size() == 3);
        auto reject = [&] {
            int pair[2];
            CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
            b.call(b.bus, wireless, "NewConnection", false, pair[0]);
            closed(pair[1]);
        };
        reject();
        fixture.configure();
        int ready = connectPhone(b, wireless);
        rootd_iap2_clear_config();
        reject();
        fixture.configure("restored");
        int restored = connectPhone(b, carplay);
        stop(b);
        closed(ready);
        closed(restored);

        for (int i = 0; i < 3; ++i) {
            start(b, fixture);
            int first = connectPhone(b, wireless);
            fixture.configure("refreshed");
            int second = connectPhone(b, carplay);
            b.call(b.bus, wireless, "RequestDisconnection", true);
            closed(first);
            stop(b);
            closed(second);
        }
        start(b, fixture);
        lost = connectPhone(b, wireless);
    }
    closed(lost); // BlueZ owner disappeared without sending a disconnect
    CHECK(!rootd_bluetooth_running());
    {
        Bluez b;
        start(b, fixture);
        int next = connectPhone(b, wireless);
        stop(b);
        closed(next);
    }
    std::puts("PASS in-process BlueZ to iAP2, late hotspot config, no helper children, stop, service loss and restart");
}
