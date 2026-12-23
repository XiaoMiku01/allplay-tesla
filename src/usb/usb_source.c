#define _GNU_SOURCE
#include "usb_source.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Linux 5.4 has no openat2(RESOLVE_IN_ROOT). Walk one component at a
// time, handling links ourselves and never passing ".." to the kernel.
int usb_source(int rootfd, const char *path) {
    if (!path || path[0] != '/') { errno = EINVAL; return -1; }
    char pending[PATH_MAX], target[PATH_MAX];
    if (strlen(path) >= sizeof pending) { errno = ENAMETOOLONG; return -1; }
    strcpy(pending, path);
    int dirs[PATH_MAX / 2] = {rootfd};
    size_t depth = 0;
    int links = 0, fd = -1;
    char *next = pending;
    while (next) {
        char *name = strsep(&next, "/");
        if (!*name || !strcmp(name, ".")) continue;
        if (!strcmp(name, "..")) {
            if (depth) close(dirs[depth--]);
            continue;
        }
        ssize_t n = readlinkat(dirs[depth], name, target, sizeof target);
        if (n >= 0) {
            if (++links > 40) { errno = ELOOP; goto done; }
            size_t rest = next ? strlen(next) + 1 : 0;
            if ((size_t)n + rest >= sizeof pending) { errno = ENAMETOOLONG; goto done; }
            if (target[0] == '/') {
                while (depth) close(dirs[depth--]);
            }
            if (next) memmove(pending + n + 1, next, rest);
            memcpy(pending, target, n);
            pending[n] = next ? '/' : 0;
            next = pending;
            continue;
        }
        if (errno != EINVAL) goto done;
        // O_NOFOLLOW also covers a component exchanged after readlinkat.
        const int flags = O_CLOEXEC | O_NOFOLLOW;
        if (!next) {
            fd = openat(dirs[depth], name, flags | O_RDONLY | O_NONBLOCK | O_NOCTTY);
            if (fd < 0) goto done;
            struct stat st;
            if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
                close(fd);
                fd = -1;
                errno = EINVAL;
            }
            goto done;
        }
        if (depth + 1 == sizeof dirs / sizeof *dirs) { errno = ENAMETOOLONG; goto done; }
        int dir = openat(dirs[depth], name, flags | O_PATH | O_DIRECTORY);
        if (dir < 0) goto done;
        dirs[++depth] = dir;
    }
    errno = EISDIR;
done:
    while (depth) close(dirs[depth--]);
    return fd;
}

static bool fd_path(int fd, char *buf) {
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, buf, PATH_MAX);
    if (n < 0) return false;
    if (n >= PATH_MAX) { errno = ENAMETOOLONG; return false; }
    buf[n] = 0;
    if (buf[0] != '/') { errno = EINVAL; return false; }
    return true;
}

bool usb_source_path(int rootfd, int fd, char *path, size_t size) {
    char root[PATH_MAX], file[PATH_MAX];
    if (!path) { errno = EINVAL; return false; }
    if (!fd_path(rootfd, root) || !fd_path(fd, file)) return false;
    size_t prefix = !strcmp(root, "/") ? 0 : strlen(root);
    if (strncmp(file, root, prefix) || file[prefix] != '/') { errno = EXDEV; return false; }
    if (strlen(file + prefix) >= size) { errno = ENAMETOOLONG; return false; }
    strcpy(path, file + prefix);
    return true;
}
