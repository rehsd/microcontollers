#ifndef SCREENSHOT_H
#define SCREENSHOT_H

// Screenshots: the HDMI screen saved as a PNG file (8-bit, the screen's own
// 256 colors), by default as \Pictures\SHOTnnnn.png on the SD card.
//
//   Console : 'screenshot [FILE]'
//   Keyboard: Print Screen, on the HDMI console or in shredx (where
//             Alt+Print Screen saves just the active window)
//
// The picture is taken straight from the frame buffer. Nothing draws on it
// while the file is written: commands, and shredx's own key handling, run
// one at a time with the background tasks (which do the drawing). A command's
// own output is printed only after the file is saved.
// Core 0 only (uses the file system).

#include <stdbool.h>
#include <stddef.h>

#define SCREENSHOT_DIR      "/Pictures"

// Save the screen. path NULL: the next free \Pictures\SHOTnnnn.png. The name
// used goes in 'saved'. NULL if it worked, else what went wrong.
const char *screenshot_save(const char *path, char *saved, size_t n);
// Part of the screen (shredx: Alt+Print Screen saves the active window).
// Needs shredx's memory for the copy, so only while shredx runs.
const char *screenshot_save_area(int x, int y, int w, int h, char *saved, size_t n);

// Called between commands (main.c's idle): takes a Print Screen pressed on
// the HDMI console and saves the screen, then says where.
void screenshot_task(void);

// Console: 'screenshot [FILE]'. Returns true if the line was handled.
bool screenshot_handle(const char *line);

#endif // SCREENSHOT_H
