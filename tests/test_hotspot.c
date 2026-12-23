// Private snapshots only. No network interfaces or system services required.
#define _GNU_SOURCE
#include "adapter_address.h"
#include "hotspot.h"
#include "radio_snapshot.h"

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char path[] = "hotspot";
static const char bluetooth[] = "adapter";
static const char address[] = "02:11:22:33:44:55";
static const Hotspot first = {"ap7", "172.20.5.254", 23, 3};
static const Hotspot second = {"ap1234567890123", "192.168.123.254", 30, 9};

static void check_networks(void) {
    char cidr[19];
    assert(hotspot_network(&first, cidr) && !strcmp(cidr, "172.20.4.0/23"));
    assert(hotspot_contains(&first, "172.20.4.1"));
    assert(hotspot_contains(&first, "172.20.4.255"));
    assert(hotspot_contains(&first, "172.20.5.0"));
    const char *bad_peers[] = {
        "172.20.4.0", "172.20.5.255", "172.20.5.254", "172.20.3.254", "172.20.6.1",
        "172.20.4.1:80", "172.20.4.256", "::1", "", NULL
    };
    for (size_t i = 0; i < sizeof bad_peers / sizeof *bad_peers; ++i)
        assert(!hotspot_contains(&first, bad_peers[i]));
    assert(hotspot_network(&second, cidr) && !strcmp(cidr, "192.168.123.252/30"));
    assert(hotspot_contains(&second, "192.168.123.253"));
    assert(!hotspot_contains(&second, "192.168.123.252"));
    assert(!hotspot_contains(&second, "192.168.123.251"));

    Hotspot changed = first;
    changed.index++;
    assert(!hotspot_equal(&first, &changed));
    changed = first;
    changed.prefix = 24;
    assert(!hotspot_equal(&first, &changed) && !hotspot_contains(&changed, "172.20.4.1"));
    changed = first;
    strcpy(changed.ifname, "wlan-2.1");
    assert(hotspot_valid(&changed) && !hotspot_equal(&first, &changed));
    changed = first;
    strcpy(changed.ip, "172.20.5.253");
    assert(!hotspot_equal(&first, &changed));

    const Hotspot invalid[] = {
        {"ap7", "10.0.0.1", 24, 0}, {"ap7", "10.0.0.1", 24, UINT_MAX},
        {"lo", "10.0.0.1", 24, 1}, {"-ap", "10.0.0.1", 24, 1},
        {"a/b", "10.0.0.1", 24, 1}, {"a b", "10.0.0.1", 24, 1},
        {"ap12345678901234", "10.0.0.1", 24, 1}, // No terminating NUL.
        {"ap7", "10.0.0.1", 0, 1}, {"ap7", "10.0.0.1", 31, 1},
        {"ap7", "10.0.0.1", 32, 1}, {"ap7", "10.0.0.0", 24, 1},
        {"ap7", "10.0.0.255", 24, 1}, {"ap7", "127.0.0.1", 8, 1},
        {"ap7", "169.254.1.2", 16, 1}, {"ap7", "224.1.0.1", 24, 1},
    };
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        assert(!hotspot_valid(&invalid[i]));
        assert(!hotspot_network(&invalid[i], cidr));
        assert(!hotspot_contains(&invalid[i], "10.0.0.2"));
    }
}

static void check_snapshot(const Hotspot *expected) {
    Hotspot actual = first;
    if (expected) {
        assert(hotspot_read(path, &actual) && hotspot_equal(&actual, expected));
    } else {
        assert(!hotspot_read(path, &actual) && hotspot_equal(&actual, &(Hotspot){0}));
    }
}

