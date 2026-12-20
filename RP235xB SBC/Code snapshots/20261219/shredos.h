#ifndef SHREDOS_H
#define SHREDOS_H

// shred OS programs: the interface between shred OS and a program loaded from
// the SD card ('run NAME'). This one header is used on both sides: shred OS
// includes it to build the table, and a program includes it to call through
// it. Keep the copy in the program kit (sdk/shredos.h) identical.
//
// A program is linked at SHRED_APP_BASE in PSRAM, and its first 32 bytes are
// shred_app_header_t. From kit 10.14 (shred OS v0.21, version 13) the file is
// the linked ELF file with its relocations kept: shred OS puts the program
// wherever there's room in PSRAM (a block of region_size bytes, at a 64 KB
// step), moves its addresses there, clears its zero-initialized variables,
// gives it a stack of its own (in PSRAM too), and calls the entry point with
// a pointer to the table below. Several programs can run at once, taking
// turns: one runs until it waits (win_event, getkey, sleep_ms, yield), then
// shred OS and the others get theirs. A program that computes for a long time
// should call yield() now and then. (Older programs, flat files made by kit
// 10.13 and before, still run, but only at SHRED_APP_BASE itself: one at a time.)
//
// Rules for the table: entries are only ever added at the end, and
// SHRED_API_VERSION goes up by one each time. A program records the version
// it was built with; shred OS refuses a program that needs a newer table than
// it has. Older programs keep working.

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SHRED_APP_MAGIC     0x44524853u     // "SHRD"
#define SHRED_APP_BASE      0x11400000u     // where programs are linked (PSRAM, through the XIP cache)
#define SHRED_APP_REGION    0x00100000u     // 1 MB: code, data, variables and malloc() space, unless a program asks otherwise
#define SHRED_APP_STACK     16384u          // default stack, bytes (in PSRAM; at least this much)
#define SHRED_APP_STACK_MAX 65536u
#define SHRED_API_VERSION   17              // 2: graphics, held keys, NES pads, sound; 3: streamed sound;
                                            // 4: program_path; 5: jobs on core 1; 6: clock, folders; 7: mouse;
                                            // 8: shredx windows; 9: internet radio, open_file, volume
                                            // 10: 16-bit sound stream (stream_write16)
                                            // 11: the web (HTTP and HTTPS), pictures from files
                                            // 12: web requests with a stored key (the AI program)
                                            // 13: programs load anywhere (ELF with relocations), several at once
                                            // 14: the heartbeat LED (led)
                                            // 15: web requests with extra headers, reply headers (cookies, caching)
                                            // 16: the OLED (oled)
                                            // 17: the board's readings (board_info), file details (fs_stat, fs_attrib)

// First 32 bytes of the program file (built by the kit's crt0.c and app.ld)
typedef struct {
    uint32_t magic;         // SHRED_APP_MAGIC
    uint32_t api_version;   // SHRED_API_VERSION the program was built with
    uint32_t load_addr;     // SHRED_APP_BASE
    uint32_t image_size;    // bytes to load: header + code + initialized data
    uint32_t bss_size;      // bytes to clear after the image
    uint32_t region_size;   // memory the program was linked for (SHRED_APP_REGION)
    uint32_t entry;         // address of the entry point (Thumb: bit 0 set)
    uint32_t stack_size;    // stack wanted, bytes (0 = SHRED_APP_STACK)
} shred_app_header_t;

// File open modes for fs_open()
#define SHRED_O_READ        1       // existing file, for reading
#define SHRED_O_WRITE       2       // create or replace, for writing
#define SHRED_O_APPEND      3       // create or add to the end
#define SHRED_O_UPDATE      4       // existing file, reading and writing

// ---- Version 2: graphics, held keys, pads, sound ----

// The screen, from gfx_begin(): one byte per pixel, RRRGGGBB (SHRED_RGB below),
// row after row from the top. The pixel at (x, y) is pixels[y * stride + x].
// Whatever is written shows on the next frame; there is no second buffer.
typedef struct {
    uint8_t *pixels;
    uint16_t width, height;     // 640 x 480
    uint16_t stride;            // bytes from one row to the next
    uint16_t format;            // SHRED_GFX_RGB332
} shred_gfx_t;
#define SHRED_GFX_RGB332    1
#define SHRED_RGB(r, g, b)  ((uint8_t)(((r) & 0xE0) | (((g) & 0xE0) >> 3) | ((b) >> 6)))

