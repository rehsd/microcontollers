#ifndef VTERM_H
#define VTERM_H

// Text console on the HDMI screen (the "local" console session).
//
// An 8x16 character grid on the video frame buffer: 80x30 at 640x480 (40x15
// in 320x240 doubled mode). It is a stdio driver, so printf can reach it;
// console.c points stdio at it while a command typed on the USB keyboard runs.
// Understands the terminal codes shred OS prints: \r \n \b \t, ANSI colors
// (30-37, 90-97, 38;5;n, bold, reset), erase line/screen and cursor moves.
//
// Scrollback: lines that scroll off the top are kept (in PSRAM if detected,
// else a small heap buffer). Shift+PgUp/PgDn, Shift+Up/Down and Shift+Home/End
// on the USB keyboard look back through them; new output or any other key
// returns to the live screen.
//
// Screen ownership: the console draws only while it owns the screen. Video
// demos call vterm_pause() / vterm_resume() around themselves; while paused,
// text still goes into the console's buffer and appears on resume.

#include <stdbool.h>
#include <stdint.h>
#include "pico/stdio.h"

// Background color of the console (RGB332). Black once the console takes over
// from the boot screen: the monitor has already locked on by then. The boot
// screen itself stays dark gray (VIDEO_BOOT_BG in video.c), because some
// monitors won't lock onto a nearly all-black picture. If the monitor drops
// out on the console, try 0x49 (dark gray) here.
#ifndef VTERM_BG
#define VTERM_BG            0x00        // black
#endif
#define VTERM_CURSOR_MS     500         // cursor blink half-period

// Scrollback size in lines. In PSRAM each line is 240 bytes (80 columns x
// char/fg/bg), so 1000 lines = 240 KB of the 8 MB. Without PSRAM, a small
// buffer comes from the heap instead.
#ifndef VTERM_SCROLLBACK_LINES
#define VTERM_SCROLLBACK_LINES       1000
#endif
#ifndef VTERM_SCROLLBACK_SRAM_LINES
#define VTERM_SCROLLBACK_SRAM_LINES  40      // ~9.6 KB of heap
#endif

#define VTERM_SCROLL_ALL    100000      // for vterm_scroll_request: to the oldest / back to live

// Set up the console (call after video_init). Starts paused, so the boot
// screen stays up; call vterm_resume() to show the console.
void vterm_init(void);

stdio_driver_t *vterm_stdio_driver(void);   // for stdio_filter_driver()
bool vterm_active(void);                    // set up and currently owns the screen

void vterm_pause(void);                     // stop drawing (nests)
void vterm_resume(void);                    // undo one pause; redraws when it reaches 0
void vterm_clear(void);                     // clear the text and home the cursor

// Call regularly from the main loop (core 0): blinks the cursor and carries
// out scroll requests
void vterm_task(void);

// Ask to scroll the view: lines > 0 looks further back, < 0 toward the live
// screen (VTERM_SCROLL_ALL / -VTERM_SCROLL_ALL: oldest / live). Safe from
// either core (the USB keyboard calls it from core 1); done by vterm_task().
void vterm_scroll_request(int lines);
bool vterm_scrolled_back(void);             // the view is not the live screen
int  vterm_scrollback_capacity(bool *in_psram);   // lines (0 = none)

void vterm_size(int *cols, int *rows);

// The GUI (gui_term.c) shows the console in its Terminal window: the text is
// drawn into that window's picture (px, stride; 'font' a fixed-width gfx font)
// instead of the screen. NULL: back to the screen.
struct gfx_font;
void vterm_set_target(uint8_t *px, int stride, const struct gfx_font *font);
uint32_t vterm_take_dirty(void);            // rows drawn since the last call (a bit per row)
bool vterm_paused(void);                    // something else has the screen (a program, a demo)
void vterm_char_size(int *w, int *h);       // the character cell now in use

#endif // VTERM_H
