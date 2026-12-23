// Only inspect mounts the OS has already made. A /dev/sd* name alone does
// not identify USB, and removable=0 is common for USB hard disks.
#define _GNU_SOURCE
#include "usb_mounts.h"

#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifdef USB_MOUNTS_TEST
#define MOUNTINFO "mountinfo"
#define BLOCK_DIR "block"
extern int usb_test_stat(const char *path, struct stat *st);
#define source_stat usb_test_stat
#else
#define MOUNTINFO "/proc/self/mountinfo"
#define BLOCK_DIR "/sys/dev/block"
#define source_stat stat
#endif

static bool writable(const char *options) {
    return options && !strncmp(options, "rw", 2) && (!options[2] || options[2] == ',');
}

// Kernel mountinfo encodes spaces, tabs, newlines and backslashes in octal.
static bool unescape(char *s) {
    char *to = s;
    while (*s) {
        if (*s != '\\') {
            *to++ = *s++;
            continue;
        }
        ++s;
        if (s[0] < '0' || s[0] > '3' || s[1] < '0' || s[1] > '7' ||
            s[2] < '0' || s[2] > '7') return false;
        int c = (s[0] - '0') * 64 + (s[1] - '0') * 8 + (s[2] - '0');
        if (!c || c == '/') return false;
        *to++ = (char)c;
        s += 3;
    }
    *to = 0;
    return true;
}

static bool usb_device(dev_t dev) {
    char link[64], path[PATH_MAX];
    snprintf(link, sizeof link, BLOCK_DIR "/%u:%u", major(dev), minor(dev));
    ssize_t n = readlink(link, path, sizeof path);
    if (n <= 0 || n >= (ssize_t)sizeof path) return false;
    path[n] = 0;
    for (char *p = path; (p = strstr(p, "/usb")); ) {
        p += 4;
        size_t digits = strspn(p, "0123456789");
        if (digits && p[digits] == '/' && strstr(p + digits, "/block/")) return true;
    }
    return false;
}

// Linux 5.4 provides mnt_id in fdinfo, before statx added STATX_MNT_ID.
// The path might have been unmounted or covered since we read mountinfo.
static bool same_mount(int fd, dev_t dev, unsigned long long id) {
    struct stat st;
    struct statvfs fs;
    if (fstat(fd, &st) || st.st_dev != dev || fstatvfs(fd, &fs) || (fs.f_flag & ST_RDONLY))
        return false;
    char file[64], line[128];
    snprintf(file, sizeof file, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(file, "re");
    if (!f) return false;
    unsigned long long actual = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "mnt_id: %llu", &actual) == 1) break;
    fclose(f);
    return actual == id;
}

void usb_mounts(void (*visit)(int, const char *, unsigned long long, void *), void *opaque) {
    FILE *f = fopen(MOUNTINFO, "re");
    if (!f) return;
    char *line = NULL;
    size_t size = 0, count = 0;
    dev_t seen[64];
    while (count < sizeof seen / sizeof seen[0] && getline(&line, &size, f) > 0) {
        unsigned long long id;
        unsigned maj, min;
        int pos = 0;
        if (sscanf(line, "%llu %*u %u:%u %n", &id, &maj, &min, &pos) != 3 ||
            !id || !pos) continue;
        char *fields = line + pos;
        char *sep = strstr(fields, " - ");
        if (!sep) continue;
        *sep = 0;
        // A bind of a subdirectory is not the volume root.
        if (strcmp(strsep(&fields, " "), "/") || !fields) continue;
        char *path = strsep(&fields, " ");
        if (!fields || !writable(strsep(&fields, " ")) || !unescape(path) ||
            path[0] != '/' || !path[1]) continue;
        // mounterd first mounts at a staging path, then moves the mount.
        // Skip formatting and update volumes throughout their lifecycle.
        if (!strcmp(path, "/tmp/usb-staging") || !strcmp(path, "/mnt/format") ||
            !strcmp(path, "/mnt/update")) continue;
        fields = sep + 3;
        char *type = strsep(&fields, " ");
        char *source = strsep(&fields, " ");
        if (!source || !fields || !writable(strsep(&fields, " \n"))) continue;
        dev_t mounted = makedev(maj, min), block = mounted;
        if (!strcmp(type, "fuseblk") || !strcmp(type, "fuse.exfat") ||
            !strcmp(type, "fuse.ntfs-3g")) {
            // FUSE may have an anonymous st_dev. Require a real USB block
            // device as its backing source even in this case.
            struct stat st;
            if (!unescape(source) || strncmp(source, "/dev/", 5) || source_stat(source, &st) ||
                !S_ISBLK(st.st_mode) || (maj && st.st_rdev != mounted)) continue;
            block = st.st_rdev;
        } else if (!maj && strncmp(source, "/dev/", 5)) continue;
        if (!usb_device(block)) continue;
        size_t i = 0;
        while (i < count && seen[i] != block) ++i;
        if (i < count) continue;
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) continue;
        if (same_mount(fd, mounted, id)) {
            seen[count++] = block;
            visit(fd, path, id, opaque);
        }
        close(fd);
    }
    free(line);
    fclose(f);
}
