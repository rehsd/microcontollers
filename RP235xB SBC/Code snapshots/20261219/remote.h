#ifndef REMOTE_H
#define REMOTE_H

// Remote control of the HDMI console from the web page (Screen tab): the
// browser's keys and mouse act as a keyboard and mouse plugged into the
// board, and the picture comes back as the 16x16 tiles that changed.
//
// - Off until allowed: 'web remote on' (kept in the EEPROM, not on the card).
// - HTTPS only (httpd.c refuses it over plain HTTP), behind the web password.
// - One controller at a time; another browser can take over.
// - Taking control, letting go, a session that goes quiet, and refused
//   attempts are announced on the consoles and kept in the security log.
//   While someone has control, shredx's taskbar shows a red REMOTE mark.
// - Keys go in as USB keyboard reports (keyboard.c merges them with a real
//   keyboard's), so the console, shredx and programs all see ordinary keys;
//   the mouse moves to where the browser points (mouse.c).

#include <stdbool.h>
#include <stdint.h>

#define REMOTE_EEPROM_ADDR  0x0E18      // 8 bytes: "RC", 1, flags, check (the screen-blank record is at 0x0E20)
#define REMOTE_IDLE_MS      10000       // a session that asks for nothing for this long ends
#define REMOTE_REPLY_MAX    32768       // the most picture one reply carries (the rest follows at once)

enum { REMOTE_OK, REMOTE_OFF, REMOTE_BUSY, REMOTE_NOMEM };

bool remote_allowed(void);              // 'web remote on'
bool remote_set_allowed(bool on);       // kept in the EEPROM; false if it didn't take it
bool remote_active(void);               // someone has control now
bool remote_holder(uint8_t ip[4]);      // ... from where
uint32_t remote_input_count(void);     // changes with each batch of keys or pointer moves (blank.c)

// httpd.c (core 0). The token identifies the session in later requests.
int  remote_open(const uint8_t ip[4], bool take, uint32_t *token, uint8_t holder[4]);
void remote_close(uint32_t token);
void remote_end_all(const char *why);   // the web server stops, or remote control is turned off
// Events, separated by '.': dHH / uHH key down / up (HID usage, hex),
// mX,Y,B pointer at X,Y (0-639, 0-479) with buttons B, wX,Y,N wheel N steps,
// r everything let go. Returns the events taken, or -1 (no such session).
int  remote_input(uint32_t token, const char *events);
// The picture since frame 'have' (0 or an old one: all of it). Returns the
// reply (see remote.c), its length in *len; NULL: no such session (*len 0)
// or no picture (*len -1).
const uint8_t *remote_screen(uint32_t token, uint32_t have, int *len);

// Pasting from the browser's clipboard: the text comes in pieces (first:
// start again; last: it's all here), at most REMOTE_PASTE_MAX bytes, ASCII
// (the page turns the rest to it). Then on the shredx desktop it goes on
// shredx's clipboard and Ctrl+V is pressed in the active window; at the
// console, or in shredx's Terminal, it's typed in (a line break is Enter).
// Returns the bytes so far, or -1 (no such session), -2 (too much).
#define REMOTE_PASTE_MAX    16384
int  remote_paste(uint32_t token, const char *piece, bool first, bool last);
// shredx's clipboard for the remote to copy: bytes (0 if empty or not on the
// desktop, -1 if the token is wrong); *ver its version, *cut if it was longer
int  remote_clip(uint32_t token, char *out, int max, uint32_t *ver, bool *cut);

void remote_task(void);                 // main loop: sessions that went quiet, pasted text to type
bool remote_command(const char *arg);   // 'web remote ...' (after "remote")

#endif // REMOTE_H
