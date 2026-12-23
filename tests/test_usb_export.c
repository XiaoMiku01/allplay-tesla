// The production executable only exports from / to discovered USB mounts.
#include "usb_export.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Simulate losing power immediately after replacing the first changed binary.
int __real_renameat(int, const char *, int, const char *);
int __wrap_renameat(int src, const char *from, int dest, const char *to) {
    int rc = __real_renameat(src, from, dest, to);
    if (!rc && getenv("USB_TEST_INTERRUPT") && !strcmp(to, "QtCar")) _exit(42);
    return rc;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int root = open(argv[1], O_RDONLY | O_DIRECTORY);
    int usb = open(argv[2], O_RDONLY | O_DIRECTORY);
    if (root < 0 || usb < 0) return 2;
    bool ok = usb_export(root, usb);
    close(usb);
    close(root);
    return ok ? 0 : 1;
}
