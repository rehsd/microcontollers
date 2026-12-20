#ifndef DOOMBOOT_H
#define DOOMBOOT_H

// Launching Doom, which lives in flash as its own firmware image:
//   0x10000000  shred OS
//   0x10200000  Doom (built separately: the shred-doom project)
//   0x10300000  Doom's WAD (game data)
//   end of flash, growing down: Doom's saved games
//
// 'doom' sets a marker in the watchdog scratch registers and restarts the
// board. Very early in the next start-up, before shred OS sets up anything,
// doomboot.c sees the marker and jumps into the Doom image, which then starts
// as if it had booted normally. Quitting Doom restarts the board, the marker
// is gone, and shred OS starts as usual.
//
// shred OS must stay below 0x10200000 (2 MB); it is about 0.5 MB today.

#include <stdbool.h>
#include <stdint.h>

#define DOOM_IMAGE_BASE     0x10200000u
#define DOOM_WAD_BASE       0x10300000u

bool doom_installed(void);          // a valid Doom image and WAD are in flash

// Console: 'doom', 'doom info'. Returns true if the line was handled.
bool doomboot_handle(const char *line);

#endif // DOOMBOOT_H
