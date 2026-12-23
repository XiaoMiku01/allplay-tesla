// All mounts, device nodes and sysfs links are simulated. Use the real
// directory's fdinfo only to exercise the mount replacement check.
#ifndef USB_MOUNTS_TEST
#error "Use the private USB mount fixtures"
#endif
#define _GNU_SOURCE
#include "usb_mounts.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static dev_t backing;
static unsigned long long mount_id;
static unsigned visits;
static int last_fd;

int usb_test_stat(const char *path, struct stat *st) {
    assert(!strcmp(path, "/dev/usb") || !strcmp(path, "/dev/regular"));
    st->st_mode = !strcmp(path, "/dev/usb") ? S_IFBLK : S_IFREG;
    st->st_rdev = backing;
    return 0;
}

static void check(int fd, const char *path, unsigned long long id, void *expected) {
    assert(!strcmp(path, expected) && id == mount_id);
    assert(fcntl(fd, F_GETFD) & FD_CLOEXEC);
    struct stat st, target;
    assert(!fstat(fd, &st) && !stat("disk name", &target));
    assert(st.st_dev == target.st_dev && st.st_ino == target.st_ino);
    ++visits;
    last_fd = fd;
}

static void link_device(dev_t dev, const char *target) {
    char name[64];
    snprintf(name, sizeof name, "block/%u:%u", major(dev), minor(dev));
    assert(!unlink(name) || errno == ENOENT);
    if (target) assert(!symlink(target, name));
}

int main(void) {
    char dir[] = "/tmp/allplay-usb-XXXXXX", path[128];
    assert(mkdtemp(dir) && !chdir(dir));
    assert(!mkdir("disk name", 0700) && !mkdir("block", 0700));
    assert(!symlink("disk name", "alias"));
    snprintf(path, sizeof path, "%s/disk name", dir);
    struct stat st;
    int fd = open(path, O_DIRECTORY | O_RDONLY);
    assert(fd >= 0 && !fstat(fd, &st));
    unsigned maj = major(st.st_dev), min = minor(st.st_dev);
    char buf[128];
    snprintf(buf, sizeof buf, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(buf, "r");
    assert(f);
    while (fgets(buf, sizeof buf, f))
        if (sscanf(buf, "mnt_id: %llu", &mount_id) == 1) break;
    assert(mount_id && !fclose(f) && !close(fd));
    usb_mounts(check, path);
    assert(!visits);

    f = fopen("mountinfo", "w");
    assert(f);
    fprintf(f, "incomplete\n%llu 1 %u:%u /\n", mount_id, maj, min);
    fprintf(f, "%llu 1 %u:%u /subdir %s/disk\\040name rw - ext4 /dev/sdz1 rw\n", mount_id, maj, min, dir);
    fprintf(f, "%llu 1 %u:%u / %s/disk\\040name ro,noexec - exfat /dev/sdz1 rw\n", mount_id, maj, min, dir);
    fprintf(f, "%llu 1 %u:%u / %s/disk\\040name rw - exfat /dev/sdz1 ro\n", mount_id, maj, min, dir);
    fprintf(f, "%llu 1 %u:%u / %s/disk\\040name rw - exfat /dev/sdz1 rw\n", mount_id + 1, maj, min, dir);
    fprintf(f, "%llu 1 %u:%u / %s/alias rw - exfat /dev/sdz1 rw\n", mount_id, maj, min, dir);
    fprintf(f, "%llu 1 %u:%u / %s/disk\\040name rw - fuseblk /dev/regular rw\n", mount_id, maj, min, dir);
    assert(!fclose(f));
    const char *usb = "../../devices/pci0000:00/usb12/12-1/host9/target9/block/sdz/sdz1";
    link_device(st.st_dev, usb);
    usb_mounts(check, path);
    assert(!visits);

    f = fopen("mountinfo", "a");
    assert(f);
    for (int i = 0; i < 2; ++i)
        fprintf(f, "%llu 1 %u:%u / %s/disk\\040name rw,nodev shared:2 - exfat /dev/sdz1 rw,noatime\n",
                mount_id, maj, min, dir);
    assert(!fclose(f));
    link_device(st.st_dev, "../../devices/pci0000:00/ata2/host1/block/sdz/sdz1");
    usb_mounts(check, path);
    assert(!visits);
    link_device(st.st_dev, usb);
    usb_mounts(check, path);
    assert(visits == 1 && fcntl(last_fd, F_GETFD) < 0 && errno == EBADF);
    link_device(st.st_dev, NULL);
    usb_mounts(check, path);
    assert(visits == 1);

    f = fopen("mountinfo", "w");
    assert(f);
    fprintf(f, "%llu 1 %u:%u / %s/disk\\040name rw - fuseblk /dev/usb rw\n", mount_id, maj, min, dir);
    assert(!fclose(f));
    backing = maj ? st.st_dev : makedev(8, 17);
    link_device(backing, usb);
    usb_mounts(check, path);
    assert(visits == 2);
    link_device(backing, NULL);
    assert(!unlink("mountinfo") && !unlink("alias"));
    assert(!rmdir("disk name") && !rmdir("block") && !chdir("/") && !rmdir(dir));
    return 0;
}
