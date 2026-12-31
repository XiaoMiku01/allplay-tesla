#define _GNU_SOURCE
#include "rootd_state.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ROOTD_STATE_TEST
#define STATE_PATH "allplay-rootd.state"  // test changes into its own private directory
#else
#define STATE_PATH "/run/allplay-rootd.state"
#endif

static bool valid(const RootdState *s) {
    RootdRadios r = s->radios;
    return s->bluetooth >= -1 && s->bluetooth <= 1 && s->hotspot >= -1 && s->hotspot <= 1 &&
           s->pending <= 3 &&
#ifdef ALLPLAY_ATOM
           ((r.hci == HCI_BSA && r.role == ADAPTER_FRONT) ||
            ((r.hci == HCI_MISSING || r.hci == HCI_UNKNOWN) && r.role == ADAPTER_UNKNOWN)) &&
#else
           r.hci >= HCI_MISSING && r.hci < UINT16_MAX &&
           (unsigned)r.role <= ADAPTER_REAR && (r.hci >= 0 || r.role == ADAPTER_UNKNOWN) &&
#endif
           (unsigned)r.wifi <= WIFI_STARTING && s->va_block >= -1 && s->va_block <= 1 &&
           s->sim_share >= SIM_SHARE_UNAVAILABLE && s->sim_share <= SIM_SHARE_ERROR;
}

static int format(char *line, size_t size, const RootdState *s) {
    return snprintf(line, size, "v5 %d %d %u %d %u %u %d %d %d\n", s->bluetooth, s->hotspot, s->pending,
                    s->radios.hci, (unsigned)s->radios.role, (unsigned)s->radios.wifi, s->va_block,
                    s->sim_share, s->mfi_missing);
}

bool rootd_state_read(const char *path, RootdState *out) {
    int fd = open(path && *path ? path : STATE_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    char line[64] = {0}, canonical[64];
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
              st.st_size > 0 && st.st_size < (off_t)sizeof line;
#ifndef DEVICES_VIEW_ONLY
    // Only restore a record written by this daemon.
    ok = ok && st.st_uid == geteuid() && (st.st_mode & 07777) == 0444;
#endif
    if (ok) ok = read(fd, line, sizeof line) == st.st_size;
    close(fd);
    if (!ok) return false;
    RootdState s = {.radios.hci = HCI_UNKNOWN, .va_block = -1, .sim_share = SIM_SHARE_UNAVAILABLE};
    unsigned version, role, wifi, missing;
    int share;
    int fields = sscanf(line, "v%1u %2d %2d %1u %5d %1u %1u %2d %2d %1u", &version, &s.bluetooth,
                        &s.hotspot, &s.pending, &s.radios.hci, &role, &wifi, &s.va_block, &share, &missing);
    int n;
    if ((fields == 10 && version == 5 && missing <= 1) || (fields == 9 && version == 4) ||
        (fields == 8 && version == 3) || (fields == 7 && version == 2)) {
        s.radios.role = (AdapterRole)role;
        s.radios.wifi = (WifiDevice)wifi;
        if (version >= 4) s.sim_share = (SimShareState)share;
        if (version == 5) {
            s.mfi_missing = missing;
            n = format(canonical, sizeof canonical, &s);
        } else if (version == 4)
            n = snprintf(canonical, sizeof canonical, "v4 %d %d %u %d %u %u %d %d\n",
                         s.bluetooth, s.hotspot, s.pending, s.radios.hci, role, wifi, s.va_block, share);
        else if (version == 3)
            n = snprintf(canonical, sizeof canonical, "v3 %d %d %u %d %u %u %d\n",
                         s.bluetooth, s.hotspot, s.pending, s.radios.hci, role, wifi, s.va_block);
        else n = snprintf(canonical, sizeof canonical, "v2 %d %d %u %d %u %u\n",
                          s.bluetooth, s.hotspot, s.pending, s.radios.hci, role, wifi);
    } else if (fields == 4 && version == 1) {
        n = snprintf(canonical, sizeof canonical, "v1 %d %d %u\n", s.bluetooth, s.hotspot, s.pending);
    } else return false;
    if (!valid(&s) || n != st.st_size || memcmp(line, canonical, n)) return false;
    *out = s;
    return true;
}

#ifndef DEVICES_VIEW_ONLY
static RootdState last;
static bool published;
static const RootdRadios unknown = {.hci = HCI_UNKNOWN};

void rootd_state_open(void) {
    published = rootd_state_read(STATE_PATH, &last);
    // Reprobe hardware and the VA block. Never restore a previous sharing request.
    if (published) rootd_state_publish(last.bluetooth, last.hotspot, 0, unknown, -1, SIM_SHARE_OFF, false);
}

bool rootd_state_previous(int *bluetooth, int *hotspot) {
    if (bluetooth) *bluetooth = published ? last.bluetooth : -1;
    if (hotspot) *hotspot = published ? last.hotspot : -1;
    return published && (last.bluetooth >= 0 || last.hotspot >= 0);
}

void rootd_state_publish(int bluetooth, int hotspot, unsigned pending_mask, RootdRadios radios,
                         int va_block, SimShareState sim_share, bool mfi_missing) {
    RootdState s = {bluetooth, hotspot, pending_mask, radios, va_block, sim_share, mfi_missing};
    if (!valid(&s)) return;
    if (published && bluetooth == last.bluetooth && hotspot == last.hotspot &&
        pending_mask == last.pending && radios.hci == last.radios.hci &&
        radios.role == last.radios.role && radios.wifi == last.radios.wifi &&
        va_block == last.va_block && sim_share == last.sim_share && mfi_missing == last.mfi_missing) return;

    // Replace the directory entry, never truncate a file held by a reader or
    // follow a symlink at the public path. A failed write keeps the old state.
    char tmp[] = STATE_PATH ".XXXXXX";
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) {
        perror("allplay-rootd: create switch state");
        return;
    }
    char line[64];
    int len = format(line, sizeof line, &s);
    bool ok = write(fd, line, len) == len && fchmod(fd, 0444) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok || rename(tmp, STATE_PATH) != 0) {
        perror("allplay-rootd: publish switch state");
        unlink(tmp);
        return;
    }
    published = true;
    last = s;
}

void rootd_state_close(void) {
    if (published) rootd_state_publish(last.bluetooth, last.hotspot, 0, unknown, -1, SIM_SHARE_UNAVAILABLE, false);
    published = false;
}
#endif
