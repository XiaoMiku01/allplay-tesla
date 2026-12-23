#pragma once

#include <stdbool.h>
#include <stdio.h>

// Write one JSON value. A missing string is represented by null.
bool usb_json_string(FILE *out, const char *value);
// qt_path is the resolved name of the exported QtCore library, if available.
// Optional info_complete requires uname, a CPU model, a full Qt version and
// all three version texts. The return value indicates JSON output success.
bool usb_info(FILE *out, int rootfd, const char *qt_path, bool *info_complete);
