// Screen blanking: after some minutes with no key and no mouse on the HDMI
// screen, the picture goes black; a key, a mouse move or a click brings it
// back. The key that wakes it isn't typed, so it can't answer a question by
// accident. Keys from the USB serial port or the network don't count (they
// aren't at this screen).
//
// Not while a program has the screen (a game, a demo): those are watched
// with a gamepad as often as a keyboard.
//
// Two ways to blank ('blank sleep on|off'):
//   off (the default): a black picture. The HDMI signal carries on, so the
//       monitor stays on its input and the picture is back at once.
//   on: the HDMI signal stops too (video_signal), so the monitor sees no
//       input and goes to sleep after its own delay. A key or the mouse turns
//       the signal back on; the monitor takes a second or two to wake. Not
//       while HDMI sound is playing (that rides in the signal): the picture
//       just goes black.
//
// Remote control (remote.c) reads the frame buffer, not the HDMI signal, so
// it works with the signal off and the monitor asleep. Taking control, or
// keys and the mouse from the browser, bring the picture back for it but
// leave the signal off; only a key or the mouse at the board turns the signal
// back on, so a remote session doesn't wake the monitor.
//
// Kept in the EEPROM at 0x0E20 (8 bytes: "SC", version 1, minutes, flags
// (bit 0: sleep), spare, check), not on the SD card. 'blank' at the console,
// or Settings > General.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "blank.h"
#include "eeprom.h"
#include "keyboard.h"
#include "remote.h"
#include "mouse.h"
#include "video.h"
#include "vterm.h"

#define BLANK_EEPROM_ADDR   0x0E20
#define POLL_MS             200

static bool loaded, blanked, rm_active;
static uint8_t minutes, flags;                  // flags bit 0: turn the signal off too
#define FLAG_SLEEP 0x01
static uint64_t last_us;
static uint32_t kb_seen, ms_seen, rm_seen;
static absolute_time_t poll_at;

static uint8_t check(const uint8_t *r) { uint8_t c = 0x3C; for (int i = 0; i < 7; i++) c ^= r[i]; return c; }

static void load(void) {
    if (loaded) return;
    loaded = true;
    uint8_t r[8];
    if (eeprom_present() && eeprom_read(BLANK_EEPROM_ADDR, r, sizeof r) && r[0] == 'S' && r[1] == 'C' && r[2] == 1 &&
        r[7] == check(r)) {
        minutes = r[3];
        flags = r[4];
    }
}

static bool save(void) {
    uint8_t r[8] = { 'S', 'C', 1, minutes, flags, 0, 0, 0 }, back[8];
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

bool blank_sleep(void) { load(); return (flags & FLAG_SLEEP) != 0; }
bool blank_set_sleep(bool on) {
    load();
    flags = on ? (flags | FLAG_SLEEP) : (flags & ~FLAG_SLEEP);
    return save();
}

static void go_blank(void) {
    blanked = true;
    keyboard_set_asleep(true);
    vterm_pause();                                      // the console and shredx stand aside (as for a program)
    video_clear(0);
    if (flags & FLAG_SLEEP) video_signal(false);        // (refused while HDMI sound plays: then just black)
}

// The picture back (the signal is separate: see wake())
static void unblank(void) {
    if (!blanked) return;
    blanked = false;
    keyboard_set_asleep(false);
    vterm_resume();                                     // the console redraws; shredx draws everything again
}

// Someone at the board: the picture, and the signal if it was off (the
// monitor takes a moment)
static void wake(void) {
    unblank();
    video_signal(true);
}

void blank_now(void) {
    if (!blanked && video_running()) {
        kb_seen = keyboard_activity();
        ms_seen = mouse_activity();
        rm_seen = remote_input_count();
        go_blank();
    }
}

void blank_task(void) {
    if (!time_reached(poll_at)) return;
    poll_at = make_timeout_time_ms(POLL_MS);
    load();
    uint64_t now = time_us_64();
    if (!last_us) last_us = now;
    uint32_t k = keyboard_activity(), m = mouse_activity(), r = remote_input_count();
    if (k != kb_seen || m != ms_seen) {                 // someone's here, or using remote control
        bool from_remote = (r != rm_seen);
        kb_seen = k;
        ms_seen = m;
        rm_seen = r;
        last_us = now;
        if (from_remote) unblank();                     // the picture for the browser; the monitor sleeps on
        else wake();
        return;
    }
    rm_seen = r;
    bool ra = remote_active();
    bool taken = ra && !rm_active;                      // control taken just now
    rm_active = ra;
    if (blanked && taken) {                             // show the browser the picture
        last_us = now;
        unblank();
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
        if (!video_signal_on()) printf("The HDMI signal is off now.\n");
        printf(blank_sleep() ? "Blank turns the HDMI signal off, so the monitor can sleep.\n"
                             : "Blank is a black picture; the HDMI signal stays on.\n");
        printf("('blank MIN' sets it, 0 for never; 'blank sleep on|off'; 'blank now'.)\n");
        return true;
    }
    if (!strncmp(a, "sleep", 5) && (a[5] == ' ' || !a[5])) {
        const char *v = a + 5;
        while (*v == ' ') v++;
        if (!*v) { printf("Monitor sleep is %s.\n", blank_sleep() ? "on" : "off"); return true; }
        bool on = !strcmp(v, "on");
        if (!on && strcmp(v, "off")) { printf("Use: blank sleep on|off\n"); return true; }
        if (!blank_set_sleep(on)) printf("Changed until a restart (the EEPROM didn't take it).\n");
        else if (on) printf("Blank now turns the HDMI signal off too, so the monitor can go to sleep.\n"
                            "A key or the mouse turns it back on; the monitor takes a second or two.\n");
        else printf("Blank is a black picture again; the HDMI signal stays on.\n");
        return true;
    }
    if (!strcmp(a, "now")) {
        printf("Blank: press a key or move the mouse to bring it back.\n");
        blank_now();
        return true;
    }
    char *end;
    long mn = strtol(a, &end, 10);
    if (end == a || *end || mn < 0 || mn > 240) { printf("Use: blank MIN (0-240, 0 = never), blank sleep on|off, or blank now\n"); return true; }
    if (!blank_set_minutes((int)mn)) printf("Changed until a restart (the EEPROM didn't take it).\n");
    else if (mn) printf("The screen goes blank after %ld minute%s with no key or mouse.\n", mn, mn == 1 ? "" : "s");
    else printf("Screen blanking off.\n");
    return true;
}
