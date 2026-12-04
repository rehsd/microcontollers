#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/vreg.h"
#include "hardware/structs/bus_ctrl.h"
#include "hardware/structs/hstx_ctrl.h"
#include "hardware/structs/hstx_fifo.h"
#include "console.h"
#include "gfx_assets.h"
#include "video.h"

#if VIDEO_HDMI_MODE
#error "VIDEO_HDMI_MODE: HDMI data islands are not implemented yet; use 0 (DVI)"
#endif

// Based on Raspberry Pi's pico-examples/hstx/dvi_out_hstx_encoder.

// ---------------------------------------------------------------------------
// Video timing: 640x480, standard VGA porches
// ---------------------------------------------------------------------------

#define H_FRONT_PORCH   16
#define H_SYNC_WIDTH    96
#define H_BACK_PORCH    48
#define H_ACTIVE        640
#define H_TOTAL         (H_FRONT_PORCH + H_SYNC_WIDTH + H_BACK_PORCH + H_ACTIVE)    // 800

#define V_FRONT_PORCH   10
#define V_SYNC_WIDTH    2
#define V_BACK_PORCH    33
#define V_ACTIVE        480
#define V_TOTAL         (V_FRONT_PORCH + V_SYNC_WIDTH + V_BACK_PORCH + V_ACTIVE)    // 525

// TMDS control symbols (sync is sent on lane 0; lanes 1 and 2 send CTRL_00)
#define TMDS_CTRL_00    0x354u
#define TMDS_CTRL_01    0x0abu
#define TMDS_CTRL_10    0x154u
#define TMDS_CTRL_11    0x2abu

#define SYNC_V0_H0      (TMDS_CTRL_00 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V0_H1      (TMDS_CTRL_01 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V1_H0      (TMDS_CTRL_10 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V1_H1      (TMDS_CTRL_11 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))

// HSTX command expander commands
#define HSTX_CMD_RAW_REPEAT     (0x1u << 12)
#define HSTX_CMD_TMDS           (0x2u << 12)
#define HSTX_CMD_NOP            (0xfu << 12)

// ---------------------------------------------------------------------------
// Pin map (HSTX output bits 0-7 = GPIO12-19). Pico DVI Sock layout:
//   GPIO12 D0+  GPIO13 D0-   GPIO14 CLK+  GPIO15 CLK-
//   GPIO16 D2+  GPIO17 D2-   GPIO18 D1+   GPIO19 D1-
// Change these to match other wiring; each pair is (bit, bit + 1) = (+, -).
// ---------------------------------------------------------------------------

#define HSTX_BIT_CLK    2                           // GPIO14/15
static const int lane_to_bit[3] = { 0, 6, 4 };      // D0 = GPIO12/13, D1 = GPIO18/19, D2 = GPIO16/17

// Layout scale for the boot screen and test pattern (designed for 320x240)
#define S   (VIDEO_WIDTH / 320)

#define VIDEO_FIRST_GPIO  12
#define VIDEO_LAST_GPIO   19

// ---------------------------------------------------------------------------
// Command lists for each kind of scanline
// ---------------------------------------------------------------------------

static uint32_t vblank_line_vsync_off[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V1_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH + H_ACTIVE),
    SYNC_V1_H1,
    HSTX_CMD_NOP
};

static uint32_t vblank_line_vsync_on[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V0_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V0_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH + H_ACTIVE),
    SYNC_V0_H1,
    HSTX_CMD_NOP
};

// Sync for an active line, ending with "640 TMDS pixels follow"
static uint32_t vactive_line[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_NOP,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V1_H0,
    HSTX_CMD_NOP,
    HSTX_CMD_RAW_REPEAT | H_BACK_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_TMDS | H_ACTIVE
};

// ---------------------------------------------------------------------------
// Frame buffer and DMA
// ---------------------------------------------------------------------------

uint8_t __attribute__((aligned(4))) video_framebuffer[VIDEO_WIDTH * VIDEO_HEIGHT];

static uint dma_ch_ping, dma_ch_pong;
static volatile bool dma_pong = false;
static volatile uint v_scanline = 2;
static bool running = false;
static volatile uint32_t frame_count = 0;      // frames sent, for the 'video' status check