// Keys for kbd_held(): USB HID usage codes (the letter A is 4, B is 5, ...)
#define SHRED_KEY_A         0x04    // letters: SHRED_KEY_A + (letter - 'a')
#define SHRED_KEY_1         0x1E    // digits 1-9: SHRED_KEY_1 + (digit - 1); 0 is SHRED_KEY_0
#define SHRED_KEY_0         0x27
#define SHRED_KEY_ENTER     0x28
#define SHRED_KEY_ESC       0x29
#define SHRED_KEY_BACKSPACE 0x2A
#define SHRED_KEY_TAB       0x2B
#define SHRED_KEY_SPACE     0x2C
#define SHRED_KEY_RIGHT     0x4F
#define SHRED_KEY_LEFT      0x50
#define SHRED_KEY_DOWN      0x51
#define SHRED_KEY_UP        0x52
// kbd_modifiers() bits
#define SHRED_MOD_CTRL      0x11    // either Ctrl key
#define SHRED_MOD_SHIFT     0x22
#define SHRED_MOD_ALT       0x44

// pad_read() bits: controller 1 in bits 0-7, controller 2 in bits 8-15
#define SHRED_PAD_A         0x01
#define SHRED_PAD_B         0x02
#define SHRED_PAD_SELECT    0x04
#define SHRED_PAD_START     0x08
#define SHRED_PAD_UP        0x10
#define SHRED_PAD_DOWN      0x20
#define SHRED_PAD_LEFT      0x40
#define SHRED_PAD_RIGHT     0x80
#define SHRED_PAD1_PRESENT  0x10000     // a controller answered on port 1
#define SHRED_PAD2_PRESENT  0x20000

// ---- Version 6: the clock ----
typedef struct {
    uint16_t year;              // 2026
    uint8_t  month, day;        // 1-12, 1-31
    uint8_t  hour, minute, second;
    uint8_t  weekday;           // 0 = Sunday
} shred_datetime_t;

// One entry of a folder, from fs_dir()
typedef struct {
    char     name[64];          // long names are cut short
    uint32_t size;
    bool     is_dir;
} shred_dirent_t;

// The USB mouse (version 7): one event, or the state now. x and y are the
// pointer, kept inside the range set by mouse_range() (from 0; 640x480, the
// HDMI picture, unless changed). dx and dy are the mouse's own movement
// counts, before the speed setting ('mouse speed') and the range: use them
// for "mouse look" in a game. wheel: steps, positive = rolled away from you.
#define SHRED_MOUSE_LEFT    0x01
#define SHRED_MOUSE_RIGHT   0x02
#define SHRED_MOUSE_MIDDLE  0x04
#define SHRED_MOUSE_BACK    0x08    // the side buttons
#define SHRED_MOUSE_FORWARD 0x10
typedef struct {
    int16_t  x, y;              // where the pointer is (after this event)
    int16_t  dx, dy;            // movement in this event
    int8_t   wheel;             // wheel steps in this event
    uint8_t  buttons;           // held (after this event): SHRED_MOUSE_*
    uint8_t  pressed;           // went down in this event
    uint8_t  released;          // came up in this event
} shred_mouse_t;

// ---- Version 8: windows on the shredx desktop ----
// Window flags for win_open()
#define SHRED_WIN_RESIZE    0x01    // edges can be dragged (a SHRED_WEV_RESIZE follows)
#define SHRED_WIN_MAXIMIZE  0x02    // has the maximize button
#define SHRED_WIN_MINIMIZE  0x04    // has the minimize button
#define SHRED_WIN_NORMAL    0x07

