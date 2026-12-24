#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t product, rom, patch;
} FrontImage;

// Read the single unambiguous TCU firmware pair under firmware_dir or qca/.
// The installed patch is an expectation, not proof of the running version.
bool rootd_front_image(const char *firmware_dir, FrontImage *out);

#ifdef __cplusplus
}
#endif