// Two line buffers. Each holds a complete active scanline as one DMA
// transfer: the sync command list (copied in once at startup) followed by
// 640 pixels (160 words).
//   Doubled mode: a 320-pixel frame buffer row is expanded into a buffer with
//                 every pixel doubled across, then sent for two scanlines.
//   Full mode:    each 640-pixel row is copied into a buffer and sent once.
#define LINE_HDR_WORDS  count_of(vactive_line)              // 9
#define LINE_WORDS      (LINE_HDR_WORDS + H_ACTIVE / 4)      // 169
static uint32_t __attribute__((aligned(4))) line_buf[2][LINE_WORDS];

#if VIDEO_PIXEL_DOUBLE
// Expand frame buffer row 'row' into line_buf[row & 1]: p0 p1 p2 p3 -> p0 p0 p1 p1 | p2 p2 p3 p3
static void __not_in_flash_func(expand_row)(uint row) {
    const uint32_t *src = (const uint32_t *)&video_framebuffer[row * VIDEO_WIDTH];
    uint32_t *dst = &line_buf[row & 1][LINE_HDR_WORDS];
    for (uint i = 0; i < VIDEO_WIDTH / 4; i++) {
        uint32_t s = src[i];                                            // 4 pixels, p0 in the low byte
        dst[2 * i]     = ((s & 0xFFu) | ((s & 0xFF00u) << 8)) * 0x101u;           // p0 p0 p1 p1
        dst[2 * i + 1] = (((s >> 16) & 0xFFu) | ((s >> 8) & 0xFF0000u)) * 0x101u; // p2 p2 p3 p3
    }
}
#else
// Copy frame buffer row 'row' into line_buf[row & 1]
static void __not_in_flash_func(copy_row)(uint row) {
    const uint32_t *src = (const uint32_t *)&video_framebuffer[row * VIDEO_WIDTH];
    uint32_t *dst = &line_buf[row & 1][LINE_HDR_WORDS];
    for (uint i = 0; i < H_ACTIVE / 4; i++) {
        dst[i] = src[i];
    }
}
#endif

// Point a (finished) DMA channel at new data
static __force_inline void dma_post(dma_channel_hw_t *ch, const void *src, uint words) {
    ch->read_addr = (uintptr_t)src;
    ch->transfer_count = words;
}

// Two DMA channels take turns, each sending one whole scanline and chaining
// to the other. When one finishes, it is set up with the scanline after next
// while the other one runs, so there is a full line (~27 us) to do it.
//
// Doubled mode: buffers are filled one row ahead. When the second scanline of
// row r is posted, row r + 1 is expanded into the other buffer, which row
// r - 1 has just finished with.
// Full mode: line L is copied into line_buf[L & 1] as it is posted; that
// buffer's previous user, line L - 2, is the transfer that just finished.
static void __not_in_flash_func(video_dma_irq)(void) {
    for (;;) {
        // Only service the channel that is due; if it hasn't finished, stop
        uint ch_num = dma_pong ? dma_ch_pong : dma_ch_ping;
        if (!(dma_hw->ints0 & (1u << ch_num))) break;
        dma_hw->intr = 1u << ch_num;
        dma_pong = !dma_pong;
        dma_channel_hw_t *ch = &dma_hw->ch[ch_num];

        uint v = v_scanline;
        if (v >= V_FRONT_PORCH && v < V_FRONT_PORCH + V_SYNC_WIDTH) {
            dma_post(ch, vblank_line_vsync_on, count_of(vblank_line_vsync_on));
        } else if (v < V_TOTAL - V_ACTIVE) {
            dma_post(ch, vblank_line_vsync_off, count_of(vblank_line_vsync_off));
#if VIDEO_PIXEL_DOUBLE
            if (v == V_TOTAL - V_ACTIVE - 1) expand_row(0);          // ready for the first row
#endif
        } else {
            uint line = v - (V_TOTAL - V_ACTIVE);                     // 0-479
#if VIDEO_PIXEL_DOUBLE
            uint row  = line / 2;                                     // 0-239
            dma_post(ch, line_buf[row & 1], LINE_WORDS);
            if ((line & 1) && row + 1 < VIDEO_HEIGHT) expand_row(row + 1);
#else
            copy_row(line);
            dma_post(ch, line_buf[line & 1], LINE_WORDS);
#endif
        }

        v_scanline = (v + 1) % V_TOTAL;
        if (v_scanline == 0) frame_count++;
    }
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void video_clock_init(void) {
#if VIDEO_SYS_CLOCK_MHZ == 252
    // Overclock: raise the core voltage first, let it settle, then speed up.
    // 252 MHz = PLL VCO 1512 MHz / 6 / 1.
    vreg_set_voltage(VREG_VOLTAGE_1_20);
    busy_wait_us(10000);
    set_sys_clock_khz(252000, true);
    uint32_t hz = clock_get_hz(clk_sys);

    // clk_peri (SPI for the LCD and SD card) at clk_sys / 2 = 126 MHz, the same
    // SPI speeds as at 126 MHz. set_sys_clock_khz() had moved it to 48 MHz.
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz / 2);

    // HSTX at clk_sys / 2 = 126 MHz: 252 Mbit/s per lane = 640x480 @ 60.0 Hz
    clock_configure(clk_hstx, 0, CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz / 2);

#elif VIDEO_SYS_CLOCK_MHZ == 126
    // 126 MHz = PLL VCO 1512 MHz / 6 / 2. HSTX sends 2 bits per clock, so
    // 252 Mbit/s per lane = 25.2 MHz pixel clock = 640x480 @ 60.0 Hz.
    set_sys_clock_khz(126000, true);
    uint32_t hz = clock_get_hz(clk_sys);

    // set_sys_clock_khz() moves clk_peri to the 48 MHz USB clock; put it back
    // on clk_sys so SPI (LCD, SD card) keeps running fast
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz);

    // HSTX runs straight from clk_sys
    clock_configure(clk_hstx, 0, CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz);

