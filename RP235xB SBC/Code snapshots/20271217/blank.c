// Screen blanking: after some minutes with no key and no mouse on the HDMI
// screen, the picture goes black; a key, a mouse move or a click brings it
// back. The key that wakes it isn't typed, so it can't answer a question by
// accident. Keys from the USB serial port or the network don't count (they
// aren't at this screen).
//
// Not while a program has the screen (a game, a demo): those are watched
// with a gamepad as often as a keyboard. Blank means a black picture: the
// HDMI signal (and HDMI sound) carry on, so the monitor doesn't go hunting
// for an input.
//
// How long is kept in the EEPROM at 0x0E20 (8 bytes: "SC", version 1,
// minutes, spare, check), not on the SD card. 'blank' at the console, or
// Settings > General.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "blank.h"
#include "eeprom.h"
#include "keyboard.h"
#include "mouse.h"
#include "video.h"
#include "vterm.h"

#define BLANK_EEPROM_ADDR   0x0E20
#define POLL_MS             200

static bool loaded, blanked;
static uint8_t minutes;
static uint64_t last_us;
static uint32_t kb_seen, ms_seen;
static absolute_time_t poll_at;

static uint8_t check(const uint8_t *r) { uint8_t c = 0x3C; for (int i = 0; i < 7; i++) c ^= r[i]; return c; }

static void load(void) {
    if (loaded) return;
    loaded = true;
    uint8_t r[8];
    if (eeprom_present() && eeprom_read(BLANK_EEPROM_ADDR, r, sizeof r) && r[0] == 'S' && r[1] == 'C' && r[2] == 1 &&
        r[7] == check(r))
        minutes = r[3];
}

static bool save(void) {
    uint8_t r[8] = { 'S', 'C', 1, minutes, 0, 0, 0, 0 }, back[8];
    r[7] = check(r);
    return eeprom_present() && eeprom_write(BLANK_EEPROM_ADDR, r, sizeof r) &&
           eeprom_read(BLANK_EEPROM_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
}

int  blank_minutes(void) { load(); return minutes; }
bool blank_active(void) { return blanked; }

bool blank_set_minutes(int m) {
    load();
    if (m < 0) m = 0;
    if (m > 240) m = 240;
    minutes = (uint8_t)m;
    last_us = time_us_64();                             // (counts from now)
    return save();
}

static void go_blank(void) {
    blanked = true;
    keyboard_set_asleep(true);
    vterm_pause();                                      // the console and shredx stand aside (as for a program)
    video_clear(0);
}

static void wake(void) {
    if (!blanked) return;
    blanked = false;
    keyboard_set_asleep(false);
    vterm_resume();                                     // the console redraws; shredx draws everything again
}

void blank_now(void) {
    if (!blanked && video_running()) { kb_seen = keyboard_activity(); ms_seen = mouse_activity(); go_blank(); }
}

void blank_task(void) {
    if (!time_reached(poll_at)) return;
    poll_at = make_timeout_time_ms(POLL_MS);
    load();
    uint64_t now = time_us_64();
    if (!last_us) last_us = now;
    uint32_t k = keyboard_activity(), m = mouse_activity();
    if (k != kb_seen || m != ms_seen) {                 // someone's here
        kb_seen = k;
        ms_seen = m;
        last_us = now;
        wake();
        return;
    }
    if (blanked || !minutes || !video_running()) return;
    if (vterm_paused()) { last_us = now; return; }      // a program has the screen
    if (now - last_us >= (uint64_t)minutes * 60000000ull) go_blank();
}

// 'blank' / 'blank MIN' / 'blank now'
bool blank_handle(const char *line) {
    if (strncmp(line, "blank", 5) != 0 || (line[5] && line[5] != ' ')) return false;
    const char *a = line + 5;
    while (*a == ' ') a++;
    if (!*a) {
        int mn = blank_minutes();
        if (mn) printf("The screen goes blank after %d minute%s with no key or mouse.\n", mn, mn == 1 ? "" : "s");
        else printf("Screen blanking is off.\n");
        printf("('blank MIN' sets it, 0 for never; 'blank now'.)\n");
        return true;
    }
    if (!strcmp(a, "now")) {
        printf("Blank: press a key or move the mouse to bring it back.\n");
        blank_now();
        return true;
    }
    char *end;
    long mn = strtol(a, &end, 10);
    if (end == a || *end || mn < 0 || mn > 240) { printf("Use: blank MIN (0-240, 0 = never), or blank now\n"); return true; }
    if (!blank_set_minutes((int)mn)) printf("Changed until a restart (the EEPROM didn't take it).\n");
    else if (mn) printf("The screen goes blank after %ld minute%s with no key or mouse.\n", mn, mn == 1 ? "" : "s");
    else printf("Screen blanking off.\n");
    return true;
}
