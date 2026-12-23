// Private Linux datagrams and inert receiver callbacks only.
#define _GNU_SOURCE
#include "rootd_control.h"
#include "rootd_iap2.h"
#include "rootd_reconnect.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "control test failure at line %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)
#define SELF "/proc/self/exe"
#define PHONE "02_00_00_00_00_AA"
#define OTHER "02_00_00_00_00_BB"
#define ADAPTER "02:00:00:AB:CD:01"
#define CONNECT "connect " ADAPTER " "
#define FORGET "forget " ADAPTER " "
#define DISCOVER "discover " ADAPTER
#define PAIR "pair " ADAPTER " "
#define CANCEL "cancel " ADAPTER

static atomic_int state = RX_STOPPED, beats, pauses;
static atomic_int live_pid, confirmations;

static void record_inputs(const char *path, uid_t user, pid_t live, bool confirmed) {
    CHECK(!strcmp(path, SELF) && user == getuid());
    CHECK(!live || live == getpid());
    if (confirmed) {
        CHECK(live);
        atomic_fetch_add(&confirmations, 1);
    }
    atomic_store(&live_pid, live);
}

void rootd_iap2_receiver(int value) {
    atomic_store(&state, value);
    atomic_fetch_add(&beats, 1);
}

void rootd_reconnect_ready(bool ready) {
    CHECK(!ready);
    atomic_fetch_add(&pauses, 1);
}

static void submit(int fd, const char *line) {
    CHECK(send(fd, line, strlen(line), MSG_NOSIGNAL) == (ssize_t)strlen(line));
}

static eventfd_t take_wake(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    eventfd_t value;
    CHECK(poll(&p, 1, 1000) == 1 && eventfd_read(fd, &value) == 0);
    return value;
}

static void wait_beats(int total, int expected) {
    for (int i = 0; i < 1000 && atomic_load(&beats) < total; ++i) usleep(1000);
    CHECK(atomic_load(&beats) == total && atomic_load(&state) == expected);
}

