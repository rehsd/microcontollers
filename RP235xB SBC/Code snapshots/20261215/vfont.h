#ifndef VFONT_H_INCLUDED
#define VFONT_H_INCLUDED

// 8x16 bitmap font for the HDMI text console (Spleen 8x16, BSD 2-Clause, see vfont.c).
// Printable ASCII only: index = character - VFONT_FIRST. 16 rows per glyph,
// one byte per row, most significant bit = leftmost pixel.

#include <stdint.h>

#define VFONT_W      8
#define VFONT_H      16
#define VFONT_FIRST  0x20
#define VFONT_COUNT  95            // 0x20 (space) .. 0x7E (~)

extern const uint8_t vfont_8x16[VFONT_COUNT][16];

#endif // VFONT_H_INCLUDED