static void check_lifecycle(void) {
    gid_t group = getegid();
    check_snapshot(NULL);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(hotspot_publish(path, &first, group) ? 0 : 1);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!access(path, F_OK));
    check_snapshot(NULL); // The writer exited without withdrawing the file.

    assert(allplay_publish_address(bluetooth, address, group));
    assert(hotspot_publish(path, &first, group));
    check_snapshot(&first);
    char mac[18];
    assert(allplay_read_address(bluetooth, mac) && !strcmp(mac, address));
    struct stat before, after;
    assert(!stat(path, &before) && before.st_uid == geteuid() && before.st_gid == group);
    assert((before.st_mode & 07777) == 0640);
    assert(hotspot_publish(path, &first, group));
    assert(!stat(path, &after) && before.st_ino == after.st_ino);

    // An already open reader must see the entire old record after replacement.
    int old = open(path, O_RDONLY);
    assert(old >= 0 && hotspot_publish(path, &second, group));
    assert(!stat(path, &after) && before.st_ino != after.st_ino);
    check_snapshot(&second);
    const char original[] = "v1 3 ap7 172.20.5.254 23\n";
    char line[64];
    assert(read(old, line, sizeof line) == (ssize_t)sizeof original - 1);
    assert(!memcmp(line, original, sizeof original - 1) && !close(old));
    assert(allplay_read_address(bluetooth, mac) && !strcmp(mac, address));
    assert(allplay_publish_address(bluetooth, NULL, group));
    check_snapshot(&second);

    // A failed rename must release the previous writer's lock.
    assert(!mkdir("directory", 0700));
    assert(!hotspot_publish("directory", &first, group));
    assert(!rmdir("directory"));
    check_snapshot(NULL);
    assert(hotspot_publish(path, &first, group));
    assert(!hotspot_publish(path, &(Hotspot){0}, group));
    assert(access(path, F_OK) != 0);
    check_snapshot(NULL);
    assert(hotspot_publish(path, &second, group));
    assert(hotspot_publish(path, NULL, group));
    assert(access(path, F_OK) != 0 && hotspot_publish(path, NULL, group));
    check_snapshot(NULL);
}

static void check_files(void) {
    gid_t group = getegid();
    assert(hotspot_publish(path, &first, group));
    char line[64];
    assert(!radio_read(path, line, sizeof line, geteuid() ? 0 : 1));
    assert(!radio_read(path, line, 8, geteuid()));
    Hotspot out;
    assert(!symlink(path, "link") && !hotspot_read("link", &out) && !unlink("link"));
    assert(!link(path, "alias"));
    check_snapshot(NULL);
    assert(!unlink("alias"));
    assert(!chmod(path, 0660));
    check_snapshot(NULL);
    assert(hotspot_publish(path, &first, group));
    check_snapshot(&first);
    assert(hotspot_publish(path, NULL, group));

    // Keep the lock valid so malformed contents alone cause rejection.
    int held = -1;
    const char *bad_lines[] = {
        "v2 3 ap7 172.20.5.254 23\n", "v1 03 ap7 172.20.5.254 23\n",
        "v1 2147483648 ap7 172.20.5.254 23\n", "v1 3 ap7 172.20.5.254 23",
        "v1 3 ap7 172.20.5.254 23 extra\n", "v1 3 ap7 172.20.5.254 23\n\n",
        "v1 3 ap7 172.20.5.254 32\n", "v1 3 ap7 172.20.5.255 23\n",
        "v1 3 ap7 172.20.5.254\n", "v1 3 ap7 invalid 23\n",
    };
    for (size_t i = 0; i < sizeof bad_lines / sizeof *bad_lines; ++i) {
        assert(radio_publish(&held, path, bad_lines[i], strlen(bad_lines[i]), group));
        check_snapshot(NULL);
    }
    const char embedded[] = "v1 3 ap7 172.20.5.254 23\0junk\n";
    assert(radio_publish(&held, path, embedded, sizeof embedded - 1, group));
    check_snapshot(NULL);
    assert(radio_publish(&held, path, NULL, 0, group));
}

int main(void) {
    char dir[] = "/tmp/allplay-hotspot-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    umask(0077);
    check_networks();
    check_lifecycle();
    check_files();
    assert(!chdir("/") && !rmdir(dir));
    return 0;
}