// What win_event() returns
enum {
    SHRED_WEV_NONE,
    SHRED_WEV_MOUSE_DOWN,   // x, y (inside the window), button, buttons, dbl
    SHRED_WEV_MOUSE_UP,     // x, y, button, buttons
    SHRED_WEV_MOUSE_MOVE,   // x, y, buttons (only while over the window or a button is held)
    SHRED_WEV_WHEEL,        // x, y, wheel (+ rolled away from you)
    SHRED_WEV_KEY,          // key (HID usage, SHRED_KEY_*), mods (SHRED_MOD_*), ch (the character, or 0)
    SHRED_WEV_FOCUS,        // the window became the active one
    SHRED_WEV_BLUR,         // ... and stopped being it
    SHRED_WEV_CLOSE,        // the close button or Alt+F4; nothing closes until the program
                            // calls win_close() (or ends). Also sent if shredx itself stops:
                            // then the window is already gone.
    SHRED_WEV_RESIZE,       // new inside size x by y: get the surface again and redraw it all
    SHRED_WEV_MENU,         // a win_menu() choice: item (from 0), or -1 if closed without one
};

typedef struct {
    uint8_t  type;          // SHRED_WEV_*
    uint8_t  button;        // the button that changed (SHRED_MOUSE_*)
    uint8_t  buttons;       // the buttons held
    uint8_t  key, mods;
    char     ch;
    bool     dbl;           // a double click
    int8_t   wheel;
    int16_t  x, y;
    int16_t  item;
    int16_t  win;           // which of the program's windows
} shred_wevent_t;

// Fonts for draw_text()
#define SHRED_FONT_UI       0       // DejaVu Sans 11 px: what shredx's own windows use
#define SHRED_FONT_BOLD     1
#define SHRED_FONT_MONO     2       // Spleen 6x12
// Larger ones (shred OS v0.20 from December 17; before that they draw as
// SHRED_FONT_UI, so font_height() tells): DejaVu Sans, Bold and Mono
#define SHRED_FONT_UI14     3
#define SHRED_FONT_BOLD14   4
#define SHRED_FONT_MONO14   5
#define SHRED_FONT_UI17     6
#define SHRED_FONT_BOLD17   7
#define SHRED_FONT_MONO17   8
#define SHRED_FONT_UI20     9
#define SHRED_FONT_BOLD20   10
#define SHRED_FONT_MONO20   11

// draw_button() looks
#define SHRED_BTN_PRESSED   0x01
#define SHRED_BTN_HOT       0x02    // the pointer is over it
#define SHRED_BTN_DISABLED  0x04
#define SHRED_BTN_PRIMARY   0x08    // the blue default button

// shredx's colors, for a program that wants to match
#define SHRED_C_FACE        SHRED_RGB(219, 219, 255)
#define SHRED_C_ACCENT      SHRED_RGB(0, 73, 170)
#define SHRED_C_SELECT      SHRED_RGB(146, 182, 255)
#define SHRED_C_TEXT_DIM    SHRED_RGB(109, 109, 85)
#define SHRED_C_FRAME       SHRED_RGB(36, 73, 85)

// ---- Version 9: internet radio ----
enum { SHRED_RADIO_OFF, SHRED_RADIO_CONNECTING, SHRED_RADIO_BUFFERING, SHRED_RADIO_PLAYING, SHRED_RADIO_ERROR };
typedef struct {
    uint8_t  state;                 // SHRED_RADIO_*
    uint8_t  buffer_pct;            // of the network buffer (8 s at 128 kbps)
    uint8_t  channels;
    uint8_t  buffered_s;            // seconds of sound waiting
    uint16_t kbps;
    uint32_t hz;
    uint32_t seconds;               // played so far
    uint32_t title_changes;         // goes up each time 'title' changes
    uint32_t rebuffers;             // times it ran dry and waited for more
    char     station[64];           // the station's own name (icy-name)
    char     genre[48];
    char     title[128];            // now playing, as the station says it
    char     error[80];             // why it stopped (SHRED_RADIO_ERROR)
    char     url[200];
} shred_radio_t;

// What board_info() fills in (version 17)
typedef struct {
    float    temp_c;            // the RP2350's own temperature sensor, degrees C
    float    v5v0, v3v3;        // the supplies, volts (0 if rails_ok is false)
    float    vbus, v1v1;        // USB's 5 V and the core's 1.1 V
    bool     rails_ok;          // false: the ADS1115 didn't answer
    uint8_t  chip_id[8];        // the chip's unique ID (from its OTP)
    uint32_t chip_info;         // the chip's CHIP_ID register: manufacturer, part, revision
} shred_board_info_t;

