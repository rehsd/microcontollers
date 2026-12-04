#ifndef VIDEO_H
#define VIDEO_H

// Video output (DVI over an HDMI connector) on GPIO12-19 using the RP2350's
// HSTX peripheral.
// Sends 640x480 to the monitor from either a 320x240 frame buffer with every
// pixel doubled in both directions, or a full 640x480 frame buffer
// (VIDEO_PIXEL_DOUBLE). 8-bit color, RGB332 (256 colors).
// Runs entirely on DMA + HSTX; the CPU only handles one short interrupt per
// scanline. Console: 'video' (status/help), 'video test [1|2]', 'video clear'.

#include <stdint.h>
#include <stdbool.h>

// 0 = DVI signalling (works on HDMI monitors/TVs; no audio or InfoFrames)
// 1 = HDMI: adds data islands (InfoFrames, audio) in the blanking - not yet implemented
#define VIDEO_HDMI_MODE     0

// System clock, set by video_clock_init() (call it first thing in main()).
// Exact 640x480 @ 60 Hz needs the HSTX at 126 MHz (252 Mbit/s per lane).
//   252 = clk_sys 252 MHz, HSTX = clk_sys / 2, core voltage raised to 1.20 V.
//         Overclock. 252 is a multiple of 12 MHz, as a PIO-USB host needs.
//   126 = clk_sys 126 MHz, HSTX = clk_sys, stock voltage. Slower CPU.
//   0   = leave clk_sys at the 150 MHz default (video at 71.4 Hz).
#define VIDEO_SYS_CLOCK_MHZ 252

// 1 = 320x240 frame buffer (75 KB of RAM), every pixel doubled to 640x480
// 0 = 640x480 frame buffer (300 KB of RAM), full resolution
#define VIDEO_PIXEL_DOUBLE  0

#if VIDEO_PIXEL_DOUBLE
#define VIDEO_WIDTH       320
#define VIDEO_HEIGHT      240
#else
#define VIDEO_WIDTH       640
#define VIDEO_HEIGHT      480
#endif

// RGB332: RRRGGGBB
#define VIDEO_RGB(r, g, b) ((uint8_t)(((r) & 0xE0) | (((g) & 0xE0) >> 3) | ((b) >> 6)))

#define VIDEO_BLACK       0x00
#define VIDEO_WHITE       0xFF
#define VIDEO_RED         0xE0
#define VIDEO_GREEN       0x1C
#define VIDEO_BLUE        0x03
#define VIDEO_YELLOW      0xFC
#define VIDEO_CYAN        0x1F
#define VIDEO_MAGENTA     0xE3
#define VIDEO_GRAY        0x92

// The frame buffer the display shows. Draw into it directly or with the
// functions below; changes appear on the next frame.
extern uint8_t video_framebuffer[VIDEO_WIDTH * VIDEO_HEIGHT];

// Set the system, peripheral and HSTX clocks for the chosen refresh rate.
// Call first thing in main(), before stdio_init_all() and the other drivers,
// so everything else sets itself up at the final clock speed.
void video_clock_init(void);

// Configure HSTX, the pins and DMA, and start sending video. Call once.
void video_init(void);
bool video_running(void);

void video_clear(uint8_t color);
void video_pixel(int x, int y, uint8_t color);
void video_fill_rect(int x, int y, int w, int h, uint8_t color);

// 5x7 font in a 6x8 cell, scaled 1-4x, solid background
void video_draw_char(int x, int y, char c, uint8_t fg, uint8_t bg, uint8_t scale);
void video_draw_string(int x, int y, const char *s, uint8_t fg, uint8_t bg, uint8_t scale);

void video_draw_line(int x0, int y0, int x1, int y1, uint8_t color);

// Wait for the start of the next vertical blank (about 1.4 ms with nothing
// on screen). Drawing right after this avoids most tearing.
void video_wait_vsync(void);

// Color bars, the full 256-color palette and some text
void video_test_pattern(void);

// Returns true when an animation should stop
typedef bool (*video_stop_fn)(void);

// Called once a second during animations (e.g. to refresh the LCD status screen)
typedef void (*video_tick_fn)(void);
void video_set_tick(video_tick_fn fn);

// Motion test: bouncing boxes and a spinning wireframe cube, synced to the
// refresh, with the frame rate on screen. Calls the video_set_tick() callback
// once a second. Runs until should_stop() returns true, then prints frames,
// frame rate and missed frames to the console.
void video_demo_motion(video_stop_fn should_stop);

// If 'line' is a video command, handle it and return true
bool video_handle(const char *line);

#endif // VIDEO_H
