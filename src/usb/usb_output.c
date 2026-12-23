#define _GNU_SOURCE
#include "usb_output.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAGING ".allplay-export.partial"

int usb_directory(int parent, const char *name) {
    if (mkdirat(parent, name, 0755) && errno != EEXIST) return -1;
    int dir = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return -1;
    struct stat base, child;
    if (!fstat(parent, &base) && !fstat(dir, &child) && base.st_dev == child.st_dev)
        return dir;
    close(dir);
    return -1;
}

bool usb_write_all(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= n;
        p += n;
    }
    return true;
}

// There is one writer per directory. Remove only the reserved staging file
// from an interrupted copy. Never truncate a pre-existing USB file in place.
int usb_stage(int dir, const char *name) {
    struct stat st;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode)) { errno = EINVAL; return -1; }
    } else if (errno != ENOENT) return -1;
    if (!fstatat(dir, STAGING, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode))
        unlinkat(dir, STAGING, 0);
    return openat(dir, STAGING, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
}

static bool sync_dir(int dir) {
    return fsync(dir) == 0 || errno == EINVAL || errno == EOPNOTSUPP;
}

bool usb_publish(int dir, int fd, const char *name, bool ok, bool invalidate_manifest) {
    if (ok && fsync(fd)) ok = false;
    if (close(fd)) ok = false;
    // Invalidate the previous snapshot before the first changed binary or
    // checksum is published. An unplug must not leave a stale success marker.
    if (ok && invalidate_manifest) {
        struct stat st;
        if (!fstatat(dir, "manifest.json", &st, AT_SYMLINK_NOFOLLOW))
            ok = S_ISREG(st.st_mode) && !unlinkat(dir, "manifest.json", 0) && sync_dir(dir);
        else if (errno != ENOENT) ok = false;
    }
    if (ok && !renameat(dir, STAGING, dir, name)) return sync_dir(dir);
    unlinkat(dir, STAGING, 0);
    return false;
}

int usb_existing(int dir, const char *name, off_t size) {
    struct stat st;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
        (size >= 0 && st.st_size != size)) return -1;
    return openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
}

static bool same_prefix(int fd, const char *data, size_t length) {
    char buf[65536];
    while (length) {
        ssize_t n = read(fd, buf, length < sizeof buf ? length : sizeof buf);
        if (n <= 0 || memcmp(buf, data, n)) return false;
        data += n;
        length -= n;
    }
    return true;
}

bool usb_save(int dir, const char *name, const char *data, size_t length) {
    int fd = usb_existing(dir, name, length);
    if (fd >= 0) {
        bool same = same_prefix(fd, data, length);
        close(fd);
        if (same) return true;
    }
    fd = usb_stage(dir, name);
    return fd >= 0 && usb_publish(dir, fd, name, usb_write_all(fd, data, length),
                                  !strcmp(name, "SHA256SUMS"));
}