#elif VIDEO_SYS_CLOCK_MHZ != 0
#error "VIDEO_SYS_CLOCK_MHZ must be 252, 126 or 0"
#endif
}

void video_init(void) {
    // Serial output: 10 bits per TMDS symbol, 2 bits per HSTX clock (DDR),
    // so 5 HSTX clocks per pixel. The clock pins toggle every 5 cycles.
    hstx_ctrl_hw->csr = 0;
    hstx_ctrl_hw->csr =
        HSTX_CTRL_CSR_EXPAND_EN_BITS |
        5u << HSTX_CTRL_CSR_CLKDIV_LSB |
        5u << HSTX_CTRL_CSR_N_SHIFTS_LSB |
        2u << HSTX_CTRL_CSR_SHIFT_LSB |
        HSTX_CTRL_CSR_EN_BITS;

    // TMDS encoder for RGB332: lane 2 = red (3 bits), lane 1 = green (3), lane 0 = blue (2)
    hstx_ctrl_hw->expand_tmds =
        2  << HSTX_CTRL_EXPAND_TMDS_L2_NBITS_LSB |
        0  << HSTX_CTRL_EXPAND_TMDS_L2_ROT_LSB   |
        2  << HSTX_CTRL_EXPAND_TMDS_L1_NBITS_LSB |
        29 << HSTX_CTRL_EXPAND_TMDS_L1_ROT_LSB   |
        1  << HSTX_CTRL_EXPAND_TMDS_L0_NBITS_LSB |
        26 << HSTX_CTRL_EXPAND_TMDS_L0_ROT_LSB;

    // Pixels: 4 per FIFO word, 8 bits each. Control words: one per FIFO word.
    hstx_ctrl_hw->expand_shift =
        4 << HSTX_CTRL_EXPAND_SHIFT_ENC_N_SHIFTS_LSB |
        8 << HSTX_CTRL_EXPAND_SHIFT_ENC_SHIFT_LSB |
        1 << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB |
        0 << HSTX_CTRL_EXPAND_SHIFT_RAW_SHIFT_LSB;

    // Pin mapping: clock pair, then the three data lanes. Each pair's minus
    // pin carries the same data inverted.
    hstx_ctrl_hw->bit[HSTX_BIT_CLK]     = HSTX_CTRL_BIT0_CLK_BITS;
    hstx_ctrl_hw->bit[HSTX_BIT_CLK + 1] = HSTX_CTRL_BIT0_CLK_BITS | HSTX_CTRL_BIT0_INV_BITS;
    for (uint lane = 0; lane < 3; lane++) {
        int bit = lane_to_bit[lane];
        uint32_t sel = (lane * 10)     << HSTX_CTRL_BIT0_SEL_P_LSB |     // even bits, first half-cycle
                       (lane * 10 + 1) << HSTX_CTRL_BIT0_SEL_N_LSB;      // odd bits, second half
        hstx_ctrl_hw->bit[bit]     = sel;
        hstx_ctrl_hw->bit[bit + 1] = sel | HSTX_CTRL_BIT0_INV_BITS;
    }

    for (int pin = VIDEO_FIRST_GPIO; pin <= VIDEO_LAST_GPIO; pin++) {
        gpio_set_function(pin, 0);                  // function 0 = HSTX on GPIO12-19
        gpio_set_slew_rate(pin, GPIO_SLEW_RATE_FAST);           // sharp edges at ~300 Mbit/s
        gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_12MA); // into series R + monitor's 50 ohm
    }

    // DMA ping-pong, paced by the HSTX FIFO
    dma_ch_ping = (uint)dma_claim_unused_channel(true);
    dma_ch_pong = (uint)dma_claim_unused_channel(true);

    dma_channel_config c = dma_channel_get_default_config(dma_ch_ping);
    channel_config_set_chain_to(&c, dma_ch_pong);
    channel_config_set_dreq(&c, DREQ_HSTX);
    dma_channel_configure(dma_ch_ping, &c, &hstx_fifo_hw->fifo,
                          vblank_line_vsync_off, count_of(vblank_line_vsync_off), false);

    c = dma_channel_get_default_config(dma_ch_pong);
    channel_config_set_chain_to(&c, dma_ch_ping);
    channel_config_set_dreq(&c, DREQ_HSTX);
    dma_channel_configure(dma_ch_pong, &c, &hstx_fifo_hw->fifo,
                          vblank_line_vsync_off, count_of(vblank_line_vsync_off), false);

    // Each line buffer starts with the active-line sync commands
    for (int i = 0; i < 2; i++) {
        memcpy(line_buf[i], vactive_line, sizeof(vactive_line));
    }

    dma_hw->ints0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    dma_hw->inte0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    irq_set_exclusive_handler(DMA_IRQ_0, video_dma_irq);
    irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);     // never delayed by USB, timers etc.
    irq_set_enabled(DMA_IRQ_0, true);

    // Give DMA priority on the bus so the video never starves
    bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS;

    // Boot screen
    video_clear(VIDEO_BLACK);
    video_draw_string(88 * S, 100 * S, "shred OS", VIDEO_YELLOW, VIDEO_BLACK, 3 * S);
    video_draw_string(136 * S, 130 * S, CURRENT_BUILD_VERSION, VIDEO_WHITE, VIDEO_BLACK, 2 * S);

    dma_channel_start(dma_ch_ping);
    running = true;

    uint32_t hstx_hz = clock_get_hz(clk_hstx);
    float refresh = hstx_hz * 2.0f / 10.0f / (H_TOTAL * V_TOTAL);
    printf("\x1b[38;5;244mVideo: DVI %dx%d RGB332 on GPIO%d-%d, HSTX %.1f MHz (640x480 @ %.1f Hz)\x1b[0m\n",
           VIDEO_WIDTH, VIDEO_HEIGHT, VIDEO_FIRST_GPIO, VIDEO_LAST_GPIO, hstx_hz / 1e6f, refresh);
}

