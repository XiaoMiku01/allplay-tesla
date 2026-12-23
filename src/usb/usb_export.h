#pragma once

#include <stdbool.h>

// Both directory descriptors are borrowed. False includes partial snapshots.
bool usb_export(int rootfd, int volume);
