#ifndef OLED_H
#define OLED_H

// Driver for SSD1306 128x64 I2C OLED displays (0.96" 4-pin modules).
// Drawing happens in a 1 KB frame buffer in RAM; oled_update() sends it
// to the display. Uses the shared I2C bus (i2cbus.c).

#include <stdint.h>
#include <stdbool.h>

#define OLED_ADDR       0x3C        // some modules use 0x3D
#define OLED_WIDTH      128
#define OLED_HEIGHT     64

// Initialize the display. Returns false (and the other functions do nothing)
// if no display answers at OLED_ADDR.
bool oled_init(void);
bool oled_present(void);

void oled_clear(void);                              // clear the frame buffer
void oled_update(void);                             // send the frame buffer to the display

void oled_pixel(int x, int y, bool on);
void oled_fill_rect(int x, int y, int w, int h, bool on);

// Text uses a 5x7 font in a 6x8 cell, scaled 1-4x. Lit pixels on a dark cell.
void oled_draw_string(int x, int y, const char *s, uint8_t scale);

// 1-bit bitmap: row-major, 8 pixels per byte, MSB = leftmost pixel.
// Set bits are drawn lit; clear bits are drawn dark.
void oled_draw_bitmap(int x, int y, int w, int h, const uint8_t *bits);

void oled_set_contrast(uint8_t level);              // 0-255
void oled_set_inverted(bool inverted);              // whole-screen invert
void oled_set_flipped(bool flipped);                // rotate 180 degrees

// Logo on the left, two lines of text on the right
void oled_splash(const char *line1, const char *line2);

#endif // OLED_H