// A file's details, from fs_stat() (version 17)
#define SHRED_ATTR_READONLY 0x01
#define SHRED_ATTR_HIDDEN   0x02
#define SHRED_ATTR_SYSTEM   0x04
#define SHRED_ATTR_DIR      0x10
#define SHRED_ATTR_ARCHIVE  0x20
typedef struct {
    uint32_t size;
    uint8_t  attrib;            // SHRED_ATTR_*
    shred_datetime_t when;      // last changed (weekday is 0)
} shred_stat_t;

// ---- Version 11: the web ----
enum {
    SHRED_WEB_IDLE, SHRED_WEB_RESOLVE, SHRED_WEB_CONNECT, SHRED_WEB_TLS, SHRED_WEB_SEND, SHRED_WEB_HEAD,
    SHRED_WEB_BODY,                 // the headers are in (status, type, length): web_read() the rest
    SHRED_WEB_DONE,                 // all of it read
    SHRED_WEB_ERROR,                // error says why
    SHRED_WEB_CERT,                 // HTTPS: the certificate didn't check out (error, cert_why); try again with SHRED_WEB_INSECURE?
};
#define SHRED_WEB_INSECURE  1       // web_start: go on even if the certificate doesn't check out

// ---- Version 12: key_state() ----
enum { SHRED_APIKEY_NONE, SHRED_APIKEY_LOCKED, SHRED_APIKEY_READY };
typedef struct {
    int      state;                 // SHRED_WEB_*
    int      status;                // HTTP status (200, 301, 404...)
    int64_t  length;                // Content-Length, -1 if not said
    uint32_t received;              // body bytes read so far
    bool     https;
    uint32_t cert_flags;            // what failed in the certificate check (0: it checked out)
    char     content_type[64];
    char     location[512];         // a redirect's target, as the server gave it (maybe relative)
    char     tls_info[72];          // "TLS 1.2, TLS-ECDHE-RSA-WITH-..." once connected
    char     cert_why[200];
    char     error[200];
} shred_web_status_t;

