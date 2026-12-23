// Lab supervisor. Run as tesla with stdout pointing to the worker status file.
// The offscreen X window has its own lifetime, independent of QtCar's UI.
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "carplay_controls.h"
#include "carplay_log.h"

static volatile sig_atomic_t stopping;
static void request_stop(int sig) { (void)sig; stopping = 1; }

static int shutdown_requested(void) {
    // Rollback can unlink the status file while chpst is still starting us.
    struct stat st;
    if (!stopping && !fstat(STDOUT_FILENO, &st) &&
        S_ISREG(st.st_mode) && st.st_nlink == 0) stopping = 1;
    return stopping;
}

static long long millis(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void report(pid_t source, pid_t view, unsigned generation) {
    // Publish the entire fixed-width line at once, without growing the file.
    char line[80];
    int n = snprintf(line, sizeof line, "%10ld %10ld %10u\n",
                     (long)source, (long)view, generation);
    if (pwrite(STDOUT_FILENO, line, n, 0) != n) perror("write worker status");
}

static pid_t spawn(char *const argv[], int input, int output, int heartbeat) {
    const pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) perror("fork");
    if (pid != 0) return pid;
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
        perror("PR_SET_PDEATHSIG");
        _exit(126);
    }
#endif
    if (getppid() != parent) _exit(126);
    if (dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0) {
        perror("dup2");
        _exit(126);
    }
    if (heartbeat >= 0 && fcntl(heartbeat, F_SETFD, 0) < 0) {
        perror("heartbeat fd");
        _exit(126);
    }
    execv(argv[0], argv);
    perror(argv[0]);
    _exit(127);
}

static int channel(int fd[2]) {
    // Only the stdio duplicates and the viewer's heartbeat survive exec.
    if (pipe(fd) < 0) return -1;
    return fcntl(fd[0], F_SETFD, FD_CLOEXEC) || fcntl(fd[1], F_SETFD, FD_CLOEXEC);
}

