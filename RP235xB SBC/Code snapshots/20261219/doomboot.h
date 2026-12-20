#ifndef DOOMBOOT_H
#define DOOMBOOT_H

// Launching Doom, which lives in flash as its own firmware image at
// DOOM_IMAGE_BASE (flashmap.h). Its WAD and saved games are on the SD card:
//   \DOOM\DOOM1.WHX            the WAD ('doom FILE.WHX' picks another)
//   \DOOM\SAVES\DOOMSAVn.DSG   saved games
// Doom reads the WAD into PSRAM itself when it starts.
//
// 'doom' checks the WAD, leaves its name for Doom in PSRAM, sets a marker in
// the watchdog scratch registers and restarts the board. Very early in the
// next start-up, before shred OS sets up anything, doomboot.c sees the marker
// and jumps into the Doom image, which then starts as if it had booted
// normally. Quitting Doom restarts the board, the marker is gone, and shred OS
// starts as usual. If Doom can't start (no card, no WAD...) it restarts into
// shred OS with the reason, which doomboot_report() prints.

#include <stdbool.h>
#include <stdint.h>
#include "flashmap.h"

bool doom_installed(void);          // a valid Doom image is in flash

// Before this layout Doom saved games to the end of flash: true if some are
// still there that aren't on the SD card yet ('doom export' copies them)
bool doom_old_saves_pending(void);

// After the banner: why Doom didn't start, if it came back with a reason
void doomboot_report(void);

// Console: 'doom', 'doom FILE', 'doom info', 'doom export'. Returns true if the line was handled.
bool doomboot_handle(const char *line);

#endif // DOOMBOOT_H
