#ifndef IMAGE_H
#define IMAGE_H

// Image viewer: PNG files from the SD card on the HDMI screen or the LCD.
// (shredx's Pictures app, which also opens JPEG and BMP, is gui_image.c.)
//
// PNGdec decodes one row at a time, so images of any height and up to 8,192
// pixels wide (PNG_MAX_WIDTH in pngdec_cfg.h) work; its working memory, about
// 166 KB with the row buffers, is in PSRAM. Pictures are
// shrunk to fit (averaging pixels) or enlarged by a whole number if small,
// and centered. On HDMI (RGB332: 256 colors) the colors are dithered
// (Floyd-Steinberg); the LCD shows them in 16-bit color.
//
// Not supported by PNGdec: interlaced PNGs and 16 bits per channel.
//
// Console: show FILE (HDMI), show lcd FILE. Any key returns.

#include <stdbool.h>

enum { IMAGE_HDMI, IMAGE_LCD };

// Decode and draw the file, then wait for a key. False (with a message) if it
// couldn't be shown. For IMAGE_LCD the caller owns the LCD meanwhile.
bool image_show(const char *name, int target);

#endif // IMAGE_H
