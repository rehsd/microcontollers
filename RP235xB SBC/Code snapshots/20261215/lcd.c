#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "console.h"
#include "spibus.h"
#include "lcd.h"
#include "psramctl.h"

#define LCD_PSRAM   __uninitialized_psram("lcd")    // the demos' work areas: internal RAM is scarce

#define LCD_SPI         SPIBUS_SPI
#define NATIVE_WIDTH    240
#define NATIVE_HEIGHT   320

// ILI9341 commands used here
#define CMD_SWRESET     0x01
#define CMD_SLPOUT      0x11
#define CMD_INVOFF      0x20
#define CMD_DISPON      0x29
#define CMD_CASET       0x2A
#define CMD_PASET       0x2B
#define CMD_RAMWR       0x2C
#define CMD_MADCTL      0x36
#define CMD_COLMOD      0x3A

// MADCTL bits
#define MADCTL_MY       0x80
#define MADCTL_MX       0x40
#define MADCTL_MV       0x20
#define MADCTL_BGR      0x08    // panel is BGR; clear this if red and blue look swapped

static uint16_t width  = NATIVE_WIDTH;
static uint32_t spi_hz = LCD_SPI_HZ;    // requested SPI speed (changed by lcd_reinit)
static uint16_t height = NATIVE_HEIGHT;

// ---------------------------------------------------------------------------
// Low-level SPI helpers
// ---------------------------------------------------------------------------

// Chip select through the shared SPI0 bus (sets the LCD's SPI speed too)
static inline void cs_select(void)   { spibus_select(LCD_SPI_SLOT, spi_hz); }
static inline void cs_deselect(void) { spibus_deselect(); }

// False until lcd_init() runs. SPI0 is held in reset until then, and touching its
// registers would hang the CPU, so every drawing call does nothing instead.
static bool ready = false;
bool lcd_ready(void) { return ready; }

static void write_cmd(uint8_t cmd) {
    gpio_put(LCD_PIN_DC, 0);            // DC low = command
    cs_select();
    spi_write_blocking(LCD_SPI, &cmd, 1);
    cs_deselect();
}

static void write_data(const uint8_t *data, size_t len) {
    gpio_put(LCD_PIN_DC, 1);            // DC high = data
    cs_select();
    spi_write_blocking(LCD_SPI, data, len);
    cs_deselect();
}

static void write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len) {
    write_cmd(cmd);
    if (len) write_data(data, len);
}

