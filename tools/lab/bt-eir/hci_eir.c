// Raw-HCI Read/Write Extended Inquiry Response for BlueZ hosts without hcitool.
// usage: hci_eir read <hci_dev>          -> dump EIR AD structures
//        hci_eir writehex <hci_dev> FILE -> write 240-byte EIR blob (hex text)
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <poll.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#define HCI_CHANNEL_RAW 0

struct sockaddr_hci { unsigned short hci_family, hci_dev, hci_channel; };

struct hci_ufilter { uint32_t type_mask; uint32_t event_mask[2]; uint16_t opcode; };
static int hci_open(unsigned short dev) {
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) { perror("socket"); return -1; }
    struct sockaddr_hci a = { AF_BLUETOOTH, dev, HCI_CHANNEL_RAW };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); close(fd); return -1; }
    struct hci_ufilter uf = { 0xffffffffu, { 0xffffffffu, 0xffffffffu }, 0 };
    if (setsockopt(fd, 0 /*SOL_HCI*/, 2 /*HCI_FILTER*/, &uf, sizeof uf) < 0) perror("setsockopt HCI_FILTER");
    return fd;
}

/* returns event plen; copies return params (after status) to out; -1 on timeout/error */
static int cmd(int fd, unsigned short op, const unsigned char *params, int plen,
               unsigned char *out, int outmax) {
    unsigned char b[260];
    if (plen > 250) return -1;
    b[0] = 0x01;  /* HCI_COMMAND_PKT */
    b[1] = op & 0xff; b[2] = op >> 8; b[3] = plen;
    if (plen) memcpy(b + 4, params, plen);
    if (write(fd, b, plen + 4) != plen + 4) { perror("write cmd"); return -1; }
    for (int tries = 0; tries < 40; ++tries) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
        unsigned char ev[300];
        ssize_t n = read(fd, ev, sizeof ev);
        if (n < 6) continue;
        fprintf(stderr, "ev[%02x] len %d\n", ev[0], (int)n);
        unsigned char *e = ev; int en = (int)n;
        if (e[0] == 0x04) { e = ev + 1; en = (int)n - 1; }   /* HCI_EVENT_PKT */
        if (en < 6) continue;
        if (e[0] == 0x0f && en >= 6) {
            unsigned short eop = e[4] | (e[5] << 8);
            if (eop == op) fprintf(stderr, "cmd status 0x%02x\n", e[2]);
            if (eop == op && e[2]) return -1;
            continue;
        }
        if (e[0] != 0x0e) continue;
        unsigned short eop = e[3] | (e[4] << 8);
        if (eop != op) continue;
        int st = e[5];
        int rplen = e[1] - 3;   /* parameters after status */
        if (st != 0) { fprintf(stderr, "opcode 0x%04x status 0x%02x\n", op, st); return -1; }
        if (rplen > outmax) rplen = outmax;
        memcpy(out, e + 6, rplen);
        return rplen;
    }
    fprintf(stderr, "no command-complete for 0x%04x\n", op);
    return -1;
}

static void parse_eir(const unsigned char *p, int n) {
    int i = 0;
    while (i < n && p[i]) {
        int len = p[i];
        if (i + 1 + len > n) { printf("  [truncated AD at %d len %d]\n", i, len); break; }
        unsigned type = p[i+1];
        printf("  AD type 0x%02x len %d:", type, len - 1);
        for (int j = 0; j < len - 1; ++j) printf(" %02x", p[i+2+j]);
        if (type == 0x01) printf("  [flags]");
        else if (type == 0x09 || type == 0x08) printf("  [name: %.*s]", len - 1, (const char *)p + i + 2);
        else if (type == 0x07 || type == 0x06 || type == 0x03 || type == 0x02 || type == 0x15) printf("  [uuid list]");
        printf("\n");
        i += 1 + len;
    }
    printf("total used %d of 240\n", i);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) { fprintf(stderr, "usage: %s read DEV | writehex DEV FILE\n", argv[0]); return 2; }
    unsigned short dev = (unsigned short)atoi(argv[2]);
    int fd = hci_open(dev);
    if (fd < 0) return 1;
    unsigned char out[260];
    if (!strcmp(argv[1], "read")) {
        int r = cmd(fd, 0x0C51, NULL, 0, out, sizeof out);
        if (r < 0) return 1;
        printf("fec=%d\n", out[0]);
        parse_eir(out + 1, 240);
        printf("raw:");
        for (int i = 0; i < 240; ++i) printf("%02x", out[1+i]);
        printf("\n");
    } else if (!strcmp(argv[1], "writehex") && argc == 4) {
        FILE *f = fopen(argv[3], "r");
        if (!f) { perror("fopen"); return 1; }
        unsigned char eir[240]; int n = 0; int c;
        while (n < 240 && (c = fgetc(f)) != EOF) {
            if (c == '\n' || c == ' ' || c == '\r') continue;
            int hi = -1, lo;
            if (c >= '0' && c <= '9') hi = c - '0'; else if (c >= 'a' && c <= 'f') hi = c - 'a' + 10; else if (c >= 'A' && c <= 'F') hi = c - 'A' + 16 - 6; else continue;
            int d = fgetc(f); if (d >= '0' && d <= '9') lo = d - '0'; else if (d >= 'a' && d <= 'f') lo = d - 'a' + 10; else if (d >= 'A' && d <= 'F') lo = d - 'A' + 10; else { fprintf(stderr, "bad hex\n"); return 1; }
            eir[n++] = (hi << 4) | lo;
        }
        fclose(f);
        if (n != 240) { fprintf(stderr, "need 240 bytes, got %d\n", n); return 1; }
        unsigned char params[241]; params[0] = 0;
        memcpy(params + 1, eir, 240);
        int r = cmd(fd, 0x0C52, params, 241, out, sizeof out);
        printf("write EIR: %s\n", r >= 0 ? "ok" : "FAILED");
        return r >= 0 ? 0 : 1;

    } else if (!strcmp(argv[1], "cmd") && argc >= 5) {
        unsigned ogf = (unsigned)strtoul(argv[3], NULL, 0), ocf = (unsigned)strtoul(argv[4], NULL, 0);
        unsigned op = (ogf << 10) | ocf;
        unsigned char params[250]; int plen = 0;
        if (argc > 5) {
            const char *h = argv[5];
            while (h[0] && h[1] && plen < 250) { unsigned v; sscanf(h, "%2x", &v); params[plen++] = (unsigned char)v; h += 2; }
        }
        int r = cmd(fd, (unsigned short)op, params, plen, out, sizeof out);
        printf("op=0x%04x resp len=%d:", op, r);
        for (int i = 0; i < r; ++i) printf(" %02x", out[i]);
        printf("\n");
    } else return 2;
    close(fd);
    return 0;
}
