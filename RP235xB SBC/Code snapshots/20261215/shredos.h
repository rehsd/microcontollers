#ifndef SHREDOS_H
#define SHREDOS_H

// shred OS programs: the interface between shred OS and a program loaded from
// the SD card ('run NAME'). This one header is used on both sides: shred OS
// includes it to build the table, and a program includes it to call through
// it. Keep the copy in the program kit (sdk/shredos.h) identical.
//
// A program is a flat binary linked to run at one fixed address in PSRAM
// (SHRED_APP_BASE). The file starts with shred_app_header_t; shred OS checks
// it, copies the file to SHRED_APP_BASE, clears the program's zero-initialized
// variables, and calls the entry point with a pointer to the table below.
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
#define SHRED_APP_BASE      0x11400000u     // PSRAM, 4 MB in (through the XIP cache)
#define SHRED_APP_REGION    0x00100000u     // 1 MB: code, data, variables and malloc() space
#define SHRED_APP_STACK     8192u           // default stack, bytes (in internal RAM)
#define SHRED_APP_STACK_MAX 16384u
#define SHRED_API_VERSION   6               // 2: graphics, held keys, NES pads, sound; 3: streamed sound;
                                            // 4: program_path; 5: jobs on core 1; 6: clock, folders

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
