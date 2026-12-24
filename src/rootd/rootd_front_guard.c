#define _GNU_SOURCE
#include "rootd_front_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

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
    *g = (FrontGuard){.attempts = g->attempts, .retry_after = g->retry_after,
                      .fallback = g->fallback};
}

AdapterRole rootd_front_target(const FrontGuard *g, AdapterRole requested) {
    // During OEM initialization the front HCI disappears. Selecting the
    // rear then would skip the post-handover check of the front controller.
    if (g->fallback) return ADAPTER_REAR;
    return g->attempts ? ADAPTER_FRONT : requested;
}

bool rootd_front_probe_due(const FrontGuard *g, const AllplayAdapter *a, long long now) {
    return !g->fallback && a->role == ADAPTER_FRONT && !a->native_bcm &&
           (now >= g->next_probe || !allplay_same_adapter(a, &g->observed));
}

bool rootd_front_same_patch(const FrontPatch *a, const FrontPatch *b) {
    return a->expected.product == b->expected.product && a->expected.rom == b->expected.rom &&
           a->expected.patch == b->expected.patch && a->product == b->product &&
           a->soc == b->soc && a->rom == b->rom && a->patch == b->patch && a->lmp == b->lmp;
}

FrontAction rootd_front_sample(FrontGuard *g, const AllplayAdapter *a, long long now,
                               FrontFirmware fw, const FrontPatch *patch) {
    if (!rootd_front_probe_due(g, a, now)) return FRONT_WAIT;
    if (!allplay_same_adapter(a, &g->observed)) {
        rootd_front_forget(g);
        g->observed = *a;
    }
    const bool consecutive = g->last == fw && now - g->last_sample <= 20000 &&
                             rootd_front_same_patch(&g->patch, patch);
    g->patch = *patch;
    g->last = fw;
    g->last_sample = now;
    g->next_probe = now + (fw == FRONT_FW_WARM ? 10000 : 5000);
    // Only the TCU handover owns the sleep/wake sequence and its retry budget.
    if (a->direct_qca || fw == FRONT_FW_UNKNOWN) return FRONT_WAIT;
    if (fw == FRONT_FW_WARM) {
        if (!consecutive) g->warm_since = now;
        if (now - g->warm_since >= 60000) {
            g->attempts = 0;
            g->retry_after = 0;
        }
        return FRONT_WAIT;
    }
    // Require fresh evidence after the second attempt too. Neither a
    // missing controller nor the passage of time proves that it failed.
    if (!consecutive) return FRONT_WAIT;
    if (g->attempts >= 2) return FRONT_FALLBACK;
    return now >= g->retry_after ? FRONT_REPAIR : FRONT_WAIT;
}

bool rootd_front_begin(FrontGuard *g, FrontAction action, long long now) {
    if (g->fallback || allplay_native_pairing(&g->observed)) return false;
    if (action == FRONT_REPAIR && g->attempts < 2 && now >= g->retry_after) {
        ++g->attempts;
        g->retry_after = now + 120000;
    } else if (action == FRONT_FALLBACK && g->attempts >= 2) {
        g->fallback = true;
    } else {
        return false;
    }
    rootd_front_forget(g);
    return true;
}
