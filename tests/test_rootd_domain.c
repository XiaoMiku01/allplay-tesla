// Private fixture only. Emulate the visible inode of a bind mount with a
// hard link. Neither the real hosts file nor the mount table is touched.
#ifndef ROOTD_DOMAIN_TEST
#error "Use the test-only relative paths and wrapped mount calls"
#endif
#define _GNU_SOURCE
#include "rootd_domain.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define OVERLAY "allplay-rootd-va.hosts"
static const char original[] =
    "127.0.0.1 localhost\n"
    "192.168.90.102 gw\n"
    "192.0.2.1 other VA.TESLA.CN. keep # va.tesla.cn\r\n"
    "2001:db8::1\tva.tesla.cn\talias\n"
    "127.0.0.1 sub.va.tesla.cn ava.tesla.cn va.tesla.cn.example";
static int mounts, unmounts;
static bool fail_mount, fail_unmount;

int __wrap_mount(const char *from, const char *to, const char *type,
                 unsigned long flags, const void *data) {
    assert(!strcmp(from, OVERLAY) && !strcmp(to, "hosts"));
    assert(flags == MS_BIND && !type && !data);
    if (fail_mount) { errno = EPERM; return -1; }
    assert(!rename("hosts", "saved") && !link(from, to));
    ++mounts;
    return 0;
}

int __wrap_umount2(const char *path, int flags) {
    assert(!strcmp(path, "hosts") && flags == (MNT_DETACH | UMOUNT_NOFOLLOW));
    if (fail_unmount) { errno = EBUSY; return -1; }
    assert(!rename("saved", path));
    ++unmounts;
    return 0;
}

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "wx");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
    assert(!chmod(path, 0444));
}

static void check_text(const char *path, const char *expected) {
    char buf[1024] = {0};
    FILE *f = fopen(path, "r");
    assert(f && fread(buf, 1, sizeof buf, f) == strlen(expected) && !fclose(f));
    assert(!strcmp(buf, expected));
}

int main(void) {
    char dir[] = "/tmp/allplay-domain-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    assert(rootd_domain_status() == -1 && !rootd_domain_set(true));
    put("hosts", original);
    assert(rootd_domain_status() == 0 && rootd_domain_set(false));
    fail_mount = true;
    assert(!rootd_domain_set(true) && errno == EPERM);
    assert(rootd_domain_status() == 0 && access(OVERLAY, F_OK) < 0);
    check_text("hosts", original);
    fail_mount = false;

    assert(rootd_domain_set(true) && rootd_domain_set(true));
    assert(rootd_domain_status() == 1 && mounts == 1 && !unmounts);
    check_text("saved", original);
    check_text("hosts",
        "# AllPlay va-block\n"
        "127.0.0.1 localhost\n"
        "192.168.90.102 gw\n"
        "192.0.2.1 other              keep # va.tesla.cn\r\n"
        "2001:db8::1\t           \talias\n"
        "127.0.0.1 sub.va.tesla.cn ava.tesla.cn va.tesla.cn.example\n"
        "0.0.0.0 va.tesla.cn va.tesla.cn.\n:: va.tesla.cn va.tesla.cn.\n");
    fail_unmount = true;
    assert(!rootd_domain_set(false) && rootd_domain_status() == 1);
    fail_unmount = false;

    // A foreign file covers our mount. Do not stack a new mount or detach it.
    assert(!rename("hosts", "hidden"));
    put("hosts", "127.0.0.1 foreign\n");
    assert(rootd_domain_status() == -1 && !rootd_domain_set(false));
    assert(!rootd_domain_set(true) && mounts == 1 && !unmounts);
    check_text("hosts", "127.0.0.1 foreign\n");
    assert(!rename("hidden", "hosts"));
    assert(rootd_domain_set(false) && rootd_domain_set(false));
    assert(rootd_domain_status() == 0 && unmounts == 1);
    check_text("hosts", original);

    // A restart with only the staged copy must not leave the switch wedged.
    // Never remove it if mount information is unavailable or inconclusive.
    put(OVERLAY, "# AllPlay va-block\nleftover\n");
    assert(!rootd_domain_set(false));
    put("mountinfo", "1 0 0:1 / / ro - squashfs root ro\n2 1 0:2 /other hosts rw - tmpfs /run rw\n");
    assert(!rootd_domain_set(false) && !access(OVERLAY, F_OK));
    assert(!unlink("mountinfo"));
    put("mountinfo", "1 0 0:1 / / ro - squashfs root ro\n");
    assert(rootd_domain_set(false) && rootd_domain_status() == 0);
    assert(!unlink("mountinfo") && unmounts == 1);
    check_text("hosts", original);

    // A symlink, wrong marker or group-writable source is not ours.
    assert(!symlink("hosts", OVERLAY));
    assert(!rootd_domain_set(true) && !rootd_domain_set(false));
    assert(!unlink(OVERLAY) && !link("hosts", OVERLAY));
    assert(!rootd_domain_set(false) && unmounts == 1);
    assert(!unlink(OVERLAY) && !chmod("hosts", 0664));
    assert(!rootd_domain_set(true));
    check_text("hosts", original);
    assert(!unlink("hosts"));
    put("hosts", "");
    assert(!rootd_domain_set(true) && mounts == 1);
    assert(!unlink("hosts") && !chdir("/") && !rmdir(dir));
    return 0;
}
