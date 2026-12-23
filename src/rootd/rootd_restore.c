// Recovery only. Never load anything except the original 200.11 QtCar policy.
// Never take a replacement profile from the application directory.
#define _GNU_SOURCE
#include "rootd_restore.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define QTCAR "/usr/tesla/UI/bin/QtCar"
#ifdef ALLPLAY_RESTORE_TEST
#define PROFILES "profiles"
#define FACTORY "factory"
#define PARSER "./parser"
#else
#define PROFILES "/sys/kernel/security/apparmor/policy/profiles"
#define FACTORY "/etc/apparmor.compiled/usr.tesla.UI.bin.QtCar"
#define PARSER "/sbin/apparmor_parser"
#endif

static struct {
    pid_t qtcar, receiver;
    long long next_check;
    bool retry, linked;
} state;

static bool equals(int dir, const char *file, const char *value) {
    char line[128] = {0};
    int fd = openat(dir, file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n;
    do n = read(fd, line, sizeof line - 1); while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return false;
    line[strcspn(line, "\n")] = 0;
    return !strcmp(line, value);
}

// The numeric suffix is assigned by the kernel and can change on reboot.
static int profile_dir(void) {
    glob_t matches = {0};
    int dir = -1;
    if (!glob(PROFILES "/usr.tesla.UI.bin.QtCar.[0-9]*", 0, NULL, &matches) &&
        matches.gl_pathc == 1) {
        dir = open(matches.gl_pathv[0], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (dir >= 0 && !equals(dir, "name", QTCAR)) {
            close(dir);
            dir = -1;
        }
    }
    globfree(&matches);
    return dir;
}

static int trusted_binary(const char *path) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (st.st_mode & 0022) || st.st_uid != geteuid()) {
        close(fd);
        return -1;
    }
    return fd;
}

enum Policy { UNKNOWN, OTHER, FACTORY_ACTIVE, LEGACY };

static bool same_contents(int a, int b) {
    unsigned char left[8192], right[8192];
    for (;;) {
        ssize_t ln, rn;
        do ln = read(a, left, sizeof left); while (ln < 0 && errno == EINTR);
        do rn = read(b, right, sizeof right); while (rn < 0 && errno == EINTR);
        if (ln < 0 || rn < 0 || ln != rn) return false;
        if (!ln) return true;
        if (memcmp(left, right, (size_t)ln)) return false;
    }
}

static bool factory_matches(int dir) {
    int fd = trusted_binary(FACTORY);
    if (fd < 0) return false;
    int raw = openat(dir, "raw_data", O_RDONLY | O_CLOEXEC);
    bool same = raw >= 0 && same_contents(fd, raw);
    if (raw >= 0) close(raw);
    close(fd);
    return same;
}

static enum Policy active_policy(void) {
    int dir = profile_dir();
    if (dir < 0) return UNKNOWN;
    enum Policy result = OTHER;
    if (equals(dir, "mode", "enforce")) {
        if (factory_matches(dir)) result = FACTORY_ACTIVE;
    } else if (equals(dir, "mode", "complain")) result = LEGACY;
    close(dir);
    return result;
}

// Use only fixed, trusted binaries. Hold the verified file open across exec
// to avoid a pathname substitution between checking and loading the policy.
static bool load_factory(int fd) {
    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (err) return false;
    err = posix_spawn_file_actions_adddup2(&actions, fd, 3);
    char *args[] = {PARSER, "-B", "-r", "/proc/self/fd/3", NULL};
    char *env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL};
    pid_t child;
    if (!err) err = posix_spawn(&child, PARSER, &actions, NULL, args, env);
    posix_spawn_file_actions_destroy(&actions);
    if (err) {
        fprintf(stderr, "allplay-rootd: cannot start QtCar policy loader: %s\n", strerror(err));
        return false;
    }
    int status;
    for (int i = 0; i < 200; ++i) {
        int result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (result < 0 && errno != EINTR) return false;
        usleep(10000);
    }
    fprintf(stderr, "allplay-rootd: QtCar policy loader timed out\n");
    kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return false;
}

static bool restore(void) {
    enum Policy current = active_policy();
    if (current == LEGACY) {
        int fd = trusted_binary(FACTORY);
        if (fd >= 0) {
            if (active_policy() == LEGACY)
                load_factory(fd);
            close(fd);
        }
        // Even a successful loader exit is insufficient. Verify both the
        // kernel bytes and mode. Leave an unrelated replacement untouched.
        current = active_policy();
        if (current != FACTORY_ACTIVE) {
            if (!state.retry) fprintf(stderr, "allplay-rootd: ERROR cannot verify QtCar factory restore\n");
            state.retry = true;
            return false;
        }
        fprintf(stderr, "allplay-rootd: QtCar factory AppArmor restored and verified\n");
    }
    if (current == UNKNOWN) return !state.retry;
    state.retry = false;
    return true;
}

void rootd_restore_start(void) {
    memset(&state, 0, sizeof state);
    restore();
}

void rootd_restore_tick(pid_t qtcar, pid_t receiver, long long now, bool confirmed) {
    bool changed = state.qtcar != qtcar || state.receiver != receiver;
    if (changed) state.linked = false;
    state.qtcar = qtcar;
    state.receiver = receiver;
    bool first_reply = qtcar > 0 && receiver > 0 && confirmed && !state.linked;
    if (first_reply) state.linked = true;
    if (!changed && !first_reply && now < state.next_check) return;
    restore();
    state.next_check = now + (state.retry ? 1000 : 10000);
}

bool rootd_restore_linked(void) {
    return state.linked;
}

bool rootd_restore_close(void) {
    return restore();
}
