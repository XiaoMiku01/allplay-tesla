#define _GNU_SOURCE
#include "rootd_state.h"

#ifndef ROOTD_STATE_TEST
#error This test must use the relative test state path
#endif

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PATH "allplay-rootd.state"
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "switch state test failed at line %d: %s\n", __LINE__, #expr); \
    exit(1); } } while (0)

static void check_contents(int fd, const char *expected) {
    char data[64];
    CHECK(fd >= 0);
    CHECK(read(fd, data, sizeof data) == (ssize_t)strlen(expected));
    CHECK(!memcmp(data, expected, strlen(expected)));
    CHECK(close(fd) == 0);
}

static void fixture(const char *path, const char *data, mode_t mode) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, data, strlen(data)) == (ssize_t)strlen(data));
    CHECK(fchmod(fd, mode) == 0 && close(fd) == 0);
}

static void check_state(int bt, int hotspot, unsigned pending, RootdRadios radios, int va_block,
                        SimShareState sim_share) {
    RootdState s;
    CHECK(rootd_state_read(NULL, &s));
    CHECK(s.bluetooth == bt && s.hotspot == hotspot && s.pending == pending);
    CHECK(s.va_block == va_block && s.sim_share == sim_share);
    CHECK(!s.mfi_missing);
    CHECK(s.radios.hci == radios.hci && s.radios.role == radios.role && s.radios.wifi == radios.wifi);
}

