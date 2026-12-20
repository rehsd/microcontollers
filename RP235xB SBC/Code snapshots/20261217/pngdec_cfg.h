#ifndef PNGDEC_CFG_H
#define PNGDEC_CFG_H

// PNGdec (Apache 2.0, https://github.com/bitbank2/PNGdec) settings for shred
// OS. Include this, not PNGdec.h, so every file sees the same structure size.

#define __MCUXPRESSO                    // PNGdec's plain-C build (no Arduino.h)
// Two lines of pixels for images up to 8192 pixels wide at 4 bytes per pixel
#define PNG_MAX_WIDTH           8192
#define PNG_MAX_BUFFERED_PIXELS ((PNG_MAX_WIDTH * 4 + 1) * 2 + 64)
// File reads of 16 KB (the default 2 KB is slow from the SD card)
#define PNG_FILE_BUF_SIZE       16384
#include "PNGdec.h"

// Functions in png.inl that PNGdec.h doesn't declare for C
int  PNGInit(PNGIMAGE *pPNG);
int  DecodePNG(PNGIMAGE *pPage, void *pUser, int iOptions);
void PNGRGB565(PNGDRAW *pDraw, uint16_t *pPixels, int iEndiannes, uint32_t u32Bkgd, int iHasAlpha);

#endif // PNGDEC_CFG_H
