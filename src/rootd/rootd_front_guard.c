#define _GNU_SOURCE
#include "rootd_front_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool line_is(const char *path, const char *value) {
    char buf[64];
    FILE *f = fopen(path, "re");
    if (!f) return false;
    bool ok = fgets(buf, sizeof buf, f) && !ferror(f);
    fclose(f);
    if (!ok) return false;
    buf[strcspn(buf, "\r\n")] = 0;
    return !strcmp(buf, value);
}

bool rootd_front_target(void) {
    return line_is("/etc/customer-version", "2026.26.200.11") &&
           line_is("/sys/class/dmi/id/product_name", "Poppyseed") &&
           !access("/sys/bus/platform/devices/TCU0001:00", F_OK);
}

// A temporarily absent tunnel must defer the handover on this firmware,
// never send it through the unguarded path for older controllers.
bool rootd_front_tcu_ready(void) {
    struct stat st;
    return !lstat("/dev/ttyBtTcu", &st) && S_ISLNK(st.st_mode) &&
           !stat("/dev/ttyBtTcu", &st) && S_ISCHR(st.st_mode) &&
           !access("/lib/firmware/gnbtfw20.tlv", R_OK) &&
           !access("/lib/firmware/gnnv20_tcu.bin", R_OK);
}

// Accept only a complete quoted zero from lv. Do not coerce missing,
// truncated or non-numeric vehicle data into a safe-to-restart state.
bool rootd_front_stationary(const char *gear, const char *speed) {
    if (!gear || !speed || strcmp(gear, "\"P\"") || strncmp(speed, "\"0", 2)) return false;
    const char *p = speed + 2;
    if (*p == '.') {
        if (*++p != '0') return false;
        while (*p == '0') ++p;
    }
    return !strcmp(p, "\"");
}

static bool vehicle_value(const char *name, char out[32]) {
    int fd[2];
    if (pipe2(fd, O_CLOEXEC)) return false;
    pid_t pid = fork();
    if (pid == 0) {
        if (dup2(fd[1], STDOUT_FILENO) < 0) _exit(126);
        execl("/usr/bin/timeout", "timeout", "2", "/usr/local/bin/lv", name, "1", (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    size_t n = 0;
    while (pid > 0 && n < 32) {
        ssize_t r = read(fd[0], out + n, 32 - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) n = 32;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd[0]);
    int status;
    if (pid < 0) return false;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return false;
    if (!WIFEXITED(status) || WEXITSTATUS(status) || n == 32 || memchr(out, 0, n)) return false;
    if (n && out[n-1] == '\n') --n;
    out[n] = 0;
    return n != 0;
}

bool rootd_front_parked(void) {
    char gear[32], speed[32];
    return vehicle_value("VAPI_vehicleSpeed", speed) && vehicle_value("VAPI_shiftState", gear) &&
           rootd_front_stationary(gear, speed);
}

void rootd_front_forget(FrontGuard *g) {
    *g = (FrontGuard){.attempts = g->attempts, .retry_after = g->retry_after};
}

bool rootd_front_probe_due(const FrontGuard *g, const AllplayAdapter *a, long long now) {
    return a->role == ADAPTER_FRONT &&
           (now >= g->next_probe || !allplay_same_adapter(a, &g->observed));
}

bool rootd_front_sample(FrontGuard *g, const AllplayAdapter *a, long long now, FrontFirmware fw) {
    if (!rootd_front_probe_due(g, a, now)) return false;
    if (!allplay_same_adapter(a, &g->observed)) {
        rootd_front_forget(g);
        g->observed = *a;
    }
    const bool consecutive = g->last == fw && now - g->last_sample <= 20000;
    g->last = fw;
    g->last_sample = now;
    g->next_probe = now + (fw == FRONT_FW_WARM ? 10000 : 5000);
    if (fw == FRONT_FW_UNKNOWN) return false;
    g->cold = fw == FRONT_FW_COLD;
    if (!g->cold) {
        if (!consecutive) g->warm_since = now;
        if (now - g->warm_since >= 60000) {
            g->attempts = 0;
            g->retry_after = 0;
        }
        return false;
    }
    return consecutive && g->attempts < 2 && now >= g->retry_after;
}

void rootd_front_attempt(FrontGuard *g, long long now) {
    ++g->attempts;
    g->retry_after = now + 120000;
    g->last = FRONT_FW_UNKNOWN;
}
