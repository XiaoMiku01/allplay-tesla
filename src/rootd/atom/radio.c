#define _GNU_SOURCE
#include "radio.h"
#include "rootd_adapter.h"
#include "rootd_iap2.h"
#include "rootd_wifi.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define POLICY "/etc/kafel/bsa_server.kafel"
#define APPROVED "/run/allplay-atom/active.kafel"

bool atom_cpu(const char *info) {
    if (!info) return false;
    const char *vendor = strstr(info, "vendor_id");
    const char *model = strstr(info, "model name");
    if (!vendor || !model) return false;
    const char *v = strstr(vendor, "GenuineIntel"), *a = strstr(model, "Atom");
    const char *m = strstr(model, "A3950");
    return v && v < vendor + strcspn(vendor, "\n") && a && m && a < m &&
           m < model + strcspn(model, "\n") && strchr(" \t\n", m[5]) != NULL;
}

bool atom_platform(void) {
    char info[4096];
    int fd = open("/proc/cpuinfo", O_RDONLY|O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t len = read(fd, info, sizeof info - 1);
    close(fd);
    if (len <= 0) return false;
    info[len] = 0;
    return atom_cpu(info) && rootd_wifi_tcu() == 0;
}

// Only the explicit, verified complete-package installation creates this
// root-owned hard link, after the new server is running. No policy writes here.
bool atom_transport(void) {
    struct stat installed, approved;
    return !lstat(APPROVED, &approved) && S_ISREG(approved.st_mode) &&
           !approved.st_uid && !(approved.st_mode & 022) &&
           !lstat(POLICY, &installed) && installed.st_dev == approved.st_dev &&
           installed.st_ino == approved.st_ino && atom_bsa_compatible() &&
           rootd_adapter_stack_is("bcm");
}

static AtomStack stack;
static struct stat server;
static struct {
    pid_t pid;
    int fd;
    char id[18];
    long long next, start;
    unsigned failures;
    bool handed, projecting;
} call = {.fd=-1};

static bool same_server(void) {
    struct stat current;
    return !stat(ATOM_BSA_SOCKET, &current) && S_ISSOCK(current.st_mode) &&
           current.st_dev == server.st_dev && current.st_ino == server.st_ino &&
           current.st_ctim.tv_sec == server.st_ctim.tv_sec &&
           current.st_ctim.tv_nsec == server.st_ctim.tv_nsec;
}

bool atom_reap(void) {
    if (!call.pid) return true;
    pid_t r = waitpid(call.pid, NULL, WNOHANG);
    if (r > 0 || (r < 0 && errno == ECHILD)) call.pid = 0;
    return !call.pid;
}

void atom_cancel(void) {
    rootd_iap2_disconnect(NULL, NULL);
    if (call.fd >= 0) close(call.fd);
    call.fd = -1;
    call.handed = call.projecting = false;
    call.id[0] = 0;
    atom_reap();
}

void atom_off(DBusConnection *bus) {
    atom_cancel();
    atom_phones_close(bus, &stack);
    stack = (AtomStack){0};
    call.next = call.failures = 0;
    rootd_iap2_stop();
}

bool atom_online(DBusConnection *bus, gid_t group, char address[18]) {
    AtomStack next;
    if (!atom_stack(bus, &next)) return false;
    if (stack.owner[0] && (!same_server() || strcmp(stack.owner, next.owner) ||
                           strcmp(stack.address, next.address))) return false;
    if (stat(ATOM_BSA_SOCKET, &server) || !S_ISSOCK(server.st_mode) ||
        !allplay_publish_address(ADAPTER_ADDRESS_PATH, next.address, group)) return false;
    stack = next;
    strcpy(address, stack.address);
    return true;
}

// Spawn with an empty environment and a single private data channel. No
// Bluetooth address, Wi-Fi credentials or paired-device records in argv.
static bool launch(const char *id) {
    uint8_t peer[6];
    if (!device_id_valid(id)) return false;
    for (unsigned i=0; i<6; ++i)
        if (sscanf(id + 3*i, "%2hhx", &peer[i]) != 1) return false;
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) return false;
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, ends[1], 3);
        if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, 4);
        char *args[] = {"allplay-rootd", "--atom-link", NULL};
        char *env[] = {"PATH=/bin:/usr/bin:/sbin:/usr/sbin", NULL};
        pid_t child;
        if (!rc) rc = posix_spawn(&child, "/proc/self/exe", &actions, NULL, args, env);
        if (!rc) call.pid = child;
        posix_spawn_file_actions_destroy(&actions);
    }
    close(ends[1]);
    if (rc || send(ends[0], peer, sizeof peer, MSG_NOSIGNAL) != sizeof peer) {
        close(ends[0]);
        return false;
    }
    call.fd = ends[0];
    strcpy(call.id, id);
    return true;
}

static void failed(long long now) {
    atom_cancel();
    static const int delays[] = {5, 15, 30, 60};
    call.next = now + 1000LL * delays[call.failures];
    if (call.failures < 3) ++call.failures;
    fputs("allplay-rootd: BSA link ended before handoff, backing off\n", stderr);
}

void atom_tick(DBusConnection *bus, gid_t group, long long now, bool ready,
               const PairCommand *pair, const DeviceCommand *device) {
    bool done = atom_reap();
    rootd_iap2_reap();
    if (!stack.owner[0] || !bus || !same_server()) {
        atom_cancel();
        return;
    }
    int rx = rootd_iap2_receiver_state();
    bool active = rx >= RX_CONNECTING || (rx == RX_STALE && call.projecting);
    if (active) {
        // WirelessTrigger keeps acknowledging iAP2 heartbeats throughout
        // projection. The dial timeout applies only before the handoff.
        if (call.fd >= 0) atom_cancel();
        if (rx == RX_ACTIVE && call.handed) call.projecting = true;
        call.next = now + 3000;
        call.failures = 0;
    } else if (call.id[0] && (call.projecting || !ready || rx != RX_IDLE ||
               (pair && pair->action == PAIR_DISCOVER && !strcmp(pair->adapter, stack.address)))) {
        atom_cancel();
    }
    const char *target = atom_phones(bus, &stack, group, now, pair, device, ready && rx == RX_IDLE,
                                      call.id[0] ? call.id : NULL, active);
    if (active) return;
    if (call.id[0]) {
        if (!target || strcmp(target, call.id)) { atom_cancel(); return; }
        if (call.handed) {
            if (done || !rootd_iap2_busy() || now - call.start > 85000) failed(now);
            return;
        }
        char event;
        ssize_t n = recv(call.fd, &event, 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR) && !done && now-call.start < 48000) return;
        if (n != 1 || event != 'R' || !same_server() || !atom_phone_bonded(bus, &stack, call.id) ||
            rootd_control_pending() || rootd_iap2_receiver_state() != RX_IDLE) {
            failed(now);
            return;
        }
        int fd = call.fd;
        call.fd = -1;
        call.handed = rootd_iap2_connect("bsa/phone", call.id, fd);
        if (!call.handed) failed(now);
        return;
    }
    if (device && target && !device->forget && !strcmp(device->adapter, stack.address) &&
        !strcmp(device->id, target)) call.next = 0;
    if (!target || !done || now < call.next || rootd_control_pending() ||
        rootd_control_phone_pending() || rootd_iap2_receiver_state() != RX_IDLE) return;
    call.start = now;
    if (!launch(target)) failed(now);
}
