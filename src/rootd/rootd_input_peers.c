// Publish only verified D-Bus endpoint PIDs to the volatile app directory.
// Rootd does not connect to the user bus or handle keys or location data.
#define _GNU_SOURCE
#include "rootd_input_peers.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#define REGISTRY "inputs.peers"
#define STAGING ".inputs.peers.tmp"

static int directory = -1;
enum state { INITIAL, WAITING, BAD_DIR, BAD_ID, BAD_WRITE, READY };
static enum state previous;
static pid_t published_qtcar, published_rx;
static long long next_warning[READY];

// Diagnostic only. A label may be unavailable on a system without AppArmor.
// Never request a policy change or log the full security context.
static const char *apparmor_mode(pid_t pid) {
    char path[96], label[256] = {0};
    snprintf(path, sizeof path, "/proc/%ld/attr/apparmor/current", (long)pid);
    FILE *stream = fopen(path, "re");
    if (!stream) {
        snprintf(path, sizeof path, "/proc/%ld/attr/current", (long)pid);
        stream = fopen(path, "re");
    }
    if (!stream) return "unavailable";
    size_t count = fread(label, 1, sizeof label - 1, stream);
    fclose(stream);
    if (!count) return "unavailable";
    if (strstr(label, "(enforce)")) return "enforce";
    if (strstr(label, "(complain)")) return "complain";
    if (!strncmp(label, "unconfined", 10)) return "unconfined";
    return "other";
}

static long long monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void report(enum state state, int error, pid_t qtcar, pid_t rx, long long now) {
    if (state == previous && (state != READY ||
            (qtcar == published_qtcar && rx == published_rx))) return;
    previous = state;
    if (state == READY) {
        published_qtcar = qtcar;
        published_rx = rx;
        fprintf(stderr, "allplay-rootd: input peers registered QtCar=%ld receiver=%ld "
                "AppArmor=%s transport=session-bus\n",
                (long)qtcar, (long)rx, apparmor_mode(qtcar));
    } else if (state == WAITING) {
        fprintf(stderr, "allplay-rootd: input peers waiting for QtCar and receiver\n");
    } else if (now >= next_warning[state] || now < 0) {
        next_warning[state] = now + 30000;
        const char *reason = state == BAD_DIR ? "untrusted or missing runtime directory" :
                             state == BAD_ID ? "process identity mismatch" : "registry update failed";
        fprintf(stderr, "allplay-rootd: input peers unavailable (%s): %s\n",
                reason, strerror(error));
    }
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

// Keep the opened directory for cleanup. Reject a symlink in any component,
// including a parent of the application directory. Never create directories.
static int open_directory(const char *path, struct stat *st) {
    if (!path || path[0] != '/') { errno = EINVAL; return -1; }
    char *copy = strdup(path);
    if (!copy) return -1;
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    char *save = NULL, *part = strtok_r(copy, "/", &save);
    if (!part && fd >= 0) { close(fd); fd = -1; errno = EINVAL; }
    while (fd >= 0 && part) {
        if (!strcmp(part, ".") || !strcmp(part, "..")) {
            close(fd);
            fd = -1;
            errno = EINVAL;
            break;
        }
        int next = openat(fd, part, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = errno;
        close(fd);
        fd = next;
        if (next < 0) { errno = error; break; }
        part = strtok_r(NULL, "/", &save);
    }
    free(copy);
    if (fd < 0) return -1;
#ifdef ALLPLAY_PEERS_TEST
    uid_t owner = getuid();
#else
    uid_t owner = 0;
    struct statfs fs;
    if (fstatfs(fd, &fs) || fs.f_type != TMPFS_MAGIC) {
        close(fd);
        errno = EPERM;
        return -1;
    }
#endif
    if (fstat(fd, st) || st->st_uid != owner || geteuid() != owner ||
            (st->st_mode & (S_IWGRP | S_IWOTH))) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

// Resolve both attributes through one proc directory, so PID reuse cannot
// splice the effective UID of one process onto the executable of another.
static bool matches(pid_t pid, uid_t user, const char *exe) {
    struct stat program, actual;
    if (!exe || exe[0] != '/' || stat(exe, &program) || !S_ISREG(program.st_mode))
        return false;
    char proc[64];
    snprintf(proc, sizeof proc, "/proc/%ld", (long)pid);
    int fd = open(proc, O_DIRECTORY | O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = false;
    int status = openat(fd, "status", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (status >= 0) {
        FILE *file = fdopen(status, "r");
        if (file) {
            char line[256];
            unsigned int effective;
            while (fgets(line, sizeof line, file)) {
                if (sscanf(line, "Uid: %*u %u", &effective) != 1) continue;
                ok = effective == user && !fstatat(fd, "exe", &actual, 0) &&
                     same_file(&actual, &program);
                break;
            }
            fclose(file);
        } else close(status);
    }
    close(fd);
    return ok;
}

static int remove_file(const char *name) {
    if (!unlinkat(directory, name, 0) || errno == ENOENT) return 0;
    return errno;
}

static void drop_directory(void) {
    if (directory < 0) return;
    int error = remove_file(REGISTRY);
    if (error) report(BAD_WRITE, error, 0, 0, monotonic_ms());
    close(directory);
    directory = -1;
}

static int publish(pid_t qtcar, pid_t rx, long long now) {
    char record[96];
    int n = snprintf(record, sizeof record, "v1 %ld %ld %lld\n", (long)qtcar, (long)rx, now);
    if (n < 0 || (size_t)n >= sizeof record) return EOVERFLOW;
    int error = remove_file(STAGING); // stale after a previous writer exited
    if (error) return error;
    int fd = openat(directory, STAGING,
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    ssize_t written;
    do written = write(fd, record, n); while (written < 0 && errno == EINTR);
    if (written != n) error = written < 0 ? errno : EIO;
    if (!error && fchmod(fd, 0644)) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error && renameat(directory, STAGING, directory, REGISTRY)) error = errno;
    if (error) remove_file(STAGING);
    return error;
}

bool rootd_input_peers_update(const char *dir, const char *qtcar_exe,
                              const char *receiver_exe, uid_t user,
                              pid_t qtcar, pid_t rx) {
    long long now = monotonic_ms();
    struct stat old, current;
    int fd = open_directory(dir, &current);
    if (fd < 0) {
        int error = errno;
        drop_directory();
        report(BAD_DIR, error, 0, 0, now);
        return false;
    }
    if (directory >= 0 && !fstat(directory, &old) && same_file(&old, &current)) {
        close(fd);
    } else {
        drop_directory();
        directory = fd;
    }
    enum state state = WAITING;
    int error = 0;
    if (qtcar > 0 && rx > 0) {
        bool valid = user != (uid_t)-1;
#ifndef ALLPLAY_PEERS_TEST
        valid = valid && user != 0 && qtcar != rx;
#endif
        if (!valid || !matches(qtcar, user, qtcar_exe) || !matches(rx, user, receiver_exe)) {
            state = BAD_ID;
            error = EACCES;
        } else {
            error = now < 0 ? EIO : publish(qtcar, rx, now);
            state = error ? BAD_WRITE : READY;
        }
    }
    if (state != READY) {
        int cleanup = remove_file(REGISTRY);
        if (cleanup) { state = BAD_WRITE; error = cleanup; }
    }
    report(state, error, qtcar, rx, now);
    return state == READY;
}

void rootd_input_peers_close(void) {
    drop_directory();
    previous = INITIAL;
    memset(next_warning, 0, sizeof next_warning);
}
