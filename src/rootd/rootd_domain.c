// Limit one name for lookups through "hosts: files dns". The factory hosts
// file lives on squashfs. Never write it or reload unrelated name services.
#define _GNU_SOURCE
#include "rootd_domain.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ROOTD_DOMAIN_TEST
#define HOSTS "hosts"
#define OVERLAY "allplay-rootd-va.hosts"
#define MOUNTINFO "mountinfo"
#else
#define HOSTS "/etc/hosts"
#define OVERLAY "/run/allplay-rootd-va.hosts"
#define MOUNTINFO "/proc/self/mountinfo"
#endif

#define DOMAIN "va.tesla.cn"
static const char marker[] = "# AllPlay va-block\n";
static const char entries[] = "\n0.0.0.0 " DOMAIN " " DOMAIN ".\n"
                              ":: " DOMAIN " " DOMAIN ".\n";

static bool trusted(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0022);
}

// A crash before mount or after umount may leave an unused copy. A different
// mount could also be hiding our own. Only clean up the former.
static bool hosts_unmounted(void) {
    FILE *f = fopen(MOUNTINFO, "re");
    if (!f) return false;
    char *line = NULL, path[64];
    size_t capacity = 0;
    bool seen = false;
    while (getline(&line, &capacity, f) > 0) {
        if (sscanf(line, "%*s %*s %*s %*s %63s", path) != 1 || !strcmp(path, HOSTS)) {
            seen = false;
            break;
        }
        seen = true;
    }
    bool clear = seen && feof(f) && !ferror(f);
    free(line);
    fclose(f);
    return clear;
}

static int inspect_overlay(bool cleanup) {
    struct stat hosts, overlay;
    if (lstat(HOSTS, &hosts)) return -1;
    if (!trusted(&hosts) || !hosts.st_nlink) {
        errno = EPERM;
        return -1;
    }
    if (lstat(OVERLAY, &overlay)) return errno == ENOENT ? 0 : -1;
    if (!trusted(&overlay) || (overlay.st_mode & 07777) != 0444) {
        errno = EPERM;
        return -1;
    }
    char buf[sizeof marker - 1];
    int fd = open(OVERLAY, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    bool ours = read(fd, buf, sizeof buf) == sizeof buf && !memcmp(buf, marker, sizeof buf);
    close(fd);
    if (!ours) {
        errno = EINVAL;
        return -1;
    }
    if (hosts.st_dev == overlay.st_dev && hosts.st_ino == overlay.st_ino) return 1;
    if (cleanup && overlay.st_nlink == 1 && hosts_unmounted()) return unlink(OVERLAY);
    errno = EBUSY;
    return -1;
}

int rootd_domain_status(void) {
    return inspect_overlay(false);
}

// Preserve the original bytes of other aliases and comments. Replacing an
// existing name matters because getaddrinfo can return more than one match.
static void remove_matches(char *data) {
    for (char *p = data; *p;) {
        p += strspn(p, " \t\r\n");
        if (*p == '#') {
            p += strcspn(p, "\n");
            continue;
        }
        size_t len = strcspn(p, " \t\r\n#");
        if ((len == sizeof DOMAIN - 1 && !strncasecmp(p, DOMAIN, len)) ||
            (len == sizeof DOMAIN && !strncasecmp(p, DOMAIN ".", len)))
            memset(p, ' ', len);
        p += len;
    }
}

static bool install_overlay(void) {
    // The factory file is under 1 KiB. Reject truncated or binary input.
    char data[65536 + 1];
    int fd = open(HOSTS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat original;
    bool valid = !fstat(fd, &original) && trusted(&original);
    ssize_t n = valid ? read(fd, data, sizeof data) : -1;
    close(fd);
    if (n <= 0 || n >= (ssize_t)sizeof data || n != original.st_size || memchr(data, 0, n)) {
        errno = EINVAL;
        return false;
    }
    data[n] = 0;
    remove_matches(data);

    char tmp[] = OVERLAY ".XXXXXX";
    fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = write(fd, marker, sizeof marker - 1) == sizeof marker - 1 &&
              write(fd, data, n) == n &&
              write(fd, entries, sizeof entries - 1) == sizeof entries - 1 &&
              !fchmod(fd, 0444);
    if (close(fd)) ok = false;
    // Publish only complete copies. Never follow or overwrite an existing path.
    if (!ok || renameat2(AT_FDCWD, tmp, AT_FDCWD, OVERLAY, RENAME_NOREPLACE)) {
        int error = errno;
        unlink(tmp);
        errno = error;
        return false;
    }
    if (mount(OVERLAY, HOSTS, NULL, MS_BIND, NULL)) {
        int error = errno;
        unlink(OVERLAY);
        errno = error;
        return false;
    }
    return rootd_domain_status() == 1;
}

bool rootd_domain_set(bool enabled) {
    int active = inspect_overlay(!enabled);
    if (active < 0) return false;
    if (active == enabled) return true;
    if (enabled) return install_overlay();
    if (umount2(HOSTS, MNT_DETACH | UMOUNT_NOFOLLOW)) return false;
    return !unlink(OVERLAY);
}
