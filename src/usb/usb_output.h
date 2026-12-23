#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

// All destinations are single components under a verified volume descriptor.
int usb_directory(int parent, const char *name);
bool usb_write_all(int fd, const void *data, size_t size);
int usb_stage(int dir, const char *name);
bool usb_publish(int dir, int fd, const char *name, bool ok, bool invalidate_manifest);
int usb_existing(int dir, const char *name, off_t size);
bool usb_save(int dir, const char *name, const char *data, size_t length);
