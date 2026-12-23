#pragma once

#include <stdbool.h>
#include <stddef.h>

// Paths are absolute within the supplied root, including absolute symlinks.
// The caller owns the returned read-only descriptor.
int usb_source(int rootfd, const char *absolute_path);

// Report the opened file's resolved absolute path within the same root.
bool usb_source_path(int rootfd, int fd, char *path, size_t size);
