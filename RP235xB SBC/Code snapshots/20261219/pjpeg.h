// Progressive JPEGs (stb_image), for gui_image.c
#pragma once
#include <stdint.h>
#include "ff.h"

#define PJPEG_MAX_PIXELS (1024L * 1024L)      // (about 4.5 bytes a pixel while decoding, all PSRAM)

// From the file's current position (left there): its size, or why it can't be read
const char *pjpeg_info(FIL *f, int *w, int *h);
// The picture, a row (RGB) at a time to row(), which returns 0 to stop
const char *pjpeg_decode(FIL *f, int (*row)(void *ctx, int y, const uint8_t *rgb), void *ctx);