typedef struct shred_api {
    uint32_t version;       // SHRED_API_VERSION of this shred OS
    uint32_t size;          // sizeof(shred_api_t) in this shred OS

    // ---- Console (output follows 'run NAME > FILE' like any command) ----
    int  (*printf)(const char *fmt, ...);
    int  (*vprintf)(const char *fmt, va_list args);
    int  (*putchar)(int c);
    int  (*puts)(const char *s);                // adds a newline, like C's puts
    int  (*getkey)(int timeout_ms);             // next key, -1 if none in time (timeout -1: wait)
    bool (*key_pressed)(void);                  // a key is waiting (it is discarded): "any key stops"
    void (*exit)(int code);                     // end the program now; does not return

    // ---- Time ----
    uint64_t (*time_us)(void);                  // microseconds since start-up
    void     (*sleep_ms)(uint32_t ms);          // waits; music, network, etc. keep running

    // ---- Files on the SD card (paths as at the prompt) ----
    // Handles are small numbers >= 0. Errors are negative. Files left open are
    // closed when the program ends.
    int      (*fs_open)(const char *path, int mode);                // SHRED_O_*
    int      (*fs_read)(int handle, void *buf, uint32_t bytes);     // bytes read (0 at the end)
    int      (*fs_write)(int handle, const void *buf, uint32_t bytes);  // bytes written
    int      (*fs_seek)(int handle, uint32_t position);             // 0 = OK
    uint32_t (*fs_tell)(int handle);
    uint32_t (*fs_size)(int handle);
    int      (*fs_close)(int handle);
    int      (*fs_remove)(const char *path);                        // 0 = OK

    // ---- GPIO (only GPIO35 and GPIO37 are unused on the board) ----
    void (*gpio_init)(unsigned pin);
    void (*gpio_set_dir)(unsigned pin, bool out);
    void (*gpio_put)(unsigned pin, bool value);
    bool (*gpio_get)(unsigned pin);

    // ---- MCP23S17 port expander (SPI0 slot 6) and its 7-segment display ----
    void    (*mcp23s17_write)(uint8_t addr, uint8_t reg, uint8_t value);
    uint8_t (*mcp23s17_read)(uint8_t addr, uint8_t reg);
    void    (*seg7_show_dec)(unsigned value);   // 0-99
    void    (*seg7_show_hex)(unsigned value);   // 0x00-0xFF
    void    (*seg7_raw)(uint8_t left, uint8_t right);   // segment bits, bit 0 = A ... bit 7 = DP

    // ======== Version 2 ========

    // ---- Graphics (the HDMI screen) ----
    // gfx_begin() hands the screen to the program: the console stops drawing
    // on it (text printed meanwhile still reaches Tera Term and telnet, and
    // shows on HDMI afterwards), and USB keyboard keys stop being typed into
    // the console, so read them with kbd_held(). False if there is no video.
    // gfx_end() gives the screen back and redraws the console; it also
    // happens by itself when the program ends.
    bool     (*gfx_begin)(shred_gfx_t *screen);
    void     (*gfx_end)(void);
    uint32_t (*gfx_frames)(void);               // frames sent to the monitor so far (60 a second)

    // ---- Keys held down, for games ----
    bool     (*kbd_held)(uint8_t key);          // USB keyboard: is this key down right now (SHRED_KEY_*)
    uint8_t  (*kbd_modifiers)(void);            // Ctrl/Shift/Alt down right now (SHRED_MOD_*)
    uint32_t (*pad_read)(void);                 // both NES controllers (SHRED_PAD_*); takes about 0.1 ms

    // ---- Keeping the rest of shred OS running ----
    // A program that doesn't call sleep_ms() should call this about once a
    // frame: it runs the network, music, the LCD and the other background jobs.
    void     (*yield)(void);

    // ---- Sound effects (the WM8960: headphones and speaker) ----
    // Plays 'count' unsigned 8-bit mono samples at 'rate_hz', volume 0-255.
    // Up to 4 play at once, mixed; a 5th replaces the one that is furthest
    // along. The samples must stay where they are until the sound ends.
    // Returns false if nothing can play: no codec, or music is playing.
    bool     (*sound_play)(const uint8_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume);
    void     (*sound_stop)(void);               // stop them all

    // ======== Version 3 ========

    // ---- Streamed sound (music made as the program runs) ----
    // One stream of unsigned 8-bit mono samples, played back to back and
    // mixed with the sound effects. shred OS keeps about half a second
    // (4096 samples); top it up every frame:
    //     n = stream_room();  make n samples;  stream_write(samples, n, 8000, volume);
    // stream_write() copies the samples and returns how many it took. If the
    // program falls behind, the stream goes quiet until more arrives. The rate
    // and volume given with the newest samples apply to the whole stream.
    // Returns 0 if nothing can play (no codec, or a song is playing).
    uint32_t (*stream_room)(void);
    uint32_t (*stream_write)(const uint8_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume);
    void     (*stream_stop)(void);              // drop what is waiting; sound_stop() does this too

    // ======== Version 4 ========

    // The running program's own file, as a full path from the top of the card
    // ("/BIN/GAMES/snake.bin"), however it was started. Use it to keep a
    // program's files beside it (the kit's shred_beside() does that).
    const char *(*program_path)(void);

    // ======== Version 5 ========

    // ---- The second processor core ----
    // core1_start() has core 1 call fn(arg) while the program carries on, and
    // returns at once. core1_busy() is true until fn has returned. One job at
    // a time: start the next after the last has finished.
    //   * fn must not use anything in this table (shred OS isn't built to be
    //     called from both cores) and must not share data with the main
    //     program while it runs: hand it its work, wait, then read the result.
    //   * fn gets its own stack of 12 KB.
    //   * Keep jobs short (tens of ms): core 1 also reads the USB keyboard,
    //     and does that between jobs.
    // Returns false if core 1 can't take the job now (it is playing a buzzer
    // tune, say); then call fn(arg) yourself.
    bool     (*core1_start)(void (*fn)(void *arg), void *arg);
    bool     (*core1_busy)(void);

    // ======== Version 6 ========

    // ---- The real-time clock (DS3231): local time, as 'date' shows it ----
    // False if there is no clock, or it has lost the time (its battery ran out).
    bool     (*datetime)(shred_datetime_t *now);

    // ---- More on files and folders (0 = OK, negative = error) ----
    int      (*fs_rename)(const char *from, const char *to);   // also moves between folders
    int      (*fs_mkdir)(const char *path);
    int      (*fs_rmdir)(const char *path);                     // the folder must be empty
    // The n-th entry (from 0) of a folder that matches a pattern with * and ?
    // ("\GAMES\*.BAS"; a folder alone lists everything in it). 1 = found,
    // 0 = no more, negative = error (no such folder).
    int      (*fs_dir)(const char *pattern, int n, shred_dirent_t *entry);

    // ======== Version 7 ========

    // ---- The USB mouse ----
    // What the mouse does queues up (64 events, emptied when the program
    // starts), so a click shorter than the program's loop isn't missed: read
    // them all each time round,
    //     shred_mouse_t ev;  while (api->mouse_event(&ev)) { ...use ev... }
    // or, when only "where is it now" matters, call mouse_state(). Every mouse
    // plugged in moves the one pointer. When the program ends, the range goes
    // back to 640x480.
    bool     (*mouse_present)(void);                    // a mouse is plugged in
    bool     (*mouse_event)(shred_mouse_t *ev);         // the next event; false = nothing new
    void     (*mouse_state)(shred_mouse_t *now);        // now (dx, dy, wheel, pressed, released: 0)
    void     (*mouse_range)(int width, int height);     // the pointer's area, e.g. 320x200 for a game
    void     (*mouse_move_to)(int x, int y);            // put the pointer here (an event is queued)

    // ======== Version 8 ========

    // ---- Windows on the shredx desktop ----
    // A program run while shredx is on (from its Terminal, the Start menu's
    // Programs, Files, or even SSH) can open windows on the desktop:
    //     int w = api->win_open("Calculator", 300, 200, SHRED_WIN_MINIMIZE);
    //     ...draw (draw_* or straight into win_surface()), then win_update(w, 0, 0, 0, 0)
    //     shred_wevent_t ev;
    //     for (;;) { if (api->win_event(&ev, -1)) { ...; if (ev.type == SHRED_WEV_CLOSE) break; } }
    // win_event() keeps shredx and the rest of shred OS running while it
    // waits, so other windows can be used meanwhile. Windows still open when
    // the program ends are closed. Name such a program NAME.binx: shredx
    // starts .binx files without bringing up the Terminal, and lists the ones
    // in \SHREDX in the Start menu's Programs.
    bool (*gui_running)(void);                  // shredx is on
    // A window with an inside of width x height, centered and active: its
    // number (0 and up), or -1 (shredx is off, or no memory). The title is copied.
    int  (*win_open)(const char *title, int width, int height, uint32_t flags);
    void (*win_close)(int win);
    void (*win_title)(int win, const char *title);
    // A 16x16 icon for the title bar and taskbar: 256 RGB332 bytes, row by
    // row; 0xE3 is see-through. Must stay where it is while the window is open.
    void (*win_icon)(int win, const uint8_t *icon16);
    // The window's inside, to draw into (RGB332, as gfx_begin()). Changes after
    // a SHRED_WEV_RESIZE. False if there's no such window.
    bool (*win_surface)(int win, shred_gfx_t *inside);
    // Show what was drawn in this part of the inside (width 0: all of it).
    // Nothing drawn shows until then.
    void (*win_update)(int win, int x, int y, int width, int height);
    // The next event from any of the program's windows, waiting up to
    // timeout_ms (0: don't wait, -1: until there is one). False if none.
    bool (*win_event)(shred_wevent_t *ev, int timeout_ms);
    // A menu at (x, y) inside the window (a menu bar or a right-click):
    // items like "Copy\tCtrl+C"; "-" draws a line; a leading '!' greys one out.
    // The choice comes back as SHRED_WEV_MENU. Items must stay put meanwhile.
    void (*win_menu)(int win, int x, int y, const char *const items[], int n);
    // A message box with an OK button (it doesn't wait)
    void (*win_message)(int win, const char *title, const char *text);
    // A new inside size (it stays on the screen). A SHRED_WEV_RESIZE follows.
    void (*win_resize)(int win, int width, int height);

    // ---- Drawing on a window's inside, in shredx's style (clipped) ----
    void (*draw_fill)(int win, int x, int y, int w, int h, uint8_t color);
    void (*draw_frame)(int win, int x, int y, int w, int h, uint8_t color);   // 1-pixel outline
    void (*draw_line)(int win, int x0, int y0, int x1, int y1, uint8_t color);
    // Text from its top-left corner, one line; returns its width. max_w > 0
    // cuts it short with "..." to fit.
    int  (*draw_text)(int win, int x, int y, int font, const char *text, uint8_t color, int max_w);
    int  (*text_width)(int font, const char *text);
    int  (*font_height)(int font);
    void (*draw_button)(int win, int x, int y, int w, int h, const char *label, uint32_t look);  // SHRED_BTN_*

    // ---- The shredx clipboard (text) ----
    void (*clip_set)(const char *text, int len);
    int  (*clip_get)(char *buf, int size);      // copies up to size-1 bytes and a 0; returns the bytes

    // ======== Version 9 ========

    // ---- Internet radio: MP3 streams over HTTP (Icecast / SHOUTcast) ----
    // radio_play() connects (waiting up to about 10 s; shredx and the rest
    // keep running) and returns; the sound starts once a few seconds have
    // arrived. It goes on in the background after the program ends, until
    // radio_stop(), 'radio stop' or another sound. False: the status's error
    // says why (HTTPS-only stations and AAC streams aren't supported yet).
    bool (*radio_play)(const char *url);
    void (*radio_stop)(void);
    void (*radio_status)(shred_radio_t *now);
    // Headphone and speaker volume, 0-100; volume(-1) only reads it
    int  (*volume)(int percent);
    // Open a file as a double click in shredx's Files would (a text file in
    // Notepad, a picture in Pictures...). False if shredx is off.
    bool (*open_file)(const char *path);

    // ======== Version 10 ========

    // The sound stream with 16-bit signed samples (cleaner than 8 bits: use it
    // for speech and music). The same stream as stream_write(): stream_room()
    // says how much fits, and the two can be mixed.
    uint32_t (*stream_write16)(const int16_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume);

    // ======== Version 11 ========

    // ---- The web: one request at a time, HTTP or HTTPS ----
    // web_start() begins (it waits only to look up the name), then call
    // web_poll() from your loop (with win_event(..., 10) or similar between)
    // until it's SHRED_WEB_BODY or past it; then web_read() until -1:
    //     api->web_start("https://example.com/", NULL, NULL, 0, NULL, 0);
    //     shred_web_status_t st;
    //     while (api->web_poll(&st) < SHRED_WEB_BODY) api->win_event(&ev, 10);
    //     if (st.state == SHRED_WEB_BODY) while ((n = api->web_read(buf, sizeof buf)) >= 0) { ...n bytes... }
    // Redirects aren't followed: status 3xx and location say where. HTTPS
    // certificates are checked against \CONFIG\CACERTS.PEM (as 'wget' does).
    // method NULL: GET, or POST if there's a body. Closed when the program ends.
    int  (*web_start)(const char *url, const char *method, const void *body, int body_len, const char *content_type, uint32_t flags);
    int  (*web_poll)(shred_web_status_t *st);       // moves it along; returns the state
    int  (*web_read)(void *buf, int max);           // body bytes: n, 0 (none yet), -1 (the end, or an error)
    void (*web_close)(void);

    // ---- Pictures ----
    // A PNG, JPEG, GIF (its first frame) or BMP file, shrunk to fit max_w x
    // max_h, into out (RGB332, w x h, row by row; out_size bytes there). NULL,
    // or why it couldn't be (shredx has to be on: the decoding uses its
    // memory). GIFs need shred OS v0.20 from December 17 on.
    const char *(*image_load)(const char *path, int max_w, int max_h, uint8_t *out, int out_size, int *w, int *h);

    // ======== Version 12 ========

    // ---- Web requests with a stored key ----
    // An API key is stored encrypted in the board's EEPROM ('ai key set' at the
    // console), for one site only, and unlocked by the console password. A
    // program never sees it: web_start_key() is web_start() with the key added
    // by shred OS as an "Authorization: Bearer" header, if the URL is that
    // site over HTTPS (else SHRED_WEB_ERROR, and the status's error says why).
    // credential "groq": the Groq API key (api.groq.com).
    int  (*web_start_key)(const char *url, const char *method, const void *body, int body_len,
                          const char *content_type, uint32_t flags, const char *credential);
    // Whether that key is stored, and unlocked: SHRED_APIKEY_*
    int  (*key_state)(const char *credential);

    // ======== Version 14 ========

    // The board's heartbeat LED (LED4, GPIO36), which shred OS blinks to show
    // it's running: 1 on, 0 off, and the program has it (shred OS stops
    // blinking it) until it ends or gives it back with -1
    void (*led)(int state);

    // ======== Version 15 ========

    // ---- The web: headers ----
    // web_start() with header lines of the program's own added, each "Name:
    // value" ending CRLF ("Cookie: a=1\r\nIf-None-Match: \"x\"\r\n"); not
    // Host, Content-Length, Content-Type, Transfer-Encoding, Connection,
    // Expect or Authorization (SHRED_WEB_ERROR if so). A request carrying a
    // Cookie is wiped from shred OS's memory once it's sent.
    int  (*web_start_extra)(const char *url, const char *method, const void *body, int body_len,
                            const char *content_type, uint32_t flags, const char *extra);
    // A header of the reply, once web_poll() says SHRED_WEB_BODY or past it:
    // the index-th (from 0) with that name ("Set-Cookie" can come several
    // times), into out. Its length, or -1 if there's no such one
    int  (*web_header)(const char *name, int index, char *out, int n);

    // ======== Version 16 ========

    // The board's 128x64 OLED (the SSD1306 on the I2C bus): frame is 1024
    // bytes, 64 rows of 16 bytes, the leftmost pixel in each byte's top bit,
    // a set bit lit. The program has the OLED until it ends or gives it back
    // with frame = NULL; then shred OS shows its own screen again. 1 if
    // there's an OLED, 0 if not. (Sending a frame takes about 25 ms.)
    int  (*oled)(const uint8_t *frame);

    // ======== Version 17 ========

    // The board's readings, now: the chip's temperature, the 5 V (VSYS) and
    // 3.3 V supplies (from the ADS1115 on I2C: a few ms), and the chip's
    // unique ID. How long since start-up is time_us().
    void (*board_info)(shred_board_info_t *out);

    // ---- A file's or folder's details ----
    // 0 = OK, negative = error (no such file). attrib's bits are SHRED_ATTR_*.
    int      (*fs_stat)(const char *path, shred_stat_t *out);
    // Change a file's attributes: the bits in 'mask' become those in 'attrib'
    // (SHRED_ATTR_READONLY, _HIDDEN, _SYSTEM, _ARCHIVE only)
    int      (*fs_attrib)(const char *path, uint8_t attrib, uint8_t mask);

    // (new entries go here, at the end; raise SHRED_API_VERSION)
} shred_api_t;

// Entry point of a program (crt0.c in the kit provides it and calls main)
typedef int (*shred_app_entry_t)(const shred_api_t *api, int argc, char **argv);

#ifdef SHRED_APP
// ---------------------------------------------------------------------------
// Program side
// ---------------------------------------------------------------------------
extern const shred_api_t *shred;    // set before main() runs

// Standard names for console output, so ordinary C code works unchanged.
// (Don't include <stdio.h> in a program; these take its place.)
#define printf(...)     (shred->printf(__VA_ARGS__))
#define vprintf(f, a)   (shred->vprintf((f), (a)))
#define putchar(c)      (shred->putchar(c))
#define puts(s)         (shred->puts(s))
#define exit(code)      (shred->exit(code))

int main(int argc, char **argv);
#endif

#endif // SHREDOS_H
