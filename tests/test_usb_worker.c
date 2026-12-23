#ifndef USB_WORKER_TEST
#error "Use only the private USB worker fixture"
#endif
#include "usb_mounts.h"
#include <fcntl.h>
#include <unistd.h>

// The test mounts and ejects a drive by renaming a temporary directory.
void usb_mounts(void (*visit)(int, const char *, unsigned long long, void *), void *opaque) {
    int fd = open("usb", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        visit(fd, "usb", 42, opaque);
        close(fd);
    }
}