// Define the rectangle that following pixel data fills (inclusive corners)
static void set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    uint8_t cols[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    uint8_t rows[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    write_cmd_data(CMD_CASET, cols, 4);
    write_cmd_data(CMD_PASET, rows, 4);
    write_cmd(CMD_RAMWR);
}

// Pixel data goes out as 16-bit SPI words (one RGB565 pixel each)
static void begin_pixels(void) {
    gpio_put(LCD_PIN_DC, 1);
    cs_select();
    spi_set_format(LCD_SPI, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}

static void end_pixels(void) {
    spi_set_format(LCD_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    cs_deselect();
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void lcd_init(void) {
    spibus_init();                          // safe to call again; main.c normally does it first
    uint32_t actual_hz = spibus_select(LCD_SPI_SLOT, spi_hz);        // also reads back the speed
    spibus_deselect();

    gpio_init(LCD_PIN_DC);
    gpio_set_dir(LCD_PIN_DC, GPIO_OUT);
    gpio_put(LCD_PIN_DC, 1);
    ready = true;

#if LCD_PIN_BL >= 0
    gpio_init(LCD_PIN_BL);
    gpio_set_dir(LCD_PIN_BL, GPIO_OUT);
    gpio_put(LCD_PIN_BL, 0);            // backlight off until the screen is cleared
#endif

#if LCD_PIN_RST >= 0
    // Hardware reset
    gpio_init(LCD_PIN_RST);
    gpio_set_dir(LCD_PIN_RST, GPIO_OUT);
    gpio_put(LCD_PIN_RST, 1); sleep_ms(5);
    gpio_put(LCD_PIN_RST, 0); sleep_ms(20);
    gpio_put(LCD_PIN_RST, 1); sleep_ms(150);
#endif

    write_cmd(CMD_SWRESET);  sleep_ms(150);
    write_cmd(CMD_SLPOUT);   sleep_ms(120);

    uint8_t colmod = 0x55;                  // 16 bits per pixel (RGB565)
    write_cmd_data(CMD_COLMOD, &colmod, 1);

    lcd_set_rotation(2);                    // 0 = portrait, 1 = landscape, 2 = portrait 180, 3 = landscape 180
    write_cmd(CMD_INVOFF);                  // use 0x21 (INVON) instead if colors look inverted
    write_cmd(CMD_DISPON);   sleep_ms(20);

    lcd_fill_screen(LCD_BLACK);
    lcd_backlight(true);

    printf("\x1b[38;5;244mLCD: ILI9341 %ux%u, SPI0 slot %d, %.2f MHz\x1b[0m\n",
           width, height, LCD_SPI_SLOT, actual_hz / 1e6f);
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------

uint32_t lcd_spi_hz(void) { return spi_hz; }

void lcd_reinit(uint32_t hz) {
    spi_hz = hz;
    lcd_init();
}

void lcd_diag_hold_cs(bool selected) {
    if (selected) spibus_select(LCD_SPI_SLOT, spi_hz);
    else          spibus_deselect();
}

void lcd_diag_dc(bool level) {
    gpio_init(LCD_PIN_DC);
    gpio_set_dir(LCD_PIN_DC, GPIO_OUT);
    gpio_put(LCD_PIN_DC, level);
}

void lcd_set_rotation(uint8_t rotation) {
    if (!ready) return;
    static const uint8_t madctl[4] = {
        MADCTL_MX | MADCTL_BGR,                             // 0: portrait
        MADCTL_MV | MADCTL_BGR,                             // 1: landscape
        MADCTL_MY | MADCTL_BGR,                             // 2: portrait flipped
        MADCTL_MX | MADCTL_MY | MADCTL_MV | MADCTL_BGR,     // 3: landscape flipped
    };
    rotation &= 3;
    write_cmd_data(CMD_MADCTL, &madctl[rotation], 1);

    bool landscape = rotation & 1;
    width  = landscape ? NATIVE_HEIGHT : NATIVE_WIDTH;
    height = landscape ? NATIVE_WIDTH  : NATIVE_HEIGHT;
}

uint16_t lcd_width(void)  { return width; }
uint16_t lcd_height(void) { return height; }

void lcd_backlight(bool on) {
#if LCD_PIN_BL >= 0
    gpio_put(LCD_PIN_BL, on);
#else
    (void)on;                           // backlight is tied on
#endif
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void lcd_fill_rect(int x, int y, int w, int h, uint16_t color) {
    if (!ready) return;
    // Clip to the screen
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > width)  w = width - x;
    if (y + h > height) h = height - y;
    if (w <= 0 || h <= 0) return;

    static uint16_t block[256];
    for (size_t i = 0; i < count_of(block); i++) block[i] = color;

    set_window(x, y, x + w - 1, y + h - 1);
    begin_pixels();
    uint32_t remaining = (uint32_t)w * h;
    while (remaining) {
        uint32_t n = remaining > count_of(block) ? count_of(block) : remaining;
        spi_write16_blocking(LCD_SPI, block, n);
        remaining -= n;
    }
    end_pixels();
}

void lcd_fill_screen(uint16_t color) {
    lcd_fill_rect(0, 0, width, height, color);
}

// One row of RGB565 pixels at (x, y), clipped to the screen
void lcd_draw_row(int x, int y, int w, const uint16_t *pixels) {
    if (!ready || y < 0 || y >= height) return;
    if (x < 0) { pixels -= x; w += x; x = 0; }
    if (x + w > width) w = width - x;
    if (w <= 0) return;
    set_window(x, y, x + w - 1, y);
    begin_pixels();
    spi_write16_blocking(LCD_SPI, pixels, (size_t)w);
    end_pixels();
}

void lcd_draw_pixel(int x, int y, uint16_t color) {
    if (!ready) return;
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    set_window(x, y, x, y);
    begin_pixels();
    spi_write16_blocking(LCD_SPI, &color, 1);
    end_pixels();
}

// 5x7 font, ASCII 0x20-0x7E. Each character is 5 columns; bit 0 = top row.
static const uint8_t font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, // ' ' ! "
    {0x14,0x7F,0x14,0x7F,0x14}, {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, // # $ %
    {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, {0x00,0x1C,0x22,0x41,0x00}, // & ' (
    {0x00,0x41,0x22,0x1C,0x00}, {0x08,0x2A,0x1C,0x2A,0x08}, {0x08,0x08,0x3E,0x08,0x08}, // ) * +
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, // , - .
    {0x20,0x10,0x08,0x04,0x02}, {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, // / 0 1
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31}, {0x18,0x14,0x12,0x7F,0x10}, // 2 3 4
    {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03}, // 5 6 7
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, // 8 9 :
    {0x00,0x56,0x36,0x00,0x00}, {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, // ; < =
    {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, {0x32,0x49,0x79,0x41,0x3E}, // > ? @
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22}, // A B C
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x01,0x01}, // D E F
    {0x3E,0x41,0x41,0x51,0x32}, {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, // G H I
    {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40}, // J K L
    {0x7F,0x02,0x04,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E}, // M N O
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, // P Q R
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, // S T U
    {0x1F,0x20,0x40,0x20,0x1F}, {0x7F,0x20,0x18,0x20,0x7F}, {0x63,0x14,0x08,0x14,0x63}, // V W X
    {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00}, // Y Z [
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04}, // \ ] ^
    {0x40,0x40,0x40,0x40,0x40}, {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78}, // _ ` a
    {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, {0x38,0x44,0x44,0x48,0x7F}, // b c d
    {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x08,0x14,0x54,0x54,0x3C}, // e f g
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00}, // h i j
    {0x00,0x7F,0x10,0x28,0x44}, {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78}, // k l m
    {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, {0x7C,0x14,0x14,0x14,0x08}, // n o p
    {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20}, // q r s
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C}, // t u v
    {0x3C,0x40,0x30,0x40,0x3C}, {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C}, // w x y
    {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00}, {0x00,0x00,0x7F,0x00,0x00}, // z { |
    {0x00,0x41,0x36,0x08,0x00}, {0x02,0x01,0x02,0x04,0x02},                             // } ~
};

#define CHAR_W      6   // 5 font columns + 1 spacing
#define CHAR_H      8   // 7 font rows + 1 spacing
#define MAX_SCALE   4

void lcd_draw_char(int x, int y, char c, uint16_t fg, uint16_t bg, uint8_t scale) {
    if (!ready) return;
    static uint16_t cell[CHAR_W * MAX_SCALE * CHAR_H * MAX_SCALE];

    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    unsigned char uc = (unsigned char)c;
    if (uc < 0x20 || uc > 0x7E) uc = '?';

    int cw = CHAR_W * scale;
    int ch = CHAR_H * scale;
    if (x < 0 || y < 0 || x + cw > width || y + ch > height) return;   // no partial chars

    const uint8_t *glyph = font5x7[uc - 0x20];
    for (int row = 0; row < ch; row++) {
        int fy = row / scale;
        for (int col = 0; col < cw; col++) {
            int fx = col / scale;
            bool on = (fx < 5) && (fy < 7) && ((glyph[fx] >> fy) & 1);
            cell[row * cw + col] = on ? fg : bg;
        }
    }

    set_window(x, y, x + cw - 1, y + ch - 1);
    begin_pixels();
    spi_write16_blocking(LCD_SPI, cell, cw * ch);
    end_pixels();
}

void lcd_draw_string(int x, int y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    int start_x = x;

    for (; *s; s++) {
        if (*s == '\n') {
            x = start_x;
            y += CHAR_H * scale;
            continue;
        }
        if (x + CHAR_W * scale > width) {       // wrap at the right edge
            x = start_x;
            y += CHAR_H * scale;
        }
        if (y + CHAR_H * scale > height) break; // off the bottom
        lcd_draw_char(x, y, *s, fg, bg, scale);
        x += CHAR_W * scale;
    }
}

// ---------------------------------------------------------------------------
// Test pattern
// ---------------------------------------------------------------------------

void lcd_test_pattern(void) {
    if (!ready) return;
    static const uint16_t bars[] = {
        LCD_WHITE, LCD_YELLOW, LCD_CYAN, LCD_GREEN,
        LCD_MAGENTA, LCD_RED, LCD_BLUE, LCD_BLACK,
    };
    int bar_w = width / (int)count_of(bars);

    for (size_t i = 0; i < count_of(bars); i++) {
        lcd_fill_rect((int)i * bar_w, 0, bar_w, height / 2, bars[i]);
    }
    lcd_fill_rect(0, height / 2, width, height - height / 2, LCD_BLACK);

    char info[32];
    snprintf(info, sizeof(info), "%ux%u", width, height);

    lcd_draw_string(8, height / 2 + 8,  "shred OS", LCD_YELLOW, LCD_BLACK, 3);
    lcd_draw_string(8, height / 2 + 40, info,       LCD_WHITE,  LCD_BLACK, 2);
    lcd_draw_string(8, height / 2 + 64, "RED",   LCD_RED,   LCD_BLACK, 2);
    lcd_draw_string(56, height / 2 + 64, "GREEN", LCD_GREEN, LCD_BLACK, 2);
    lcd_draw_string(128, height / 2 + 64, "BLUE", LCD_BLUE,  LCD_BLACK, 2);

    // 1-pixel border to check the edges are aligned
    lcd_fill_rect(0, 0, width, 1, LCD_WHITE);
    lcd_fill_rect(0, height - 1, width, 1, LCD_WHITE);
    lcd_fill_rect(0, 0, 1, height, LCD_WHITE);
    lcd_fill_rect(width - 1, 0, 1, height, LCD_WHITE);
}

// ---------------------------------------------------------------------------
// Starfield demo
// ---------------------------------------------------------------------------

#define STAR_COUNT      200
#define STAR_MAX_Z      1024    // farthest depth
#define STAR_SPEED      6       // depth units per frame
#define STAR_FOV        32      // projection scale: larger = wider spread

typedef struct {
    int32_t x, y, z;            // position in 3D space (x, y: -1000..1000)
    int16_t px, py;             // where it was last drawn (-1 = not drawn)
    uint8_t size;               // last drawn size, so it can be erased
} star_t;

static void star_spawn(star_t *s, bool at_far_plane) {
    s->x  = (rand() % 2001) - 1000;
    s->y  = (rand() % 2001) - 1000;
    s->z  = at_far_plane ? STAR_MAX_Z : (rand() % STAR_MAX_Z) + 1;
    s->px = -1;
}

void lcd_demo_starfield(lcd_stop_fn should_stop) {
    if (!ready) return;
    if (!psramctl_ready()) { printf(ANSI_RED "This demo keeps its stars in PSRAM, which wasn't found" ANSI_RESET "\n"); return; }
    static star_t LCD_PSRAM stars[STAR_COUNT];      // every star is set up below before it is used
    const int cx = width / 2;
    const int cy = height / 2;

    srand(time_us_32());
    for (int i = 0; i < STAR_COUNT; i++) {
        star_spawn(&stars[i], false);   // start spread through the depth
    }
    lcd_fill_screen(LCD_BLACK);

    uint32_t frames = 0;
    uint64_t start = time_us_64();

    while (!(should_stop && should_stop())) {
        for (int i = 0; i < STAR_COUNT; i++) {
            star_t *s = &stars[i];

            // Erase the star where it was last drawn
            if (s->px >= 0) {
                lcd_fill_rect(s->px, s->py, s->size, s->size, LCD_BLACK);
                s->px = -1;
            }

            // Move it toward the viewer
            s->z -= STAR_SPEED;
            if (s->z <= 0) {
                star_spawn(s, true);
            }

            // Project 3D position onto the screen
            int sx = cx + (s->x * STAR_FOV) / s->z;
            int sy = cy + (s->y * STAR_FOV) / s->z;
            if (sx < 0 || sy < 0 || sx >= width || sy >= height) {
                star_spawn(s, true);    // flew off the edge: start again far away
                continue;
            }

            // Closer stars are brighter and bigger
            uint8_t b = 120 + (135 * (STAR_MAX_Z - s->z)) / STAR_MAX_Z;   // 120 (far) to 255 (near)
            if (s->z < STAR_MAX_Z / 4)      s->size = 4;    // close
            else if (s->z < STAR_MAX_Z / 2) s->size = 3;    // middle distance
            else                            s->size = 2;    // far
            lcd_fill_rect(sx, sy, s->size, s->size, LCD_RGB(b, b, b));
            s->px = sx;
            s->py = sy;
        }

        frames++;
        sleep_ms(10);
    }

    float secs = (time_us_64() - start) / 1e6f;
    printf("Starfield: %lu frames in %.1f s (%.1f fps)\n",
           (unsigned long)frames, secs, secs > 0 ? frames / secs : 0.0f);
    lcd_fill_screen(LCD_BLACK);
}

// ---------------------------------------------------------------------------
// Matrix rain demo
// ---------------------------------------------------------------------------

#define MATRIX_SCALE        2       // character size: 1 = dense/small, 2 = larger
#define MATRIX_FRAME_MS     30      // delay between frames
#define MATRIX_MAX_COLS     (320 / CHAR_W)      // enough for landscape at scale 1
#define MATRIX_MAX_ROWS     (320 / CHAR_H)      // enough for portrait at scale 1

#define MATRIX_HEAD_COLOR   LCD_RGB(230, 255, 230)  // near-white leading character
#define MATRIX_TRAIL_COLOR  LCD_RGB(90, 255, 90)    // bright green trail
#define MATRIX_FADE_COLOR   LCD_RGB(30, 190, 30)    // dimmer green toward the tail

typedef struct {
    int16_t head;       // row of the leading character (negative = waiting to enter)
    uint8_t len;        // trail length in characters
    uint8_t speed;      // frames per step (1 = fastest)
    uint8_t tick;       // frame counter for speed
} drop_t;

static char matrix_random_char(void) {
    return (char)(0x21 + rand() % (0x7E - 0x21 + 1));  // printable, non-space
}

static void matrix_respawn(drop_t *d, int rows) {
    d->head  = -(rand() % rows);        // random delay before it appears
    d->len   = 6 + rand() % 14;
    d->speed = 1 + rand() % 3;
    d->tick  = 0;
}

void lcd_demo_matrix(lcd_stop_fn should_stop) {
    if (!ready) return;
    if (!psramctl_ready()) { printf(ANSI_RED "This demo keeps its grid in PSRAM, which wasn't found" ANSI_RESET "\n"); return; }
    static drop_t drops[MATRIX_MAX_COLS];
    static char LCD_PSRAM grid[MATRIX_MAX_COLS][MATRIX_MAX_ROWS];   // set up below before it is used

    const int cw = CHAR_W * MATRIX_SCALE;
    const int ch = CHAR_H * MATRIX_SCALE;
    int cols = width / cw;
    int rows = height / ch;
    if (cols > MATRIX_MAX_COLS) cols = MATRIX_MAX_COLS;
    if (rows > MATRIX_MAX_ROWS) rows = MATRIX_MAX_ROWS;

    srand(time_us_32());
    for (int c = 0; c < cols; c++) {
        matrix_respawn(&drops[c], rows);
        for (int r = 0; r < rows; r++) grid[c][r] = ' ';
    }
    lcd_fill_screen(LCD_BLACK);

    uint32_t frames = 0;
    uint64_t start = time_us_64();

    while (!(should_stop && should_stop())) {
        for (int c = 0; c < cols; c++) {
            drop_t *d = &drops[c];
            if (++d->tick < d->speed) continue;
            d->tick = 0;

            int x = c * cw;
            int h = d->head;

            // Previous head becomes a bright green trail character
            if (h - 1 >= 0 && h - 1 < rows) {
                lcd_draw_char(x, (h - 1) * ch, grid[c][h - 1], MATRIX_TRAIL_COLOR, LCD_BLACK, MATRIX_SCALE);
            }

            // New head character
            if (h >= 0 && h < rows) {
                grid[c][h] = matrix_random_char();
                lcd_draw_char(x, h * ch, grid[c][h], MATRIX_HEAD_COLOR, LCD_BLACK, MATRIX_SCALE);
            }

            // Fade the back half of the trail
            int f = h - d->len / 2;
            if (f >= 0 && f < rows) {
                lcd_draw_char(x, f * ch, grid[c][f], MATRIX_FADE_COLOR, LCD_BLACK, MATRIX_SCALE);
            }

            // Erase the end of the trail
            int t = h - d->len;
            if (t >= 0 && t < rows) {
                lcd_fill_rect(x, t * ch, cw, ch, LCD_BLACK);
                grid[c][t] = ' ';
            }

            d->head++;
            if (d->head - d->len >= rows) {
                matrix_respawn(d, rows);    // fully off the bottom: start a new drop
            }
        }

        // Occasionally change a character inside a trail, for the flicker effect
        int c = rand() % cols;
        int r = drops[c].head - 1 - rand() % (drops[c].len / 2 + 1);
        if (r >= 0 && r < rows && grid[c][r] != ' ') {
            grid[c][r] = matrix_random_char();
            lcd_draw_char(c * cw, r * ch, grid[c][r], MATRIX_TRAIL_COLOR, LCD_BLACK, MATRIX_SCALE);
        }

        frames++;
        sleep_ms(MATRIX_FRAME_MS);
    }

    float secs = (time_us_64() - start) / 1e6f;
    printf("Matrix: %lu frames in %.1f s (%.1f fps)\n",
           (unsigned long)frames, secs, secs > 0 ? frames / secs : 0.0f);
    lcd_fill_screen(LCD_BLACK);
}



// ---------------------------------------------------------------------------
// Status screen
// ---------------------------------------------------------------------------

// Layout (portrait 240x320)
#define DASH_CARD_X         8
#define DASH_CARD_W         224
#define DASH_HEADER_H       36
#define DASH_TEMP_Y         42
#define DASH_TEMP_H         72
#define DASH_VSYS_Y         120
#define DASH_VSYS_H         72
#define DASH_UPTIME_Y       198
#define DASH_UPTIME_H       50
#define DASH_BUILD_Y        254
#define DASH_BUILD_H        60

// Colors
#define DASH_HEADER_BG      LCD_RGB(0, 50, 110)
#define DASH_BORDER         LCD_RGB(70, 70, 70)
//#define DASH_LABEL          LCD_RGB(150, 150, 150)    //too dark
#define DASH_LABEL          LCD_RGB(210, 210, 210)      //brighter
#define DASH_BAR_EMPTY      LCD_RGB(40, 40, 40)

// Gauge ranges
#define DASH_TEMP_BAR_MAX   80.0f       // full bar, Celsius
#define DASH_VSYS_BAR_MIN   4.0f
#define DASH_VSYS_BAR_MAX   5.5f

static void dash_frame(int x, int y, int w, int h, uint16_t color) {
    lcd_fill_rect(x,         y,         w, 1, color);
    lcd_fill_rect(x,         y + h - 1, w, 1, color);
    lcd_fill_rect(x,         y,         1, h, color);
    lcd_fill_rect(x + w - 1, y,         1, h, color);
}

static void dash_card(int y, int h, const char *label) {
    dash_frame(DASH_CARD_X, y, DASH_CARD_W, h, DASH_BORDER);
    lcd_draw_string(DASH_CARD_X + 8, y + 6, label, DASH_LABEL, LCD_BLACK, 1);
}

// Horizontal bar: filled portion in 'color', the rest dark gray
static void dash_bar(int x, int y, int w, int h, float fraction, uint16_t color) {
    if (fraction < 0.0f) fraction = 0.0f;
    if (fraction > 1.0f) fraction = 1.0f;
    int filled = (int)(fraction * w + 0.5f);
    lcd_fill_rect(x, y, filled, h, color);
    lcd_fill_rect(x + filled, y, w - filled, h, DASH_BAR_EMPTY);
}

// Green inside lo..hi, yellow inside warn_lo..warn_hi, red outside that
static uint16_t rail_color(float v, float lo, float hi, float warn_lo, float warn_hi) {
    if (v >= lo && v <= hi)           return LCD_GREEN;
    if (v >= warn_lo && v <= warn_hi) return LCD_YELLOW;
    return LCD_RED;
}

// Small gray label with the value in larger text beside it
static void dash_rail(int x, int y, const char *label, float v, uint16_t color) {
    char buf[12];
    lcd_draw_string(x, y + 4, label, DASH_LABEL, LCD_BLACK, 1);
    snprintf(buf, sizeof(buf), "%.2f V", v);
    lcd_draw_string(x + 30, y, buf, color, LCD_BLACK, 2);
}

void lcd_draw_status(const lcd_status_t *s, bool full) {
    if (!ready) return;
    char buf[32];

    if (full) {
        lcd_fill_screen(LCD_BLACK);

        // Header bar with centered title
        
        // lcd_fill_rect(0, 0, width, DASH_HEADER_H, DASH_HEADER_BG);
        //const char *title = "shred OS";
        //int title_w = 8 * CHAR_W * 3;               // 8 chars at scale 3
        // lcd_draw_string((width - title_w) / 2, 6, title, LCD_YELLOW, DASH_HEADER_BG, 3);

        // Header bar: title on the left (the clock goes on the right, below)
        lcd_fill_rect(0, 0, width, DASH_HEADER_H, DASH_HEADER_BG);
        lcd_draw_string(8, (DASH_HEADER_H - 16) / 2, "shred OS", LCD_YELLOW, DASH_HEADER_BG, 2);        


        dash_card(DASH_TEMP_Y,   DASH_TEMP_H,   "MCU TEMPERATURE");
        dash_card(DASH_VSYS_Y,   DASH_VSYS_H,   "POWER RAILS");
        dash_card(DASH_UPTIME_Y, DASH_UPTIME_H, "UPTIME");
        dash_card(DASH_BUILD_Y,  DASH_BUILD_H,  "FIRMWARE BUILD");
    }

    // Temperature: large C, smaller F, and a gauge colored by level
    uint16_t temp_color = (s->temp_c < 50.0f) ? LCD_GREEN
                        : (s->temp_c < 70.0f) ? LCD_YELLOW : LCD_RED;
    snprintf(buf, sizeof(buf), "%5.1f C", s->temp_c);
    lcd_draw_string(DASH_CARD_X + 8, DASH_TEMP_Y + 18, buf, temp_color, LCD_BLACK, 3);
    snprintf(buf, sizeof(buf), "%5.1f F", s->temp_c * 9.0f / 5.0f + 32.0f);
    lcd_draw_string(DASH_CARD_X + 136, DASH_TEMP_Y + 26, buf, LCD_WHITE, LCD_BLACK, 2);
    dash_bar(DASH_CARD_X + 8, DASH_TEMP_Y + 52, DASH_CARD_W - 16, 10,
             s->temp_c / DASH_TEMP_BAR_MAX, temp_color);

    // Power rails: 5V0 and 3V3 side by side, centred in the card
    // (VBUS and 1V1 are still read, just not shown)
    int col1 = DASH_CARD_X + 8,  col2 = DASH_CARD_X + 116;
    int row  = DASH_VSYS_Y + 34;
    dash_rail(col1, row, "5V0", s->vsys, rail_color(s->vsys, 4.65f, 5.25f, 4.40f, 5.50f));
    dash_rail(col2, row, "3V3", s->v3v3, rail_color(s->v3v3, 3.20f, 3.40f, 3.10f, 3.50f));

    // Uptime: days and hh:mm:ss
    uint32_t up = s->uptime_s;
    snprintf(buf, sizeof(buf), "%3lud %02lu:%02lu:%02lu",
             (unsigned long)(up / 86400), (unsigned long)((up / 3600) % 24),
             (unsigned long)((up / 60) % 60), (unsigned long)(up % 60));
    lcd_draw_string(DASH_CARD_X + 8, DASH_UPTIME_Y + 22, buf, LCD_CYAN, LCD_BLACK, 2);

    // Firmware build date and time (static, so only drawn on a full draw)
    if (full) {
        lcd_draw_string(DASH_CARD_X + 8, DASH_BUILD_Y + 20, s->build_date, LCD_WHITE, LCD_BLACK, 2);
        lcd_draw_string(DASH_CARD_X + 8, DASH_BUILD_Y + 38, s->build_time, LCD_WHITE, LCD_BLACK, 2);
    }

    // System clock, right end of the header bar (redrawn each refresh)
    snprintf(buf, sizeof(buf), "%3lu MHz", (unsigned long)((s->clk_sys_hz + 500000) / 1000000));
    lcd_draw_string(width - 8 - (int)strlen(buf) * CHAR_W * 2, (DASH_HEADER_H - 16) / 2, buf, LCD_WHITE, DASH_HEADER_BG, 2);
}
