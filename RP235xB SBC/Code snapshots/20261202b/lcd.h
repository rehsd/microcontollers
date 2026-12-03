#ifndef LCD_H
#define LCD_H

// Driver for ILI9341-based 2.8" 240x320 SPI TFT modules (write-only, no touch).
// Uses SPI1 with chip select, data/command, reset and backlight as plain GPIOs.

#include <stdint.h>
#include <stdbool.h>

// ---- Pin assignments (Pico 2, SPI1) ----
#define LCD_PIN_BL      5       // backlight (LED pin on the module)
#define LCD_PIN_DC      6       // data/command select
#define LCD_PIN_RST     7       // reset
#define LCD_PIN_CS      9       // chip select
#define LCD_PIN_SCK     10      // SPI1 SCK
#define LCD_PIN_MOSI    11      // SPI1 TX (module SDI)

// Requested SPI clock. Actual = clk_peri / even divider, at or below this
// 20 MHz request -> 18.75 MHz at 150 MHz. 40 MHz request -> 37.5 MHz at 150 MHz.
#define LCD_SPI_HZ      40000000

// ---- RGB565 colors ----
#define LCD_RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define LCD_BLACK       0x0000
#define LCD_WHITE       0xFFFF
#define LCD_RED         0xF800
#define LCD_GREEN       0x07E0
#define LCD_BLUE        0x001F
#define LCD_CYAN        0x07FF
#define LCD_MAGENTA     0xF81F
#define LCD_YELLOW      0xFFE0
#define LCD_ORANGE      0xFD20
#define LCD_GRAY        0x8410

// Set up SPI and pins, reset and initialize the panel, clear to black,
// and turn on the backlight.
void lcd_init(void);

// 0 = portrait (240x320), 1 = landscape (320x240), 2 = portrait flipped,
// 3 = landscape flipped.
void lcd_set_rotation(uint8_t rotation);

uint16_t lcd_width(void);
uint16_t lcd_height(void);

void lcd_backlight(bool on);

void lcd_fill_screen(uint16_t color);
void lcd_fill_rect(int x, int y, int w, int h, uint16_t color);
void lcd_draw_pixel(int x, int y, uint16_t color);

// Text uses a built-in 5x7 font in a 6x8 cell, scaled 1-4x.
// Characters are drawn with a solid background (bg) for speed.
void lcd_draw_char(int x, int y, char c, uint16_t fg, uint16_t bg, uint8_t scale);
void lcd_draw_string(int x, int y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale);

// Draws color bars and sample text to check the display is working.
void lcd_test_pattern(void);

// Returns true when an animation should stop
typedef bool (*lcd_stop_fn)(void);

// 3D starfield animation. Runs until should_stop() returns true, then clears
// the screen and prints the frame rate to the console.
void lcd_demo_starfield(lcd_stop_fn should_stop);

// "Matrix" digital rain animation in green. Runs until should_stop() returns
// true, then clears the screen and prints the frame rate to the console.
void lcd_demo_matrix(lcd_stop_fn should_stop);

// Values shown on the status screen
typedef struct {
    uint32_t    clk_sys_hz;     // system clock, Hz
    float       temp_c;         // MCU temperature, Celsius
    float       vbus;           // USB 5 V
    float       vsys;           // VSYS voltage
    float       v3v3;           // 3.3 V rail
    float       v1v1;           // core rail
    uint32_t    uptime_s;       // seconds since boot
    const char *build_date;     // e.g. __DATE__  "Nov 27 2026"
    const char *build_time;     // e.g. __TIME__  "10:24:12"
} lcd_status_t;

// Graphical status screen (designed for portrait, 240x320).
// full = true:  clear the screen and draw everything (call once first)
// full = false: redraw only the values (call to refresh, no flicker)
void lcd_draw_status(const lcd_status_t *s, bool full);


#endif // LCD_H