int main(void) {
    char dir[] = "/tmp/allplay-state-test-XXXXXX";
    CHECK(mkdtemp(dir) && chdir(dir) == 0);
    umask(0077);
    int bt, hotspot;
    const RootdRadios unknown = {HCI_UNKNOWN, ADAPTER_UNKNOWN, WIFI_UNKNOWN};
    const RootdRadios missing = {HCI_MISSING, ADAPTER_UNKNOWN, WIFI_MISSING};
    RootdRadios detected = {12, ADAPTER_REAR, WIFI_STANDBY};
    rootd_state_open();
    CHECK(!rootd_state_previous(&bt, &hotspot) && bt == -1 && hotspot == -1);
    rootd_state_publish(0, -1, 0, unknown, -1, SIM_SHARE_OFF, false);
    struct stat first, second;
    CHECK(lstat(PATH, &first) == 0 && S_ISREG(first.st_mode));
    CHECK((first.st_mode & 0777) == 0444 && first.st_uid == geteuid());
    int reader = open(PATH, O_RDONLY);
    rootd_state_publish(0, -1, 0, unknown, -1, SIM_SHARE_OFF, false);
    rootd_state_publish(2, 0, 0, unknown, -1, SIM_SHARE_OFF, false);
    rootd_state_publish(1, 1, 4, unknown, -1, SIM_SHARE_OFF, false);
    rootd_state_publish(1, 1, 0, (RootdRadios){HCI_MISSING, ADAPTER_FRONT, WIFI_READY}, -1, SIM_SHARE_OFF, false);
    rootd_state_publish(1, 1, 0, (RootdRadios){65535, ADAPTER_REAR, WIFI_READY}, -1, SIM_SHARE_OFF, false);
    rootd_state_publish(0, -1, 0, unknown, -2, SIM_SHARE_OFF, false);
    rootd_state_publish(0, -1, 0, unknown, 2, SIM_SHARE_OFF, false);
    rootd_state_publish(0, -1, 0, unknown, -1, (SimShareState)-2, false);
    rootd_state_publish(0, -1, 0, unknown, -1, (SimShareState)5, false);
    CHECK(lstat(PATH, &second) == 0 && first.st_ino == second.st_ino);

    // Discovery can change independently of both switches and the pending mask.
    rootd_state_publish(0, -1, 0, missing, -1, SIM_SHARE_OFF, false);
    check_contents(reader, "v5 0 -1 0 -1 0 0 -1 0 0\n");
    check_contents(open(PATH, O_RDONLY), "v5 0 -1 0 -2 0 1 -1 0 0\n");
    check_state(0, -1, 0, missing, -1, SIM_SHARE_OFF);
    rootd_state_publish(0, -1, 0, detected, -1, SIM_SHARE_OFF, false);
    check_state(0, -1, 0, detected, -1, SIM_SHARE_OFF);
    detected.hci = 65534;
    rootd_state_publish(0, -1, 0, detected, -1, SIM_SHARE_OFF, false);
    check_state(0, -1, 0, detected, -1, SIM_SHARE_OFF);
    detected.role = ADAPTER_FRONT;
    rootd_state_publish(0, -1, 0, detected, -1, SIM_SHARE_OFF, false);
    check_state(0, -1, 0, detected, -1, SIM_SHARE_OFF);
    for (WifiDevice wifi = WIFI_READY; wifi <= WIFI_STARTING; ++wifi) {
        detected.wifi = wifi;
        rootd_state_publish(0, -1, 0, detected, -1, SIM_SHARE_OFF, false);
        check_state(0, -1, 0, detected, -1, SIM_SHARE_OFF);
    }
    rootd_state_publish(1, 0, 3, detected, 1, SIM_SHARE_OFF, false);
    check_contents(open(PATH, O_RDONLY), "v5 1 0 3 65534 1 5 1 0 0\n");
    // A VA-only change must trigger a replacement even while radios are busy.
    rootd_state_publish(1, 0, 3, detected, 0, SIM_SHARE_OFF, false);
    check_state(1, 0, 3, detected, 0, SIM_SHARE_OFF);
    rootd_state_publish(1, 0, 3, detected, 1, SIM_SHARE_OFF, false);
    check_state(1, 0, 3, detected, 1, SIM_SHARE_OFF);
    rootd_state_publish(1, 0, 3, detected, 1, SIM_SHARE_WAIT_AP, false);
    check_state(1, 0, 3, detected, 1, SIM_SHARE_WAIT_AP);

    // Only the MFi result changes. Restart must discard this result until reprobed.
    rootd_state_publish(1, 0, 3, detected, 1, SIM_SHARE_WAIT_AP, true);
    check_contents(open(PATH, O_RDONLY), "v5 1 0 3 65534 1 5 1 1 1\n");
    RootdState state;
    CHECK(rootd_state_read(NULL, &state) && state.mfi_missing);
    rootd_state_open(); // restart after interruption during a request
    CHECK(rootd_state_previous(&bt, &hotspot) && bt == 1 && hotspot == 0);
    check_state(1, 0, 0, unknown, -1, SIM_SHARE_OFF);
    const RootdRadios unclassified = {0, ADAPTER_UNKNOWN, WIFI_READY};
    // Replacing a live sharing state alone must be visible to the settings page.
    SimShareState states[] = {SIM_SHARE_OFF, SIM_SHARE_WAIT_CELL, SIM_SHARE_ERROR, SIM_SHARE_ACTIVE};
    for (size_t i = 0; i < sizeof states / sizeof states[0]; ++i) {
        rootd_state_publish(1, 1, 0, unclassified, -1, states[i], false);
        check_state(1, 1, 0, unclassified, -1, states[i]);
    }
    check_contents(open(PATH, O_RDONLY), "v5 1 1 0 0 0 3 -1 3 0\n");
    rootd_state_open(); // Even a settled radio can be renumbered during a restart.
    check_state(1, 1, 0, unknown, -1, SIM_SHARE_OFF);
    rootd_state_publish(-1, 1, 2, detected, 1, SIM_SHARE_WAIT_AP, true);
    rootd_state_close();
    check_state(-1, 1, 0, unknown, -1, SIM_SHARE_UNAVAILABLE);
    rootd_state_open();
    CHECK(rootd_state_previous(&bt, &hotspot) && bt == -1 && hotspot == 1);
    check_state(-1, 1, 0, unknown, -1, SIM_SHARE_OFF);
    rootd_state_close();
    CHECK(unlink(PATH) == 0);

    fixture(PATH, "v1 1 1 2\n", 0444);
    check_state(1, 1, 2, unknown, -1, SIM_SHARE_UNAVAILABLE);
    rootd_state_open();
    CHECK(rootd_state_previous(&bt, &hotspot) && bt == 1 && hotspot == 1);
    check_contents(open(PATH, O_RDONLY), "v5 1 1 0 -1 0 0 -1 0 0\n");
    rootd_state_close();
    CHECK(unlink(PATH) == 0);

    fixture(PATH, "v2 0 1 1 65534 1 5\n", 0444);
    check_state(0, 1, 1, detected, -1, SIM_SHARE_UNAVAILABLE);
    rootd_state_open();
    CHECK(rootd_state_previous(&bt, &hotspot) && bt == 0 && hotspot == 1);
    check_contents(open(PATH, O_RDONLY), "v5 0 1 0 -1 0 0 -1 0 0\n");
    rootd_state_close();
    CHECK(unlink(PATH) == 0);

    fixture(PATH, "v3 0 1 0 65534 1 5 1\n", 0444);
    check_state(0, 1, 0, detected, 1, SIM_SHARE_UNAVAILABLE);
    rootd_state_open();
    check_state(0, 1, 0, unknown, -1, SIM_SHARE_OFF);
    rootd_state_close();
    CHECK(unlink(PATH) == 0);

    fixture(PATH, "v4 0 1 0 65534 1 5 1 3\n", 0444);
    check_state(0, 1, 0, detected, 1, SIM_SHARE_ACTIVE);
    CHECK(unlink(PATH) == 0);

    const char *invalid[] = {
        "v1 1 2 0\n", "v1 1 0 8\n", "v1 1 0 0", "v1 1 0 0\nextra",
        "v2 1 0 0\n", "v2 1 0 0 -3 0 0\n", "v2 1 0 0 65535 0 0\n",
        "v2 1 0 0 -1 1 0\n", "v2 1 0 0 -2 2 0\n", "v2 1 0 0 12 3 0\n",
        "v2 1 0 0 12 1 6\n", "v2 1 0 0 012 1 0\n", "v2 1 0 0 +1 1 0\n",
        "v2 1  0 0 12 1 0\n", "v2 1 0 0 12 1 0", "v2 1 0 0 12 1 0\nextra",
        "v2 1 0 0 12 1 0 1\n", "v3 1 0 0 12 1 0\n", "v3 1 0 0 12 1 0 2\n",
        "v3 1 0 0 12 1 0 -2\n", "v3 1 0 0 12 1 0 +1\n", "v3 1 0 0 12 1 0 01\n",
        "v3 1 0 0 12 1 0 1\nextra", "v3 1 0 0 12 1 0 1", "v3 1 0 0 12 1 0 1 0\n",
        "v4 1 0 0 12 1 0 1\n", "v4 1 0 0 12 1 0 1 -2\n", "v4 1 0 0 12 1 0 1 5\n",
        "v4 1 0 0 12 1 0 1 01\n", "v4 1 0 0 12 1 0 1 3\nextra", "v5 1 0 0 12 1 0 1 3\n",
        "v5 1 0 0 12 1 0 1 3 -1\n", "v5 1 0 0 12 1 0 1 3 2\n", "v5 1 0 0 12 1 0 1 3 01\n",
        "v5 1 0 0 12 1 0 1 3 1 0\n", "v6 1 0 0 12 1 0 1 3 1\n"
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        fixture(PATH, invalid[i], 0444);
        RootdState s;
        CHECK(!rootd_state_read(PATH, &s));
        rootd_state_open();
        CHECK(!rootd_state_previous(&bt, &hotspot) && bt == -1 && hotspot == -1);
        rootd_state_close();
        CHECK(unlink(PATH) == 0);
    }
    fixture(PATH, "v1 1 1 0\n", 0666);
    rootd_state_open();
    CHECK(!rootd_state_previous(&bt, &hotspot));
    CHECK(unlink(PATH) == 0);
    fixture("sentinel", "v1 1 1 0\n", 0444);
    CHECK(symlink("sentinel", PATH) == 0);
    rootd_state_open();
    CHECK(!rootd_state_previous(&bt, &hotspot));
    rootd_state_publish(0, 1, 0, detected, -1, SIM_SHARE_OFF, false);
    rootd_state_close();
    check_contents(open(PATH, O_RDONLY), "v5 0 1 0 -1 0 0 -1 -1 0\n");
    check_contents(open("sentinel", O_RDONLY), "v1 1 1 0\n");
    CHECK(unlink(PATH) == 0 && unlink("sentinel") == 0);
    CHECK(chdir("/") == 0 && rmdir(dir) == 0);
    puts("PASS v1-v5 snapshots, radio probes, MFi, SIM sharing, atomic updates, restart and invalid records");
}
