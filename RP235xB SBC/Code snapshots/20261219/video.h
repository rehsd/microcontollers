#ifndef VIDEO_H
#define VIDEO_H

// Video output (DVI or HDMI signaling) on GPIO12-19 using the RP2350's
// HSTX peripheral.
// Sends 640x480 to the monitor from either a 320x240 frame buffer with every
// pixel doubled in both directions, or a full 640x480 frame buffer
// (VIDEO_PIXEL_DOUBLE). 8-bit color, RGB332 (256 colors).
// Runs entirely on DMA + HSTX; the CPU only handles one short interrupt per
// scanline. Console: 'video' (status/help), 'video test [1|2]', 'video clear'.

#include <stdint.h>
#include <stdbool.h>

// Signal type: DVI (pixels and sync only; every HDMI monitor/TV accepts it) or
// HDMI (adds a video preamble and guard band to each line, and data islands
// with AVI and SPD InfoFrames once per frame). Chosen at run time with
// video_set_hdmi(); hdmi.c decides from the 'hdmi mode' setting and the EDID.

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

// Where the frame buffer lives:
//   0 = internal SRAM (fastest; uses 300 KB of the 520 KB at 640x480)
//   1 = PSRAM through the XIP cache (frees the SRAM; the scanline copy streams
//       the whole frame through the 16 KB cache, which also holds flash code)
//   2 = PSRAM, uncached (frees the SRAM, leaves the cache to the code; every
//       drawing access goes to the chip, so drawing is slower)
// With 1 or 2, video_init() first times reading rows from PSRAM (streaming DMA
// at 640x480, CPU copy at 320x240). If PSRAM is missing or too slow, it uses a
// frame buffer from the SRAM heap instead ('video' shows which). With 1, each
// row's lines are cleaned out of the cache just before the row is fetched, so
// the stream sees the drawing.
#ifndef VIDEO_FB_IN_PSRAM
#define VIDEO_FB_IN_PSRAM   0
#endif

// Share of a scanline (31.7 us) the row copy from PSRAM may take at startup.
// The interrupt runs at top priority, so a slow copy starves everything else.
#ifndef VIDEO_PSRAM_ROW_BUDGET
#define VIDEO_PSRAM_ROW_BUDGET  0.4f
#endif

// Full resolution with the frame buffer in PSRAM: rows are fetched by a DMA
// channel from the XIP streaming FIFO, two scanlines ahead, with no CPU copy.
// Each fetch must finish before the next starts, one scanline later; the
// startup test must come in under this share of a scanline (it is measured
// with nothing else running, so leave headroom).
// How rows get from PSRAM to the line buffers (full resolution, frame buffer
// in PSRAM):
//   1 = DMA reads the uncached PSRAM address directly. Fewer late rows, BUT a
//       slow PSRAM read stalls the whole DMA engine, including the channels
//       feeding the HSTX, so under heavy drawing the video signal drops out.
//   0 = XIP streaming FIFO + DMA (read through XIP_AUX, so the DMA never
//       stalls). Uses only idle QMI cycles, so heavy drawing into PSRAM can
//       starve it: rows arrive late and show stale data, but sync is never lost.
#ifndef VIDEO_FETCH_DIRECT
#define VIDEO_FETCH_DIRECT      0
#endif

#ifndef VIDEO_STREAM_BUDGET
#define VIDEO_STREAM_BUDGET     0.75f
#endif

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

// The frame buffer the display shows (NULL before video_init). Draw with the
// functions below, or write through video_fb() directly; changes appear on
// the next frame. Where it lives depends on VIDEO_FB_IN_PSRAM (see 'video').
uint8_t *video_fb(void);

// Set the system, peripheral and HSTX clocks for the chosen refresh rate.
// Call first thing in main(), before stdio_init_all() and the other drivers,
// so everything else sets itself up at the final clock speed.
void video_clock_init(void);

// Configure HSTX, the pins and DMA, and start sending video (a black screen).
// Call once, early, so the monitor has a signal to lock onto.
void video_init(void);

// Print video_init's one-line summary. Separate so it can come after the
// banner, while the video itself still starts early.
void video_report(void);
void video_task(void);           // call often: restarts the output if it has lost step
void video_resync(void);         // restart the HSTX output from scratch ('video reset')
bool video_running(void);
// Turn the HDMI signal off (false) and back on (true), for screen blanking:
// with no signal, the monitor can go to sleep. The frame buffer is kept, and
// frames are still counted (by the clock) while it's off. Off fails (false)
// while HDMI audio is playing. On takes the monitor a second or two.
bool video_signal(bool on);
bool video_signal_on(void);
void video_diag(void);        // print the output hardware's state (finding a lost picture)

// Switch between DVI (false) and HDMI (true) signaling. Takes effect at the
// start of the next frame (waits for it if video is running).
void video_set_hdmi(bool hdmi);
bool video_hdmi(void);

// Audio over HDMI (hdmi_audio.c: the demo song, 48 kHz stereo). Needs HDMI
// signaling and the full-resolution CPU-copy frame buffer; returns false if
// it can't start. Takes effect at the start of the next frame.
bool video_set_audio(bool on);
bool video_audio(void);

uint32_t video_frames(void);           // frames sent since video_init() (selftest)

// Draw the startup splash ("shred OS" and the version). Call after video_init(),
// once the monitor has had time to lock on.
void video_boot_screen(void);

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

// Drawing speed test ('video bench'): clears, rectangles, pixels, text and reads
void video_bench(void);

#endif // VIDEO_H
