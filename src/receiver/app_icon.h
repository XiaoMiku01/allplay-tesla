#pragma once

#include <stdint.h>

// The whole image, including the transparent margin of about 6 pixels.
enum { APP_ICON_SIZE = 164 };

// Premultiplied ARGB32 rows, generated at build time by app_icon_gen.c.
#ifdef __cplusplus
extern "C"
#else
extern
#endif
const uint32_t app_icon[APP_ICON_SIZE * APP_ICON_SIZE];
