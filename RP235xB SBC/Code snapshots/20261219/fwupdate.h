#ifndef FWUPDATE_H
#define FWUPDATE_H

// Installing a new shred OS from a .uf2 file (the same rp235x.uf2 the build
// makes), from the console ('update'), the web page (httpd.c) or shredx's
// Firmware Update (gui_fwupdate.c). The file is checked and read into PSRAM;
// installing leaves it there for the bootloader (bootloader/boot.c) and
// restarts. See fwrec.h for how the bootloader goes about it, and flashmap.h
// for where everything is.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "fwrec.h"

typedef struct {
    uint32_t size, crc;             // the shred OS image (from OS_BASE)
    char     label[64];             // "v0.22 built Dec 19 2026 16:40:00"
    bool     has_bootloader;        // the file carries a bootloader too...
    bool     bootloader_same;       // ... the same as the one installed (the update leaves it as it is)
    uint32_t blocks;                // UF2 blocks in the file
} fw_info_t;

// Check a .uf2 file (on the SD card or a thumb drive) and read its shred OS
// into PSRAM, ready to install. False: err says what's wrong, and nothing is kept.
bool fwu_load_file(const char *path, fw_info_t *info, char *err, size_t n);
bool fwu_loaded(fw_info_t *info);               // a checked image is waiting in PSRAM
void fwu_discard(void);                         // forget it (PSRAM back; stops a restart counting down)
bool fwu_restart_pending(void);                 // a restart is counting down (10 s)

// Whether an install may go ahead now; why not, if not
bool fwu_can_install(char *why, size_t n);

// Install the loaded image: the board restarts at once (now) or in a moment
// (later: after a web reply has gone). False (with why) if it can't.
bool fwu_install(int source, bool later, char *why, size_t n);

// Put the rollback copy back (the board restarts). False (with why) if there isn't one.
bool fwu_rollback(bool later, char *why, size_t n);

// This shred OS's own description ("v0.22 built ..."), and the rollback copy's (or "")
const char *fwu_running_label(void);
bool        fwu_rollback_label(char *out, size_t n);

// The update record, as words ("confirmed", "trying, start 1 of 3"...)
const char *fwu_state_text(void);
int         fwu_status_json(char *out, int n);

// Main loop: a new version checks in after it has run well for a while; a
// requested restart happens
void fwu_poll(void);

// Console: 'update ...'. True if the line was handled.
bool fwupdate_handle(const char *line);

#endif
