#define _GNU_SOURCE
#include "wifi.h"
#include "rootd_net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

// The onboard radio does not require a ConnMan SAP profile. Each new AP
// gets its own identity. rootd_ap_info returns that same pair until teardown.
bool atom_wifi_credentials(HotspotInfo *info) {
    unsigned char bytes[20];
    *info = (HotspotInfo){0};
    if (getrandom(bytes, sizeof bytes, GRND_NONBLOCK) != sizeof bytes) {
        explicit_bzero(bytes, sizeof bytes);
        return false;
    }
    snprintf(info->ssid, sizeof info->ssid, "AllPlay-%02X%02X%02X%02X",
             bytes[0], bytes[1], bytes[2], bytes[3]);
    for (int i = 0; i < 16; ++i)
        snprintf(info->password + 2*i, 3, "%02x", bytes[4+i]);
    explicit_bzero(bytes, sizeof bytes);
    return true;
}

static bool down(void) {
    char state[64];
    return !wifi_bcm_status("bss", state, sizeof state) &&
           (!strcmp(state, "down\n") || !strcmp(state, "down"));
}

bool atom_wifi_beacon_lost(void) {
    // A retune may briefly report down. Unknown is not permission to reset.
    if (!down()) return false;
    usleep(500000);
    return down();
}

// Accept only a primary channel, optional bandwidth/sideband and the
// driver's parenthesized hex value. Caller checks the channel and link.
bool atom_wifi_chanspec(unsigned *out) {
    char line[80];
    if (wifi_bcm_status("chanspec", line, sizeof line)) return false;
    size_t n = strspn(line, "0123456789");
    if (n < 1 || n > 3 || line[0] == '0') return false;
    const char *p = line + n;
    if (*p == 'l' || *p == 'u') ++p;
    else if (!strncmp(p, "/20", 3) || !strncmp(p, "/40", 3) || !strncmp(p, "/80", 3)) p += 3;
    if (!strncmp(p, " (0x", 4)) {
        p += 4;
        n = strspn(p, "0123456789abcdefABCDEF");
        if (!n || n > 4 || p[n] != ')') return false;
        p += n + 1;
    }
    if (*p && strcmp(p, "\n")) return false;
    *out = (unsigned)strtoul(line, NULL, 10);
    return true;
}
