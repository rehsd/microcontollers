#ifndef LCD_H
#define LCD_H

// Driver for ILI9341-based 2.8" 240x320 SPI TFT modules (write-only, no touch).
// shred RP2350B board: on the shared SPI0 bus (spibus.c), chip select from the
// 74HC138 decoder, data/command on a GPIO. Reset and backlight are optional.

#include <stdint.h>
#include <stdbool.h>

// ---- Connections (keep in sync with gpioctl.h) ----
#define LCD_SPI_SLOT    0       // SPI0 chip select: decoder slot SPI_CS0
#define LCD_PIN_DC      33      // data/command select (also drives debug LED3)
#define LCD_PIN_RST     (-1)    // -1 = not connected (tie RESET high); software reset only
#define LCD_PIN_BL      34      // backlight off until the screen is cleared

// Requested SPI clock. Actual = clk_peri / even divider, at or below this.
// 40 MHz request -> 31.5 MHz with clk_peri at 126 MHz.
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
bool lcd_ready(void);                       // false until lcd_init() has run (drawing calls do nothing)

// 0 = portrait (240x320), 1 = landscape (320x240), 2 = portrait flipped,
// 3 = landscape flipped.
void lcd_set_rotation(uint8_t rotation);

uint16_t lcd_width(void);
uint16_t lcd_height(void);

void lcd_backlight(bool on);

void lcd_fill_screen(uint16_t color);
void lcd_fill_rect(int x, int y, int w, int h, uint16_t color);
void lcd_draw_pixel(int x, int y, uint16_t color);
void lcd_draw_row(int x, int y, int w, const uint16_t *pixels);   // one row of RGB565 pixels

// Text uses a built-in 5x7 font in a 6x8 cell, scaled 1-4x.
// Characters are drawn with a solid background (bg) for speed.
void lcd_draw_char(int x, int y, char c, uint16_t fg, uint16_t bg, uint8_t scale);
void lcd_draw_string(int x, int y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale);

// Draws color bars and sample text to check the display is working.
void lcd_test_pattern(void);

// ---- Diagnostics (the 'lcd' console command) ----
uint32_t lcd_spi_hz(void);                  // SPI speed currently requested for the LCD
void lcd_reinit(uint32_t spi_hz);           // change the SPI speed and run the full init again
void lcd_diag_hold_cs(bool selected);       // true = hold the LCD's chip select low, false = release
void lcd_diag_dc(bool level);               // drive DC (GPIO33) to a fixed level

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
    float       vbus;           // USB 5 V (not shown)
    float       vsys;           // 5V0 rail (ADS1115 AIN1; shown as "5V0")
    float       v3v3;           // 3.3 V rail
    float       v1v1;           // core rail (not shown)
    uint32_t    uptime_s;       // seconds since boot
    const char *build_date;     // e.g. __DATE__  "Nov 27 2026"
    const char *build_time;     // e.g. __TIME__  "10:24:12"
} lcd_status_t;

// Graphical status screen (designed for portrait, 240x320).
// full = true:  clear the screen and draw everything (call once first)
// full = false: redraw only the values (call to refresh, no flicker)
void lcd_draw_status(const lcd_status_t *s, bool full);


#endif // LCD_H