static void release(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

typedef struct {
    pid_t pid;
    int video, events;
    bool loopback;
    enum { QEMU_VIEW, PREVIEW, HIDDEN_PREVIEW, QTCAR_NATIVE } mode;
    // The demo goes directly to the viewer. For AllPlay keep a complete
    // frame boundary so a replacement viewer never starts mid-pixel.
    unsigned char *frame;
    size_t used, size, sent;
} Source;

static int start_source(Source *s) {
    int video[2] = {-1, -1}, events[2] = {-1, -1};
    char *demo[] = {"./carplay-demo", "--input", "--layout", NULL};
    // Only native QtCar speaks the receiver's 1920x1080 frame protocol.
    // QEMU, previews and the isolated QtCar test use the lab receiver.
    bool native = s->mode == QTCAR_NATIVE && !s->loopback;
    char *allplay[] = {native ? "./carplay-allplay" : "./allplay-loopback", NULL};
    if (channel(video) || channel(events) ||
        (s->frame && fcntl(video[0], F_SETFL, O_NONBLOCK))) {
        perror("source pipes");
    } else {
        s->pid = spawn(s->frame ? allplay : demo, events[0], video[1], -1);
    }
    release(&video[1]);
    release(&events[0]);
    s->video = video[0];
    s->events = events[1];
    s->used = s->sent = 0;
    s->size = 4;
    return s->pid > 0;
}

static pid_t start_view(Source *s, int *output, int *heartbeat) {
    int pulse[2] = {-1, -1}, video[2] = {-1, -1};
    pid_t pid = 0;
    if (channel(pulse) || fcntl(pulse[0], F_SETFL, O_NONBLOCK) ||
        fcntl(pulse[1], F_SETFL, O_NONBLOCK) ||
        (s->frame && (channel(video) || fcntl(video[1], F_SETFL, O_NONBLOCK)))) {
        perror("viewer pipes");
    } else {
        char number[16];
        snprintf(number, sizeof number, "%d", pulse[1]);
        bool preview = s->mode == PREVIEW || s->mode == HIDDEN_PREVIEW;
        bool native = s->mode == QTCAR_NATIVE;
        char *viewer[] = {"./carplay-view", "--layout", "--raw", "1180x1020",
                          "--size", "1180x1020", "--host-rect",
                          s->mode == PREVIEW ? "1180x1020+740+80" : "1180x1020+0+0",
                          "--heartbeat-fd", number, preview ? "--standalone" : "--offscreen",
                          s->mode == HIDDEN_PREVIEW ? "--offscreen" :
                          native ? "--qtcar-native" :
                          s->frame && !preview ? "--allplay" : NULL, NULL};
        pid = spawn(viewer, s->frame ? video[0] : s->video, s->events, pulse[1]);
    }
    release(&pulse[1]);
    release(&video[0]);
    if (!s->frame) {
        release(&s->video);
        release(&s->events);
    }
    *heartbeat = pulse[0];
    *output = video[1];
    return pid;
}

enum { HEALTHY, SOURCE_LOST, VIEW_LOST };

// Nonblocking in both directions. A slow or stopped viewer must not prevent
// the supervisor from checking the heartbeat or responding to shutdown.
static int relay(Source *s, int output) {
    const long long deadline = millis() + 100;
    while (!stopping && millis() < deadline) {
        bool sending = s->used == s->size;
        ssize_t n = sending ? write(output, s->frame + s->sent, s->size - s->sent)
                            : read(s->video, s->frame + s->used, s->size - s->used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            struct pollfd fd = {sending ? output : s->video, sending ? POLLOUT : POLLIN, 0};
            if (poll(&fd, 1, 100) <= 0) break;
            continue;
        }
        if (n <= 0) return sending ? VIEW_LOST : SOURCE_LOST;
        if (sending) {
            s->sent += (size_t)n;
            if (s->sent == s->size) {
                s->used = s->sent = 0;
                s->size = 4;
            }
        } else {
            s->used += (size_t)n;
            if (s->size == 4 && s->used == 4) {
                unsigned width = s->frame[0] | (s->frame[1] << 8);
                const unsigned flags = s->frame[2] | ((unsigned)s->frame[3] << 8);
                if (s->mode == QTCAR_NATIVE && !s->loopback)
                    width &= ~(carplay_raw_decoder(width) | carplay_frame_codec(width));
                const bool native = s->mode == QTCAR_NATIVE && width == CARPLAY_WIDE;
                const bool timed = native && !s->loopback &&
                                   (flags & (CARPLAY_TIMED_FRAME >> 16));
                if ((flags && !timed && !(native && flags == (CARPLAY_SPLIT_FRAME >> 16))) ||
                    (width != CARPLAY_NARROW && width != CARPLAY_WIDE)) {
                    fputs("Invalid AllPlay frame header\n", stderr);
                    return SOURCE_LOST;
                }
                s->size += width * carplay_frame_height(width, s->mode == QTCAR_NATIVE) * 4;
            }
        }
    }
    return HEALTHY;
}

static bool reset_view(Source *s) {
    // A killed view may leave a press active. Only change the event pipe
    // flags while it has no other writer. A wedged receiver gets restarted.
    const char cancel[] = "cancel 0 0\n";
    s->sent = 0;
    return !fcntl(s->events, F_SETFL, O_NONBLOCK) &&
           write(s->events, cancel, sizeof cancel - 1) == sizeof cancel - 1 &&
           !fcntl(s->events, F_SETFL, 0);
}

static int alive(pid_t *child) {
    if (*child <= 0) return 0;
    int status;
    pid_t result = waitpid(*child, &status, WNOHANG);
    if (!result || (result < 0 && errno == EINTR)) return 1;
    if (result < 0) perror("waitpid");
    else if (WIFSIGNALED(status))
        fprintf(stderr, "pid %ld signal %d\n", (long)*child, WTERMSIG(status));
    else if (WIFEXITED(status))
        fprintf(stderr, "pid %ld exit %d\n", (long)*child, WEXITSTATUS(status));
    *child = 0;
    return 0;
}

static void stop_pair(pid_t source, pid_t view) {
    if (source > 0) kill(source, SIGTERM);
    if (view > 0) kill(view, SIGTERM);
    const long long deadline = millis() + 1500;
    while (alive(&source) || alive(&view)) {
        if (millis() >= deadline) {
            if (source > 0) kill(source, SIGKILL);
            if (view > 0) kill(view, SIGKILL);
            if (source > 0) while (waitpid(source, NULL, 0) < 0 && errno == EINTR) {}
            if (view > 0) while (waitpid(view, NULL, 0) < 0 && errno == EINTR) {}
            break;
        }
        poll(NULL, 0, 50);
    }
}

int main(int argc, char **argv) {
    Source source = {.video = -1, .events = -1, .mode = QEMU_VIEW};
    bool allplay = false, native = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--allplay")) allplay = true;
        else if (!strcmp(argv[i], "--loopback")) allplay = source.loopback = true;
        else if (!strcmp(argv[i], "--qtcar-native")) native = true;
        else if (!strcmp(argv[i], "--preview") || !strcmp(argv[i], "--preview-offscreen")) {
            allplay = true;
            if (source.mode != HIDDEN_PREVIEW)
                source.mode = !strcmp(argv[i], "--preview") ? PREVIEW : HIDDEN_PREVIEW;
        } else {
            fputs("Usage: carplay-supervisor [--allplay | --loopback] [--preview | --preview-offscreen | --qtcar-native]\n", stderr);
            return 2;
        }
    }
    if (native) {
        if (!allplay || source.mode != QEMU_VIEW) {
            fputs("--qtcar-native requires --allplay and excludes previews\n", stderr);
            return 2;
        }
        source.mode = QTCAR_NATIVE;
    }
    // The receiver uses this flag only to suppress the QEMU layout controls.
    if (source.mode != QEMU_VIEW) {
        if (setenv("CARPLAY_PREVIEW", "1", 1)) { perror("setenv"); return 1; }
    } else unsetenv("CARPLAY_PREVIEW");
    if (native && !source.loopback) {
        if (setenv("ALLPLAY_RAW_TIMING", "1", 1) || setenv("ALLPLAY_RAW_DECODER", "1", 1) ||
            setenv("ALLPLAY_RAW_CODEC", "1", 1)) {
            perror("setenv");
            return 1;
        }
    } else {
        unsetenv("ALLPLAY_RAW_TIMING");
        unsetenv("ALLPLAY_RAW_DECODER");
        unsetenv("ALLPLAY_RAW_CODEC");
    }
    if (geteuid() == 0) {
        fputs("Run the CarPlay supervisor as tesla\n", stderr);
        return 1;
    }
#ifdef __linux__
    // Drop any inherited session descriptors before creating worker pipes.
    DIR *fds = opendir("/proc/self/fd");
    if (!fds) { perror("open fd directory"); return 1; }
    struct dirent *entry;
    while ((entry = readdir(fds))) {
        int fd = atoi(entry->d_name);
        if (fd > STDERR_FILENO && fd != dirfd(fds)) close(fd);
    }
    closedir(fds);
#endif
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    if (setsid() == -1 && getpgrp() != getpid()) { perror("setsid"); return 1; }
    struct sigaction stop = {.sa_handler = request_stop};
    sigemptyset(&stop.sa_mask);
    if (sigaction(SIGTERM, &stop, NULL) || sigaction(SIGINT, &stop, NULL)) {
        perror("sigaction");
        return 1;
    }
    const off_t log_limit = native ? CARPLAY_LOG_LIMIT : CARPLAY_LAB_LOG_LIMIT;
    size_t pixels = CARPLAY_WIDE * carplay_frame_height(CARPLAY_WIDE, native);
    if (allplay && !(source.frame = malloc(4 + pixels * 4))) {
        perror("AllPlay frame");
        return 1;
    }
    unsigned generation = 0;
    int backoff = 1;
    while (!shutdown_requested()) {
        pid_t view = 0;
        int output = -1, heartbeat = -1;
        const long long start = millis();
        carplay_limit_log(log_limit);
        if (source.pid > 0 && !alive(&source.pid)) {
            release(&source.video);
            release(&source.events);
        }
        if ((source.pid > 0 || start_source(&source)) && !stopping)
            view = start_view(&source, &output, &heartbeat);
        long long last_frame = start;
        generation++;
        fprintf(stderr, "generation %u %s=%ld view=%ld\n",
                generation, allplay ? "allplay" : "demo", (long)source.pid, (long)view);
        if (source.pid > 0 && view > 0) report(source.pid, view, generation);
        int status = HEALTHY;
        while (!shutdown_requested() && alive(&source.pid)) {
            if (!alive(&view)) { status = VIEW_LOST; break; }
            char pulses[64];
            ssize_t count = read(heartbeat, pulses, sizeof pulses);
            if (count > 0) last_frame = millis();
            else if (count == 0) { status = VIEW_LOST; break; }
            else if (errno != EAGAIN && errno != EINTR) { perror("frame heartbeat"); break; }
            if (millis() - last_frame >= 20000) {
                fputs("No frame heartbeat for 20s\n", stderr);
                break;
            }
            carplay_limit_log(log_limit);
            if (allplay) {
                status = relay(&source, output);
                if (status != HEALTHY) break;
            } else poll(NULL, 0, 250);
        }
        report(0, 0, generation);
        release(&heartbeat);
        release(&output);
        bool retained = false;
        if (!stopping && allplay && status == VIEW_LOST && alive(&source.pid)) {
            stop_pair(0, view);
            view = 0;
            retained = reset_view(&source);
            if (retained) {
                fprintf(stderr, "retaining AllPlay pid %ld\n", (long)source.pid);
            }
        }
        if (!retained) {
            stop_pair(source.pid, view);
            source.pid = 0;
            release(&source.video);
            release(&source.events);
        }
        if (stopping) break;
        if (millis() - start >= 30000) backoff = 1;
        fprintf(stderr, "restarting %s in %ds\n", source.pid > 0 ? "view" : "both workers", backoff);
        const long long retry = millis() + backoff * 1000;
        while (!shutdown_requested() && millis() < retry) poll(NULL, 0, 100);
        if (backoff < 16) backoff *= 2;
    }
    stop_pair(source.pid, 0);
    release(&source.video);
    release(&source.events);
    free(source.frame);
    return 0;
}
