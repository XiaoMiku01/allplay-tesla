// Private temporary directories only. No D-Bus or root privileges required.
#define _GNU_SOURCE
#include "rootd_input_peers.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "input peer test failed at %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)
#define RECORD "app/inputs.peers"
#define STAGING "app/.inputs.peers.tmp"

// Rosetta translates absolute /proc/self/exe to the guest executable. The
// kernel's proc directory instead identifies the translator, which may be
// outside the container. Hold the fixture executable open for the inode test.
static char fixture_exe[64];

static int identify_fixture(void) {
    int proc = open("/proc/self", O_DIRECTORY | O_PATH | O_CLOEXEC);
    CHECK(proc >= 0);
    int fd = openat(proc, "exe", O_PATH | O_CLOEXEC);
    CHECK(fd >= 0 && !close(proc));
    snprintf(fixture_exe, sizeof fixture_exe, "/proc/self/fd/%d", fd);
    return fd;
}

static long long now_ms(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void absent(const char *path) {
    struct stat st;
    CHECK(lstat(path, &st) < 0 && errno == ENOENT);
}

static bool update(const char *dir) {
    return rootd_input_peers_update(dir, fixture_exe, fixture_exe, getuid(), getpid(), getpid());
}

static long long verify(int fd, long long earliest) {
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode));
    CHECK((st.st_mode & 07777) == 0644 && st.st_uid == getuid());
    char line[128] = {0}, expected[128];
    ssize_t n = pread(fd, line, sizeof line - 1, 0);
    CHECK(n > 0 && n == st.st_size);
    long long stamp;
    CHECK(sscanf(line, "v1 %*d %*d %lld", &stamp) == 1);
    CHECK(stamp >= earliest && stamp <= now_ms());
    CHECK(snprintf(expected, sizeof expected, "v1 %ld %ld %lld\n",
                   (long)getpid(), (long)getpid(), stamp) == n);
    CHECK(!memcmp(line, expected, (size_t)n));
    return stamp;
}

int main(void) {
    int fixture = identify_fixture();
    char parent[] = "/tmp/allplay-peers.XXXXXX";
    CHECK(mkdtemp(parent) && !chdir(parent));
    char app[128], alias[128], other[128];
    snprintf(app, sizeof app, "%s/app", parent);
    snprintf(alias, sizeof alias, "%s/alias/app", parent);
    snprintf(other, sizeof other, "%s/other", parent);
    umask(0077);
    CHECK(!update(app)); // absent app directories must remain absent
    absent("app");
    CHECK(!mkdir("app", 0700) && !mkdir("other", 0700));
    CHECK(!symlink(".", "alias"));
    CHECK(!update(alias));
    absent(RECORD);
    CHECK(!update("app"));
    absent(RECORD);
    CHECK(!chmod("app", 0770));
    CHECK(!update(app));
    absent(RECORD);
    CHECK(!chmod("app", 0707));
    CHECK(!update(app));
    absent(RECORD);
    CHECK(!chmod("app", 0700));

    // A stale link in either slot must never cause a write through the link.
    int guard = open("guard", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(guard >= 0 && write(guard, "guard", 5) == 5);
    CHECK(!symlink("../guard", STAGING) && !symlink("../guard", RECORD));
    long long before = now_ms();
    CHECK(update(app));
    absent(STAGING);
    char bytes[8];
    CHECK(pread(guard, bytes, sizeof bytes, 0) == 5 && !memcmp(bytes, "guard", 5));
    CHECK(!close(guard) && !unlink("guard"));
    int first = open(RECORD, O_RDONLY | O_NOFOLLOW);
    long long stamp = verify(first, before);
    usleep(5000);
    CHECK(update(app));
    int second = open(RECORD, O_RDONLY | O_NOFOLLOW);
    CHECK(verify(second, before) > stamp);
    CHECK(verify(first, before) == stamp); // old readers see an immutable record
    CHECK(!close(first) && !close(second));

    CHECK(!rootd_input_peers_update(app, fixture_exe, fixture_exe, getuid(), 0, getpid()));
    absent(RECORD);
    CHECK(update(app));
    CHECK(!rootd_input_peers_update(app, fixture_exe, fixture_exe, getuid(), getpid(), 0));
    absent(RECORD);
    CHECK(update(app));
    CHECK(!rootd_input_peers_update(app, fixture_exe, fixture_exe, getuid() + 1, getpid(), getpid()));
    absent(RECORD);
    CHECK(update(app));
    CHECK(!rootd_input_peers_update(app, "/bin/sh", fixture_exe, getuid(), getpid(), getpid()));
    absent(RECORD);
    CHECK(update(app));
    CHECK(!rootd_input_peers_update(app, fixture_exe, "/bin/sh", getuid(), getpid(), getpid()));
    absent(RECORD);
    CHECK(update(app));
    CHECK(!rootd_input_peers_update(app, fixture_exe, fixture_exe, getuid(), getpid(), 2147483647));
    absent(RECORD);

    // A failed refresh must withdraw the previous lease immediately.
    CHECK(update(app));
    CHECK(!mkdir(STAGING, 0700));
    CHECK(!update(app));
    absent(RECORD);
    CHECK(!rmdir(STAGING));
    CHECK(update(app));
    CHECK(!rename("app", "old") && !mkdir("app", 0700));
    CHECK(update(app));
    absent("old/inputs.peers");
    CHECK(!rmdir("old") && !access(RECORD, F_OK));
    CHECK(update(other));
    absent(RECORD);
    CHECK(!access("other/inputs.peers", F_OK));
    rootd_input_peers_close();
    rootd_input_peers_close();
    absent("other/inputs.peers");
    CHECK(update(app));
    CHECK(!access(RECORD, F_OK) && !chmod("app", 0777));
    CHECK(!update(app));
    absent(RECORD);
    rootd_input_peers_close();
    CHECK(!unlink("alias") && !rmdir("app") && !rmdir("other"));
    CHECK(!chdir("/") && !rmdir(parent) && !close(fixture));
    puts("PASS input peer identity, directory trust, atomic refresh and withdrawal");
    return 0;
}
