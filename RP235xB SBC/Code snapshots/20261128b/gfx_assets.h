#ifndef GFX_ASSETS_H
#define GFX_ASSETS_H

// Graphics assets for shred OS displays (logos, icons, images).
// 1-bit bitmaps: row-major, 8 pixels per byte, MSB = leftmost pixel,
// set bit = lit. Draw with oled_draw_bitmap().

#include <stdint.h>

// ---- rehsd logo, 64x64 ----
#define LOGO_REHSD_WIDTH    64
#define LOGO_REHSD_HEIGHT   64
extern const uint8_t logo_rehsd_disc[];     // lit disc, letters cut out
extern const uint8_t logo_rehsd_ring[];     // lit letters inside a ring

#endif // GFX_ASSETS_H