// A second sender shares the UID, executable and socket but not the receiver PID.
static void send_ready_from_other_pid(int sender) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        const char ready[] = "rx inputs ready";
        if (send(sender, ready, sizeof ready - 1, MSG_NOSIGNAL) != sizeof ready - 1)
            _exit(1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void) {
    alarm(15);
    int pair[2], yes = 1;
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair) == 0);
    int fd = pair[0], sender = pair[1];
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes));
    DeviceCommand command;
    PairCommand pairing;
    CHECK(rootd_control_start(fd, getuid(), "relative", SELF, NULL) == -1);
    CHECK(rootd_control_start(fd, getuid(), SELF, "relative", NULL) == -1);
    int wake = rootd_control_start(fd, getuid(), SELF, SELF, record_inputs);
    CHECK(wake >= 0 && rootd_control_pending() == 0);
    CHECK(rootd_control_start(fd, getuid(), SELF, SELF, NULL) == -1);
    submit(sender, "rx stopped"); // no active sender yet
    submit(sender, "rx inputs ready");
    submit(sender, "rx nonsense");
    submit(sender, "bluetooth true");
    submit(sender, "va-block");
    submit(sender, "va-block true");
    submit(sender, "va-block 1");
    submit(sender, "va-block on example.com");
    submit(sender, "va-block off\nva-block on");
    const char bad_block[] = "va-block on\0extra";
    CHECK(send(sender, bad_block, sizeof bad_block, 0) == sizeof bad_block);
    const char embedded[] = "bluetooth on\0extra";
    CHECK(send(sender, embedded, sizeof embedded, 0) == sizeof embedded);
    char large[256];
    memset(large, ' ', sizeof large);
    memcpy(large, "hotspot on", 10);
    CHECK(send(sender, large, sizeof large, 0) == sizeof large);
    submit(sender, "forget " PHONE);
    submit(sender, "connect " PHONE);
    submit(sender, "forget " PHONE " " OTHER);
    submit(sender, "forget 00:00:00:00:00:00 " PHONE);
    submit(sender, "connect FF:FF:FF:FF:FF:FF " PHONE);
    submit(sender, FORGET "/org/bluez/hci1/dev_" PHONE);
    submit(sender, FORGET "02_00_00_00_00_aa");
    submit(sender, FORGET PHONE " extra");
    submit(sender, CONNECT "02:00:00:00:00:AA");
    submit(sender, CONNECT PHONE "\n" FORGET OTHER);
    submit(sender, "discover");
    submit(sender, "discover 00:00:00:00:00:00");
    submit(sender, DISCOVER " " PHONE);
    submit(sender, "cancel FF:FF:FF:FF:FF:FF");
    submit(sender, CANCEL " extra");
    submit(sender, "pair " ADAPTER);
    submit(sender, "pair " PHONE " " OTHER);
    submit(sender, PAIR "02:00:00:00:00:AA");
    submit(sender, PAIR "02_00_00_00_00_aa");
    submit(sender, PAIR PHONE "\n" CANCEL);
    submit(sender, PAIR PHONE " extra");
    submit(sender, "rx idle");
    wait_beats(1, RX_IDLE);
    submit(sender, "rx inputs waiting");
    send_ready_from_other_pid(sender);
    // The next heartbeat is a FIFO barrier for all earlier reports.
    submit(sender, "rx idle");
    wait_beats(2, RX_IDLE);
    CHECK(atomic_load(&live_pid) == getpid() && !atomic_load(&confirmations));
    submit(sender, "rx inputs ready");
    submit(sender, "rx inputs waiting");
    CHECK(!rootd_control_device(&command) && !rootd_control_pending() && !atomic_load(&pauses));
    CHECK(!rootd_control_pair(&pairing) && pairing.action == PAIR_NONE);
    CHECK(rootd_control_take_va_block() == -1);

    // This switch is independent of Bluetooth and hotspot readiness.
    submit(sender, "va-block on\n");
    CHECK(take_wake(wake) == 1 && !rootd_control_pending() && !atomic_load(&pauses));
    CHECK(rootd_control_take_va_block() == 1 && rootd_control_take_va_block() == -1);

    // Simulate the main thread waiting on ConnMan. All heartbeats still
    // arrive and a burst of requests leaves only the last of each switch.
    submit(sender, "bluetooth on\n");
    submit(sender, "hotspot off");
    submit(sender, "va-block on");
    for (int i = 0; i < 128; ++i) submit(sender, "rx connecting");
    submit(sender, " \tbluetooth off\r\n");
    submit(sender, "hotspot on");
    submit(sender, "va-block off");
    submit(sender, "rx active");
    wait_beats(131, RX_ACTIVE);
    CHECK(atomic_load(&confirmations) == 1);
    CHECK(take_wake(wake) == 6 && atomic_load(&pauses) == 4);
    CHECK(rootd_control_pending() == 3 && rootd_control_take(true) == 0);
    CHECK(rootd_control_pending() == 2 && rootd_control_take(false) == 1);
    CHECK(!rootd_control_pending() && rootd_control_take(false) == -1);
    CHECK(rootd_control_take_va_block() == 0 && rootd_control_take_va_block() == -1);
    submit(sender, "rx stopped");
    submit(sender, "rx inputs ready");
    submit(sender, "rx idle");
    submit(sender, "rx inputs waiting");
    submit(sender, PAIR PHONE);
    submit(sender, "va-block on");
    submit(sender, "rx active");
    wait_beats(134, RX_ACTIVE);
    CHECK(atomic_load(&live_pid) == getpid());
    CHECK(atomic_load(&confirmations) == 1);
    CHECK(take_wake(wake) == 2);

    // Both commands precede the last heartbeat and must expire by the
    // time the reader stops reporting a live PID.
    for (int i = 0; i < 400 && atomic_load(&live_pid); ++i) usleep(20000);
    CHECK(!atomic_load(&live_pid));
    CHECK(rootd_control_take_va_block() == -1);
    CHECK(!rootd_control_pair(&pairing) && pairing.action == PAIR_NONE);
    submit(sender, "rx inputs ready");
    submit(sender, "rx stopped");
    wait_beats(135, RX_STOPPED);
    CHECK(!atomic_load(&live_pid) && atomic_load(&confirmations) == 1);

    // Until the first action is consumed, a repeated tap or a different
    // operation must not queue or silently change the target.
    submit(sender, CONNECT PHONE "\n");
    submit(sender, CONNECT PHONE "\n");
    submit(sender, FORGET OTHER);
    submit(sender, PAIR OTHER "\n");
    submit(sender, PAIR OTHER);
    submit(sender, PAIR PHONE);
    submit(sender, DISCOVER);
    submit(sender, "cancel 02:00:00:AB:CD:02");
    submit(sender, "rx idle");
    wait_beats(136, RX_IDLE);
    CHECK(take_wake(wake) == 2 && rootd_control_device(&command));
    CHECK(!command.forget && !strcmp(command.adapter, ADAPTER) &&
          !strcmp(command.id, PHONE) && !rootd_control_device(&command));
    CHECK(rootd_control_pair(&pairing) && pairing.action == PAIR_SELECT &&
          !strcmp(pairing.adapter, ADAPTER) && !strcmp(pairing.id, OTHER));
    CHECK(!rootd_control_pair(&pairing) && pairing.action == PAIR_NONE);

    submit(sender, DISCOVER "\n");
    CHECK(take_wake(wake) == 1 && rootd_control_pair(&pairing));
    CHECK(pairing.action == PAIR_DISCOVER && !strcmp(pairing.adapter, ADAPTER) && !pairing.id[0]);
    // Cancel wins over a queued scan or selection, including a late second
    // tap on another phone. Each accepted change wakes the consumer once.
    const char *actions[] = {DISCOVER, PAIR PHONE};
    for (int i = 0; i < 2; ++i) {
        submit(sender, actions[i]);
        submit(sender, CANCEL);
        submit(sender, CANCEL);
        submit(sender, PAIR OTHER);
        submit(sender, "rx idle");
        wait_beats(137 + i, RX_IDLE);
        CHECK(take_wake(wake) == 2 && rootd_control_pair(&pairing));
        CHECK(pairing.action == PAIR_CANCEL && !strcmp(pairing.adapter, ADAPTER) && !pairing.id[0]);
        CHECK(!rootd_control_pair(&pairing) && !rootd_control_device(&command));
    }
    submit(sender, FORGET OTHER "\n");
    CHECK(take_wake(wake) == 1 && rootd_control_device(&command));
    CHECK(command.forget && !strcmp(command.adapter, ADAPTER) &&
          !strcmp(command.id, OTHER) && !rootd_control_device(&command));
    CHECK(!rootd_control_pending() && atomic_load(&pauses) == 4);
    submit(sender, FORGET PHONE);
    CHECK(take_wake(wake) == 1);
    submit(sender, PAIR PHONE);
    CHECK(take_wake(wake) == 1);
    submit(sender, "bluetooth on");
    CHECK(take_wake(wake) == 1 && rootd_control_pending() == 1);
    submit(sender, "va-block on");
    CHECK(take_wake(wake) == 1 && rootd_control_pending() == 1);
    rootd_control_stop();
    rootd_control_stop();
    CHECK(fcntl(wake, F_GETFD) == -1 && errno == EBADF);
    CHECK(fcntl(fd, F_GETFD) >= 0 && !rootd_control_pending() && !rootd_control_device(&command));
    CHECK(rootd_control_take_va_block() == -1);
    CHECK(!rootd_control_pair(&pairing));

    // UID alone cannot authenticate either the viewer or the receiver.
    wake = rootd_control_start(fd, getuid(), "/proc/self/status", "/proc/self/status", NULL);
    CHECK(wake >= 0);
    int previous = atomic_load(&beats);
    submit(sender, "rx active");
    submit(sender, CONNECT PHONE);
    submit(sender, FORGET OTHER);
    submit(sender, DISCOVER);
    submit(sender, PAIR PHONE);
    submit(sender, CANCEL);
    submit(sender, "hotspot on");
    CHECK(take_wake(wake) == 1 && atomic_load(&beats) == previous);
    CHECK(rootd_control_take(false) == 1 && !rootd_control_device(&command));
    CHECK(!rootd_control_pair(&pairing));
    rootd_control_stop();
    // A matching UID with a different executable cannot change the VA block.
    // Root is allowed even when it isn't the viewer.
    wake = rootd_control_start(fd, getuid(), SELF, "/proc/self/status", NULL);
    CHECK(wake >= 0);
    previous = atomic_load(&beats);
    submit(sender, "va-block on");
    submit(sender, "rx idle");
    wait_beats(previous + 1, RX_IDLE);
    CHECK(rootd_control_take_va_block() == (getuid() == 0 ? 1 : -1));
    if (getuid() == 0) CHECK(take_wake(wake) == 1);
    else {
        struct pollfd p = {wake, POLLIN, 0};
        CHECK(poll(&p, 1, 0) == 0);
    }
    rootd_control_stop();
    if (getuid() != 0) {
        // The sender is neither the approved UID nor root.
        wake = rootd_control_start(fd, (uid_t)-1, SELF, SELF, NULL);
        CHECK(wake >= 0);
        previous = atomic_load(&beats);
        submit(sender, FORGET OTHER);
        submit(sender, CONNECT PHONE);
        submit(sender, DISCOVER);
        submit(sender, PAIR PHONE);
        submit(sender, CANCEL);
        submit(sender, "va-block on");
        for (int i = 0; i < 128; ++i) {
            submit(sender, "rx idle");
            submit(sender, "bluetooth on");
        }
        struct pollfd p = {wake, POLLIN, 0};
        CHECK(poll(&p, 1, 25) == 0 && !rootd_control_device(&command) && !rootd_control_pair(&pairing));
        CHECK(rootd_control_take_va_block() == -1);
        rootd_control_stop();
        CHECK(atomic_load(&beats) == previous + 1 && atomic_load(&pauses) == 6);
    }
    close(sender);
    close(fd);
    puts("PASS control credentials, input reports, receiver leases, viewer actions, coalescing and shutdown");
}