bool video_running(void) { return running; }

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void video_clear(uint8_t color) {
    memset(video_framebuffer, color, sizeof(video_framebuffer));
}

void video_pixel(int x, int y, uint8_t color) {
    if (x < 0 || y < 0 || x >= VIDEO_WIDTH || y >= VIDEO_HEIGHT) return;
    video_framebuffer[y * VIDEO_WIDTH + x] = color;
}

void video_fill_rect(int x, int y, int w, int h, uint8_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > VIDEO_WIDTH)  w = VIDEO_WIDTH - x;
    if (y + h > VIDEO_HEIGHT) h = VIDEO_HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    for (int row = y; row < y + h; row++) {
        memset(&video_framebuffer[row * VIDEO_WIDTH + x], color, (size_t)w);
    }
}

void video_draw_line(int x0, int y0, int x1, int y1, uint8_t color) {
    int dx = abs(x1 - x0), sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0), sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {                                      // Bresenham
        video_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void video_wait_vsync(void) {
    uint32_t f = frame_count;                       // advances as the blanking starts
    while (frame_count == f) {
        tight_loop_contents();
    }
}

#define CHAR_W      6
#define CHAR_H      8
#define MAX_SCALE   8

void video_draw_char(int x, int y, char c, uint8_t fg, uint8_t bg, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    unsigned char uc = (unsigned char)c;
    if (uc < 0x20 || uc > 0x7E) uc = '?';
    const uint8_t *glyph = gfx_font5x7[uc - 0x20];

    for (int col = 0; col < CHAR_W; col++) {
        uint8_t bits = (col < 5) ? glyph[col] : 0;
        for (int row = 0; row < CHAR_H; row++) {
            bool on = (row < 7) && ((bits >> row) & 1);
            video_fill_rect(x + col * scale, y + row * scale, scale, scale, on ? fg : bg);
        }
    }
}

void video_draw_string(int x, int y, const char *s, uint8_t fg, uint8_t bg, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    int start_x = x;
    for (; *s; s++) {
        if (*s == '\n') {
            x = start_x;
            y += CHAR_H * scale;
            continue;
        }
        if (x + CHAR_W * scale > VIDEO_WIDTH) {       // wrap at the right edge
            x = start_x;
            y += CHAR_H * scale;
        }
        if (y + CHAR_H * scale > VIDEO_HEIGHT) break;
        video_draw_char(x, y, *s, fg, bg, scale);
        x += CHAR_W * scale;
    }
}

void video_test_pattern(void) {
    static const uint8_t bars[8] = {
        VIDEO_WHITE, VIDEO_YELLOW, VIDEO_CYAN, VIDEO_GREEN, VIDEO_MAGENTA, VIDEO_RED, VIDEO_BLUE, VIDEO_BLACK,
    };
    char res[24];
    snprintf(res, sizeof(res), "%dx%d RGB332", VIDEO_WIDTH, VIDEO_HEIGHT);

    video_clear(VIDEO_BLACK);

    // Color bars across the top
    for (int i = 0; i < 8; i++) {
        video_fill_rect(i * 40 * S, 0, 40 * S, 60 * S, bars[i]);
    }

    // All 256 colors: 16 x 16 grid, color = row * 16 + column
    for (int i = 0; i < 256; i++) {
        video_fill_rect((8 + (i % 16) * 10) * S, (72 + (i / 16) * 7) * S, 10 * S, 7 * S, (uint8_t)i);
    }

    video_draw_string(184 * S, 76 * S,  "shred OS",    VIDEO_YELLOW, VIDEO_BLACK, 2 * S);
    video_draw_string(184 * S, 100 * S, res,           VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(184 * S, 112 * S, "256 colors",  VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(184 * S, 124 * S, "640x480 DVI", VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(8 * S,   200 * S, "RED",   VIDEO_RED,   VIDEO_BLACK, 2 * S);
    video_draw_string(56 * S,  200 * S, "GREEN", VIDEO_GREEN, VIDEO_BLACK, 2 * S);
    video_draw_string(128 * S, 200 * S, "BLUE",  VIDEO_BLUE,  VIDEO_BLACK, 2 * S);

#if !VIDEO_PIXEL_DOUBLE
    // Fine detail only full resolution can show: 1-pixel checkerboard and stripes
    for (int y = 0; y < 48; y++) {
        for (int x = 0; x < 96; x++) {
            video_pixel(400 + x, 300 + y, ((x ^ y) & 1) ? VIDEO_WHITE : VIDEO_BLACK);
            video_pixel(512 + x, 300 + y, (x & 1) ? VIDEO_WHITE : VIDEO_BLACK);
        }
    }
    video_draw_string(400, 356, "1-pixel detail", VIDEO_WHITE, VIDEO_BLACK, 1);
#endif

    // 1-pixel border to check the edges are visible
    video_fill_rect(0, 0, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, VIDEO_HEIGHT - 1, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
    video_fill_rect(VIDEO_WIDTH - 1, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
}

// ---------------------------------------------------------------------------
// Motion test
// ---------------------------------------------------------------------------

static video_tick_fn tick_fn = NULL;

void video_set_tick(video_tick_fn fn) { tick_fn = fn; }

#define BOX_COUNT       24
#define TOP_BAR_H       (12 * S)                    // title and frame rate

typedef struct {
    int x, y, dx, dy, size;
    uint8_t color;
} box_t;

// Thicker lines at full resolution so the cube is as visible as at 320x240
static void thick_line(int x0, int y0, int x1, int y1, uint8_t color) {
    for (int t = 0; t < S; t++) {
        video_draw_line(x0 + t, y0, x1 + t, y1, color);
        video_draw_line(x0, y0 + t, x1, y1 + t, color);
    }
}

void video_demo_motion(video_stop_fn should_stop) {
    static box_t boxes[BOX_COUNT];
    static const int8_t verts[8][3] = {
        {-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
        {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1},
    };
    static const uint8_t edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0}, {4,5},{5,6},{6,7},{7,4}, {0,4},{1,5},{2,6},{3,7},
    };

    const int W = VIDEO_WIDTH, H = VIDEO_HEIGHT;
    srand(time_us_32());
    for (int i = 0; i < BOX_COUNT; i++) {
        box_t *b = &boxes[i];
        b->size  = (8 + rand() % 13) * S;
        b->x     = rand() % (W - b->size);
        b->y     = TOP_BAR_H + rand() % (H - TOP_BAR_H - b->size);
        b->dx    = (1 + rand() % 3) * S * ((rand() & 1) ? 1 : -1);
        b->dy    = (1 + rand() % 3) * S * ((rand() & 1) ? 1 : -1);
        b->color = VIDEO_RGB(64 + rand() % 192, 64 + rand() % 192, 64 + rand() % 192);
    }

    video_clear(VIDEO_BLACK);
    video_fill_rect(0, 0, W, TOP_BAR_H, VIDEO_RGB(0, 40, 110));
    video_draw_string(4 * S, 2 * S, "shred OS motion test - any key stops",
                      VIDEO_YELLOW, VIDEO_RGB(0, 40, 110), S);

    int px[8], py[8];                               // cube as last drawn
    bool cube_drawn = false;
    float ax = 0.0f, ay = 0.0f;
    const int cx = W / 2, cy = (H + TOP_BAR_H) / 2;
    const float scale = H * 0.9f;

    uint32_t frames = 0, missed = 0, fps_frames = 0;
    uint64_t start = time_us_64(), fps_time = start;
    video_wait_vsync();
    uint32_t last = frame_count;

    while (!(should_stop && should_stop())) {
        video_wait_vsync();
        uint32_t now = frame_count;
        if (now - last > 1) missed += now - last - 1;   // drawing took longer than a frame
        last = now;

        // Erase everything at its old position first, then draw at the new one
        if (cube_drawn) {
            for (int e = 0; e < 12; e++) {
                thick_line(px[edges[e][0]], py[edges[e][0]],
                           px[edges[e][1]], py[edges[e][1]], VIDEO_BLACK);
            }
        }
        for (int i = 0; i < BOX_COUNT; i++) {
            box_t *b = &boxes[i];
            video_fill_rect(b->x, b->y, b->size, b->size, VIDEO_BLACK);
            b->x += b->dx;
            b->y += b->dy;
            if (b->x < 0)                   { b->x = 0;                       b->dx = -b->dx; }
            if (b->x > W - b->size)         { b->x = W - b->size;             b->dx = -b->dx; }
            if (b->y < TOP_BAR_H)           { b->y = TOP_BAR_H;               b->dy = -b->dy; }
            if (b->y > H - b->size)         { b->y = H - b->size;             b->dy = -b->dy; }
        }
        for (int i = 0; i < BOX_COUNT; i++) {
            video_fill_rect(boxes[i].x, boxes[i].y, boxes[i].size, boxes[i].size, boxes[i].color);
        }

        // Spinning cube: rotate about X and Y, then perspective projection
        float sx = sinf(ax), cxr = cosf(ax), sy = sinf(ay), cyr = cosf(ay);
        for (int v = 0; v < 8; v++) {
            float x = verts[v][0], y = verts[v][1], z = verts[v][2];
            float y1 = y * cxr - z * sx,  z1 = y * sx + z * cxr;     // about X
            float x2 = x * cyr + z1 * sy, z2 = -x * sy + z1 * cyr;   // about Y
            float d  = scale / (z2 + 5.0f);
            px[v] = cx + (int)(x2 * d);
            py[v] = cy + (int)(y1 * d);
        }
        for (int e = 0; e < 12; e++) {
            thick_line(px[edges[e][0]], py[edges[e][0]],
                       px[edges[e][1]], py[edges[e][1]], VIDEO_WHITE);
        }
        cube_drawn = true;
        ax += 0.021f;
        ay += 0.033f;

        // Frame rate, updated once a second in the title bar
        frames++;
        fps_frames++;
        uint64_t t = time_us_64();
        if (t - fps_time >= 1000000) {
            char buf[24];
            snprintf(buf, sizeof(buf), "%5.1f fps", fps_frames * 1e6f / (float)(t - fps_time));
            video_draw_string(W - 60 * S, 2 * S, buf, VIDEO_WHITE, VIDEO_RGB(0, 40, 110), S);
            fps_frames = 0;
            fps_time = t;
            if (tick_fn) tick_fn();                 // e.g. LCD status refresh, once a second
        }
    }

    float secs = (time_us_64() - start) / 1e6f;
    printf("Motion test: %lu frames in %.1f s (%.1f fps), %lu missed frames\n",
           (unsigned long)frames, secs, secs > 0 ? frames / secs : 0.0f, (unsigned long)missed);
    video_clear(VIDEO_BLACK);
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  video          Status and this help\n");
    printf("  video test [N] Test N (default 1): 1 = test pattern, 2 = motion (any key stops)\n");
    printf("  video clear    Clear the screen to black\n");
    printf("\n");
    printf("  %dx%d frame buffer (%u KB), RGB332 (RRRGGGBB), shown as 640x480 on GPIO%d-%d.\n",
           VIDEO_WIDTH, VIDEO_HEIGHT, (unsigned)(sizeof(video_framebuffer) / 1024),
           VIDEO_FIRST_GPIO, VIDEO_LAST_GPIO);
    printf("\n");
}

bool video_handle(const char *line) {
    if (strncmp(line, "video", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;

    const char *args = line + 5;
    while (*args == ' ') args++;

    if (*args == '\0') {
        uint32_t hstx_hz = clock_get_hz(clk_hstx);
        printf("Video: DVI, %s, HSTX %.1f MHz, refresh %.1f Hz (calculated)\n",
               running ? "running" : "not started",
               hstx_hz / 1e6f, hstx_hz * 2.0f / 10.0f / (H_TOTAL * V_TOTAL));
        if (running) {
            // Count frames for half a second to confirm video is really going out
            uint32_t f0 = frame_count;
            sleep_ms(500);
            uint32_t frames = frame_count - f0;
            printf("  Frames      : %lu total, %.1f per second (measured)\n",
                   (unsigned long)frame_count, frames * 2.0f);
            const uint ch[2] = { dma_ch_ping, dma_ch_pong };
            for (int i = 0; i < 2; i++) {
                uint32_t ctrl = dma_hw->ch[ch[i]].ctrl_trig;
                printf("  DMA ch %-2u   : %s%s%s\n", ch[i],
                       (ctrl & DMA_CH0_CTRL_TRIG_BUSY_BITS) ? "busy" : "idle",
                       (ctrl & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS)  ? ", " ANSI_RED "READ ERROR" ANSI_RESET  : "",
                       (ctrl & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS) ? ", " ANSI_RED "WRITE ERROR" ANSI_RESET : "");
            }
        }
        print_usage();
    } else if (strcmp(args, "test") == 0 || strcmp(args, "test 1") == 0) {
        video_test_pattern();
        printf("Video test pattern drawn\n");
    } else if (strcmp(args, "test 2") == 0) {
        printf("Motion test running, press any key to stop\n");
        video_demo_motion(console_key_pressed);
    } else if (strcmp(args, "clear") == 0) {
        video_clear(VIDEO_BLACK);
    } else {
        printf(ANSI_RED "Unknown video command: %s" ANSI_RESET " (type 'video')\n", args);
    }
    return true;
}
