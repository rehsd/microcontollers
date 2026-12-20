#ifndef NESBOOT_H
#define NESBOOT_H

// Launching the NES emulator (pico-infonesPlus, built for the shred board),
// which lives in flash as its own firmware image:
//   0x10600000  NES emulator (4 MB slot, up to 0x10A00000; flashmap.h has the rest)
//
// 'nes' restarts the board into the emulator. Its menu lists the ROMs in \NES
// on the SD card (the card's root if there's no \NES folder); games are copied
// into PSRAM to play. The emulator's "Return to boot loader" option comes back
// to shred OS.
//
// The handshake is the one the emulator uses with its own loader (emuLoader),
// in watchdog scratch registers that survive a watchdog restart:
//   scratch[6] = 0xB007ED01  set by 'nes': "started by a loader". While it's
//                            set, every restart goes back into the emulator
//                            (it restarts itself, e.g. to start a game).
//   scratch[7] = 0xB007BACE  set by the emulator's "Return to boot loader":
//                            both are cleared and shred OS starts.
// A reset or power cycle clears them too.

#include <stdbool.h>

#include "flashmap.h"                   // NES_IMAGE_BASE, NES_IMAGE_END

bool nes_installed(void);           // a valid emulator image is in flash

// Console: 'nes', 'nes info'. Returns true if the line was handled.
bool nesboot_handle(const char *line);

#endif // NESBOOT_H
