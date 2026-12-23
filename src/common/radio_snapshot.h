#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

// One live writer per file. A NULL line releases the lock and removes the file.
bool radio_publish(int *held_fd, const char *path, const char *line, size_t size, gid_t group);
bool radio_read(const char *path, char *line, size_t capacity, uid_t owner);
