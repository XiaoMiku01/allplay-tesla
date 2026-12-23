// Send a BlueZ mgmt Add UUID command (0x0010) directly to the kernel.
// usage: mgmt_uuid add <index> <uuid-text>     (dashes optional)
//        mgmt_uuid remove <index> <uuid-text>
//        mgmt_uuid raw <index> <32-hex-bytes>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#define HCI_DEV_NONE 0xffff
#define HCI_CHANNEL_CONTROL 3
#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002
#define MGMT_OP_ADD_UUID 0x0010
#define MGMT_OP_REMOVE_UUID 0x0011

struct sockaddr_hci { unsigned short hci_family, hci_dev, hci_channel; };

static int parse_uuid(const char *s, unsigned char out[16]) {
    unsigned char be[16]; int n = 0;
    for (; *s; ++s) {
        if (*s == '-') continue;
        int hi = -1, lo = -1;
        char c = *s;
        if (c >= '0' && c <= '9') hi = c - '0';
        else if (c >= 'a' && c <= 'f') hi = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') hi = c - 'A' + 10;
        else return -1;
        if (++n > 16) return -1;
        if (n == 1) { out[0] = (unsigned char)hi; /* not used */ }
        /* simpler: collect nibbles into be[] */
        s++; c = *s; if (!c) return -1;
        if (c >= '0' && c <= '9') lo = c - '0';
        else if (c >= 'a' && c <= 'f') lo = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') lo = c - 'A' + 10;
        else return -1;
        be[n-1] = (hi << 4) | lo;
    }
    if (n != 16) return -1;
    /* Bluetooth 128-bit UUIDs go on the wire little-endian. */
    for (int i = 0; i < 16; ++i) out[i] = be[15 - i];
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: %s add|remove|raw INDEX UUID\n", argv[0]); return 2; }
    unsigned short index = (unsigned short)atoi(argv[2]);
    unsigned char uuid[16];
    if (!strcmp(argv[1], "raw") || !strcmp(argv[1], "removeraw")) {
        if (strlen(argv[3]) != 32) return 2;
        for (int i = 0; i < 16; ++i) { unsigned v; sscanf(argv[3] + 2*i, "%2x", &v); uuid[i] = v; }
    } else if (parse_uuid(argv[3], uuid)) { fprintf(stderr, "bad uuid\n"); return 2; }

    fprintf(stderr, "uuid bytes:"); for (int i=0;i<16;++i) fprintf(stderr, " %02x", uuid[i]); fprintf(stderr, "\n");
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_hci a = { AF_BLUETOOTH, HCI_DEV_NONE, HCI_CHANNEL_CONTROL };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 1; }

    int add = !strcmp(argv[1], "add") || !strcmp(argv[1], "raw");
    if (!strcmp(argv[1], "removeraw")) add = 0;
    unsigned char pkt[6 + 17];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = add ? MGMT_OP_ADD_UUID : MGMT_OP_REMOVE_UUID; pkt[1] = 0;
    pkt[2] = index & 0xff; pkt[3] = index >> 8;
    pkt[4] = add ? 17 : 16; pkt[5] = 0;
    memcpy(pkt + 6, uuid, 16);
    if (add) pkt[6 + 16] = 0;  /* svc_hint */
    if (write(fd, pkt, 6 + (add ? 17 : 16)) < 0) { perror("write mgmt"); return 1; }

    for (int tries = 0; tries < 50; ++tries) {
        unsigned char ev[512];
        ssize_t n = read(fd, ev, sizeof ev);
        if (n < 6) continue;
        unsigned short op = ev[0] | (ev[1] << 8);
        unsigned short idx = ev[2] | (ev[3] << 8);
        unsigned short len = ev[4] | (ev[5] << 8);
        if (idx != index) continue;
        if (op == MGMT_EV_CMD_STATUS) {
            unsigned short cmd = ev[6] | (ev[7] << 8);
            printf("cmd status: cmd=0x%04x status=%u\n", cmd, ev[8]);
            if (cmd == (add ? MGMT_OP_ADD_UUID : MGMT_OP_REMOVE_UUID)) return ev[8] ? 1 : 0;
        } else if (op == MGMT_EV_CMD_COMPLETE) {
            unsigned short cmd = ev[6] | (ev[7] << 8);
            printf("cmd complete: cmd=0x%04x status=%u\n", cmd, ev[8]);
            if (cmd == (add ? MGMT_OP_ADD_UUID : MGMT_OP_REMOVE_UUID)) return ev[8] ? 1 : 0;
        }
    }
    fprintf(stderr, "no response\n"); return 1;
}
