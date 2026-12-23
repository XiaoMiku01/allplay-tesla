// Direct BlueZ mgmt Block/Unblock Device (0x0026/0x0027).
// usage: mgmt_addr block|unblock <index> <AA:BB:CC:DD:EE:FF>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define HCI_DEV_NONE 0xffff
#define HCI_CHANNEL_CONTROL 3
#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002
#define MGMT_OP_BLOCK_DEVICE 0x0026
#define MGMT_OP_UNBLOCK_DEVICE 0x0027
struct sockaddr_hci { unsigned short hci_family, hci_dev, hci_channel; };

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: %s block|unblock INDEX ADDRESS\n", argv[0]); return 2; }
    int block = !strcmp(argv[1], "block"); int unblock = !strcmp(argv[1], "unblock");
    if (!block && !unblock) return 2;
    unsigned short index = (unsigned short)atoi(argv[2]);
    unsigned b[6]; int n = sscanf(argv[3], "%x:%x:%x:%x:%x:%x", &b[0],&b[1],&b[2],&b[3],&b[4],&b[5]);
    if (n != 6) { fprintf(stderr, "bad address\n"); return 2; }
    unsigned char pkt[6 + 7]; memset(pkt, 0, sizeof pkt);
    unsigned short op = block ? MGMT_OP_BLOCK_DEVICE : MGMT_OP_UNBLOCK_DEVICE;
    pkt[0] = op & 0xff; pkt[1] = op >> 8; pkt[2] = index & 0xff; pkt[3] = index >> 8; pkt[4] = 7; pkt[5] = 0;
    for (int i = 0; i < 6; ++i) pkt[6 + i] = b[5 - i];  /* bdaddr_t is little-endian on the wire */
    pkt[12] = 0;  /* BDADDR_BREDR */
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, 1 /*BTPROTO_HCI*/);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_hci a = { AF_BLUETOOTH, HCI_DEV_NONE, HCI_CHANNEL_CONTROL };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 1; }
    if (write(fd, pkt, 13) != 13) { perror("write"); return 1; }
    for (int tries = 0; tries < 50; ++tries) {
        unsigned char ev[256]; ssize_t nn = read(fd, ev, sizeof ev);
        if (nn < 6) continue;
        unsigned short eop = ev[0] | (ev[1] << 8);
        unsigned short idx = ev[2] | (ev[3] << 8);
        if (idx != index) continue;
        if (eop == MGMT_EV_CMD_STATUS) { unsigned short cmd = ev[6] | (ev[7] << 8); if (cmd == op) { printf("status=%u\n", ev[8]); return ev[8] ? 1 : 0; } }
        if (eop == MGMT_EV_CMD_COMPLETE) { unsigned short cmd = ev[6] | (ev[7] << 8); if (cmd == op) { printf("complete status=%u\n", ev[8]); return ev[8] ? 1 : 0; } }
    }
    fprintf(stderr, "no response\n"); return 1;
}
