// Independent of D-Bus, QtCar, audio and the receiver's lifetime.
#define _GNU_SOURCE
#include "carplay_log.h"
#include "usb_export.h"
#include "usb_mounts.h"
#include "usb_logs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#ifdef USB_WORKER_TEST
#define RUNTIME "firmware/run/"
#define SYSTEM_ROOT "firmware"
enum { scan_seconds = 1, retry_seconds = 2 };
#else
#define RUNTIME "/run/"
#define SYSTEM_ROOT "/"
enum { scan_seconds = 5, retry_seconds = 60 };
#endif

static atomic_bool stopping;

static void stop(int sig) {
    (void)sig;
    stopping = 1;
}

struct volume {
    unsigned long long id;
    dev_t dev;
    time_t retry;
    bool complete;
    ino_t directory, manifest;
    struct timespec modified, written;
};

struct scan {
    int root;
    time_t now;
    struct volume previous[64], current[64];
    size_t previous_count, count;
};

static bool same_snapshot(int fd, struct volume *v) {
    int dir = openat(fd, "allplay-debug", O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (dir < 0) return false;
    struct stat folder, file;
    bool ok = !fstat(dir, &folder) &&
              !fstatat(dir, "manifest.json", &file, AT_SYMLINK_NOFOLLOW) && S_ISREG(file.st_mode);
    close(dir);
    if (!ok) return false;
    bool same = folder.st_ino == v->directory && file.st_ino == v->manifest &&
                folder.st_mtim.tv_sec == v->modified.tv_sec && folder.st_mtim.tv_nsec == v->modified.tv_nsec &&
                file.st_mtim.tv_sec == v->written.tv_sec && file.st_mtim.tv_nsec == v->written.tv_nsec;
    v->directory = folder.st_ino;
    v->manifest = file.st_ino;
    v->modified = folder.st_mtim;
    v->written = file.st_mtim;
    return same;
}

static void visit(int fd, const char *path, unsigned long long id, void *opaque) {
    (void)path;
    struct scan *s = opaque;
    struct stat st;
    if (stopping || s->count >= sizeof s->current / sizeof *s->current || fstat(fd, &st)) return;
    struct volume *v = &s->current[s->count++];
    *v = (struct volume){.id = id, .dev = st.st_dev};
    for (size_t i = 0; i < s->previous_count; ++i) {
        struct volume *prev = &s->previous[i];
        if (prev->id == id && prev->dev == st.st_dev) {
            *v = *prev;
            if (v->complete ? same_snapshot(fd, v) : s->now < v->retry) return;
            break;
        }
    }
    v->complete = usb_export(s->root, fd);
    if (v->complete) same_snapshot(fd, v);
    v->retry = s->now + retry_seconds;
    carplay_limit_log(CARPLAY_LOG_LIMIT);
    fprintf(stderr, "allplay-usb: mount %llu export %s\n", id,
            v->complete ? "complete" : "incomplete, will retry");
}

static void visit_logs(int fd, const char *path, unsigned long long id, void *opaque) {
    (void)path;
    (void)id;
    if (!stopping) usb_logs(*(int *)opaque, fd);
}

// Keep the five-second log cadence even during the initial large binary copy.
static void *log_loop(void *root) {
    while (!stopping) {
        struct timespec next;
        clock_gettime(CLOCK_MONOTONIC, &next);
        next.tv_sec += scan_seconds;
        usb_mounts(visit_logs, root);
        if (!stopping) clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

int main(int argc, char **argv) {
    bool background = argc == 2 && !strcmp(argv[1], "--background");
    if (argc != 1 && !background) {
        fputs("usage: allplay-usb [--background]\n", stderr);
        return 2;
    }
    int lock = open(RUNTIME "allplay-usb.lock", O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
        if (lock >= 0 && errno == EWOULDBLOCK) return 0;
        perror("allplay-usb: lock");
        return 1;
    }
    struct scan scan = {.root = open(SYSTEM_ROOT, O_RDONLY | O_CLOEXEC | O_DIRECTORY)};
    if (scan.root < 0) { perror("allplay-usb: open system root"); return 1; }
    if (background) {
        if (daemon(1, 0)) { perror("allplay-usb: daemon"); return 1; }
#ifndef USB_WORKER_TEST
        if (chdir("/")) return 1;
#endif
        int log = open(RUNTIME "allplay-usb.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
        if (log >= 0) { dup2(log, STDERR_FILENO); close(log); }
    }
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    if (!ftruncate(lock, 0)) dprintf(lock, "%ld\n", (long)getpid());
    fprintf(stderr, "allplay-usb: waiting for writable USB volumes\n");
    pthread_t logs;
    bool threaded = pthread_create(&logs, NULL, log_loop, &scan.root) == 0;
    while (!stopping) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        scan.now = now.tv_sec;
        scan.count = 0;
        if (!threaded) usb_mounts(visit_logs, &scan.root);
        usb_mounts(visit, &scan);
        // Retain no USB descriptors between scans so the OS can unmount.
        memcpy(scan.previous, scan.current, scan.count * sizeof *scan.current);
        scan.previous_count = scan.count;
        if (!stopping) sleep(scan_seconds);
    }
    if (threaded) pthread_join(logs, NULL);
    close(scan.root);
    close(lock);
    return 0;
}
