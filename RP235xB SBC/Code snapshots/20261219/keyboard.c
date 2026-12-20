// USB keyboard: key presses to console characters, key repeat, Caps Lock, and
// keys held down for programs. See keyboard.h.

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "console.h"
#include "keyboard.h"
#include "vterm.h"

#define KBD_REPEAT_DELAY_MS     500     // hold this long before a key repeats
#define KBD_REPEAT_RATE_MS      33      // then repeat every 33 ms (30 per second)

static const uint8_t keycode2ascii[128][2] = { HID_KEYCODE_TO_ASCII };

// Keyboard state (core 1 only)
static bool     is_keyboard[CFG_TUH_DEVICE_MAX + 1];    // index = device address
static hid_keyboard_report_t prev_report;
// The keyboards' reports and the web page's remote control (remote.c) are
// two sources, each with its own keys held; what counts is both together.
static hid_keyboard_report_t phys_report, remote_report;
static bool     caps_lock = false;
static uint8_t  led_report = 0;                          // must stay valid while it is sent
static bool     leds_due = false;                        // the LEDs need setting (usbhost.c sends it when it can)
static uint8_t  leds_dev, leds_inst;
static uint8_t  repeat_key = 0;                          // key held down and repeating, 0 = none
static uint8_t  cur_modifiers = 0;
static volatile bool capture = false;       // a program has the keyboard: keys aren't typed into the console
static absolute_time_t repeat_at;
static uint32_t keys_typed = 0;
static volatile uint32_t presses;           // every key pressed (blank.c: the screen wakes)
static volatile bool asleep;                // the screen is blank: the next key only wakes it

// ---------------------------------------------------------------------------
// Keys to console characters
// ---------------------------------------------------------------------------

static void send_str(const char *s) {
    while (*s) console_input_char((uint8_t)*s++);
}

// While the GUI is up, key presses go to it (gui.c) instead of the console:
// a ring of key + modifiers, filled on core 1 and emptied on core 0
#define GUI_KEYS 32
static volatile bool gui_keys;
static volatile uint16_t gui_ring[GUI_KEYS];
static volatile uint32_t gui_head, gui_tail;
static bool win_alone;                                   // the Windows key is down, nothing pressed with it
static volatile bool print_screen;                       // Print Screen pressed on the HDMI console

static void gui_push(uint8_t key, uint8_t mods) {
    if (gui_head - gui_tail >= GUI_KEYS) return;         // full: dropped
    gui_ring[gui_head % GUI_KEYS] = (uint16_t)(key | (mods << 8));
    __dmb();
    gui_head++;
}

void keyboard_set_gui(bool on) {
    gui_tail = gui_head;
    gui_keys = on;
    repeat_key = 0;
}

bool keyboard_gui_key(uint8_t *key, uint8_t *mods) {
    if (gui_tail == gui_head) return false;
    __dmb();
    uint16_t v = gui_ring[gui_tail % GUI_KEYS];
    gui_tail++;
    *key = (uint8_t)v;
    *mods = (uint8_t)(v >> 8);
    return true;
}

static void type_key(uint8_t key, uint8_t mods);

// Send what one press of 'key' types, given the modifier keys held
static void emit_key(uint8_t key, uint8_t mods) {
    if (capture) return;                                 // a program is reading the keys as held / not held
    if (gui_keys) { gui_push(key, mods); return; }
    if (key == HID_KEY_PRINT_SCREEN) { print_screen = true; return; }     // screenshot.c saves the screen
    type_key(key, mods);
}

// The character a key makes (the GUI's text boxes): 0 for keys that make none
char keyboard_char(uint8_t key, uint8_t mods) {
    if (key >= 128) return 0;
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    if (mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL | KEYBOARD_MODIFIER_LEFTALT |
                KEYBOARD_MODIFIER_RIGHTALT | KEYBOARD_MODIFIER_LEFTGUI | KEYBOARD_MODIFIER_RIGHTGUI)) return 0;
    uint8_t ch = keycode2ascii[key][shift ? 1 : 0];
    if (caps_lock && isalpha(ch)) ch ^= 0x20;
    return (ch >= 32 && ch < 127) ? (char)ch : 0;
}

// The GUI's Terminal window: type it into the console as usual (core 0)
void keyboard_type(uint8_t key, uint8_t mods) { type_key(key, mods); }

bool keyboard_take_print_screen(void) {
    if (!print_screen) return false;
    print_screen = false;
    return true;
}

static void type_key(uint8_t key, uint8_t mods) {
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    bool ctrl  = mods & (KEYBOARD_MODIFIER_LEFTCTRL  | KEYBOARD_MODIFIER_RIGHTCTRL);

    if (shift) {                                         // Shift + navigation keys: HDMI scrollback
        int page;
        vterm_size(NULL, &page);
        page = page > 2 ? page - 1 : 1;                  // a screen, less one line of overlap
        switch (key) {
            case HID_KEY_PAGE_UP:    vterm_scroll_request(page);              return;
            case HID_KEY_PAGE_DOWN:  vterm_scroll_request(-page);             return;
            case HID_KEY_ARROW_UP:   vterm_scroll_request(1);                 return;
            case HID_KEY_ARROW_DOWN: vterm_scroll_request(-1);                return;
            case HID_KEY_HOME:       vterm_scroll_request(VTERM_SCROLL_ALL);  return;
            case HID_KEY_END:        vterm_scroll_request(-VTERM_SCROLL_ALL); return;
            default: break;
        }
    }
    if (vterm_scrolled_back()) vterm_scroll_request(-VTERM_SCROLL_ALL);   // any other key: back to live (and it's still typed)

    switch (key) {                                       // keys that send escape sequences
        case HID_KEY_ARROW_UP:    send_str("\x1b[A");  return;
        case HID_KEY_ARROW_DOWN:  send_str("\x1b[B");  return;
        case HID_KEY_ARROW_RIGHT: send_str(ctrl ? "\x1b[1;5C" : "\x1b[C");  return;     // Ctrl: a word at a time
        case HID_KEY_ARROW_LEFT:  send_str(ctrl ? "\x1b[1;5D" : "\x1b[D");  return;
        case HID_KEY_HOME:        send_str("\x1b[H");  return;
        case HID_KEY_END:         send_str("\x1b[F");  return;
        case HID_KEY_INSERT:      send_str("\x1b[2~"); return;
        case HID_KEY_DELETE:      send_str("\x1b[3~"); return;
        case HID_KEY_PAGE_UP:     send_str("\x1b[5~"); return;
        case HID_KEY_PAGE_DOWN:   send_str("\x1b[6~"); return;
        case HID_KEY_KEYPAD_ENTER: console_input_char('\r'); return;
        case HID_KEY_TAB:          if (shift) { send_str("\x1b[Z"); return; } break;   // Shift+Tab, as terminals send it
        default: break;
    }
    if (key >= 128) return;

    uint8_t ch = keycode2ascii[key][shift ? 1 : 0];
    if (ch == 0) return;                                 // no character (F keys, etc.)
    if (caps_lock && isalpha(ch)) ch ^= 0x20;            // Caps Lock swaps the case of letters
    if (ctrl && isalpha(ch)) ch = (uint8_t)(toupper(ch) & 0x1F);   // Ctrl+C = 3, etc.
    if (ch == '\n') ch = '\r';                           // Enter, like a terminal
    console_input_char(ch);
    keys_typed++;
}

static void set_leds(uint8_t dev_addr, uint8_t instance) {
    leds_dev = dev_addr;
    leds_inst = instance;
    leds_due = true;
}

// usbhost.c: the control pipe is free; send the LEDs if they're due
bool keyboard_send_leds(void) {
    if (!leds_due) return false;
    if (!keyboard_on_device(leds_dev)) { leds_due = false; return false; }
    led_report = caps_lock ? KEYBOARD_LED_CAPSLOCK : 0;
    if (!tuh_hid_set_report(leds_dev, leds_inst, 0, HID_REPORT_TYPE_OUTPUT, &led_report, 1)) return false;
    leds_due = false;
    return true;
}

static bool key_in(const hid_keyboard_report_t *r, uint8_t key) {
    for (int i = 0; i < 6; i++) if (r->keycode[i] == key) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Core 1: from usbhost.c
// ---------------------------------------------------------------------------

void keyboard_attach(uint8_t dev, uint8_t instance) {
    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev, &vid, &pid);
    if (dev <= CFG_TUH_DEVICE_MAX) is_keyboard[dev] = true;
    printf(ANSI_BGREEN "USB keyboard connected" ANSI_RESET " (%04X:%04X)\n", vid, pid);
    memset(&phys_report, 0, sizeof(phys_report));
    prev_report = remote_report;
    set_leds(dev, instance);
}

void keyboard_detach(uint8_t dev) {
    if (dev > CFG_TUH_DEVICE_MAX || !is_keyboard[dev]) return;
    is_keyboard[dev] = false;
    printf(ANSI_YELLOW "USB keyboard disconnected" ANSI_RESET "\n");
    memset(&phys_report, 0, sizeof(phys_report));
    prev_report = remote_report;                         // (the remote's keys stay held)
    repeat_key = 0;
}

bool keyboard_on_device(uint8_t dev) { return dev <= CFG_TUH_DEVICE_MAX && is_keyboard[dev]; }

// The last reports as they came (for 'usb keys': what the keyboard really sends)
#define RAW_LOG 64
static hid_keyboard_report_t raw_log[RAW_LOG];
static volatile uint32_t raw_n;

static void apply(uint8_t dev, uint8_t instance);

void keyboard_report(uint8_t dev, uint8_t instance, const uint8_t *report, uint16_t len) {
    if (len < sizeof(hid_keyboard_report_t)) return;
    const hid_keyboard_report_t *pr = (const hid_keyboard_report_t *)report;
    raw_log[raw_n % RAW_LOG] = *pr;
    __dmb();
    raw_n++;
    phys_report = *pr;
    apply(dev, instance);
}

// Remote keys: whole reports made on core 0, applied here on core 1 in order
#define REMOTE_Q 128
static hid_keyboard_report_t remote_q[REMOTE_Q];
static volatile uint32_t rq_head, rq_tail;

bool keyboard_remote(const uint8_t report[8]) {                 // core 0
    if (rq_head - rq_tail >= REMOTE_Q) return false;
    memcpy(&remote_q[rq_head % REMOTE_Q], report, sizeof(hid_keyboard_report_t));
    __dmb();
    rq_head++;
    return true;
}

// The web page's keys often come several to a request: a key pressed and let
// go in the same batch would be down for no time at all, and a program that
// looks at the keys held (QBasic, games) would never see it. So a remote key
// stays down at least REMOTE_HOLD_US; a report that lets one go sooner waits
// (unless the queue is nearly full: a lost report could leave a key stuck down).
#define REMOTE_HOLD_US 30000
static uint32_t rkey_down[256], rmod_down[8];          // when each remote key went down

static bool let_go_too_soon(const hid_keyboard_report_t *next, uint32_t now) {
    for (int i = 0; i < 6; i++) {
        uint8_t k = remote_report.keycode[i];
        if (k >= 4 && !key_in(next, k) && now - rkey_down[k] < REMOTE_HOLD_US) return true;
    }
    for (int b = 0; b < 8; b++)
        if ((remote_report.modifier & (1u << b)) && !(next->modifier & (1u << b)) && now - rmod_down[b] < REMOTE_HOLD_US) return true;
    return false;
}

static void remote_drain(void) {                                // core 1
    while (rq_tail != rq_head) {
        __dmb();
        hid_keyboard_report_t next = remote_q[rq_tail % REMOTE_Q];
        __dmb();
        uint32_t now = time_us_32();
        if (rq_head - rq_tail < REMOTE_Q * 3 / 4 && let_go_too_soon(&next, now)) return;    // (keyboard_task comes back)
        for (int i = 0; i < 6; i++) {
            uint8_t k = next.keycode[i];
            if (k >= 4 && !key_in(&remote_report, k)) rkey_down[k] = now;
        }
        for (int b = 0; b < 8; b++)
            if ((next.modifier & (1u << b)) && !(remote_report.modifier & (1u << b))) rmod_down[b] = now;
        remote_report = next;
        rq_tail++;
        apply(leds_dev, leds_inst);
    }
}

static void apply(uint8_t dev, uint8_t instance) {
    hid_keyboard_report_t both = phys_report, *r = &both;
    both.modifier |= remote_report.modifier;
    for (int i = 0, k = 0; i < 6; i++) {                        // the remote keys in the free places
        uint8_t key = remote_report.keycode[i];
        if (key < 4 || key_in(&both, key)) continue;
        while (k < 6 && both.keycode[k]) k++;
        if (k < 6) both.keycode[k] = key;
    }
    // The Windows key pressed and let go by itself: the GUI's start menu
    const uint8_t win = KEYBOARD_MODIFIER_LEFTGUI | KEYBOARD_MODIFIER_RIGHTGUI;
    if ((r->modifier & win) && !(cur_modifiers & win)) win_alone = true;
    for (int i = 0; i < 6; i++) if (r->keycode[i] > 1) win_alone = false;
    if (!(r->modifier & win) && (cur_modifiers & win)) {
        if (win_alone && gui_keys && !capture) gui_push(HID_KEY_GUI_LEFT, 0);
        win_alone = false;
    }
    cur_modifiers = r->modifier;

    for (int i = 0; i < 6; i++) {                        // newly pressed keys
        uint8_t key = r->keycode[i];
        if (key == 0 || key == 1 || key_in(&prev_report, key)) continue;   // 1 = too many keys
        presses++;
        if (asleep) { asleep = false; continue; }        // (wakes the screen; isn't typed)
        if (key == HID_KEY_CAPS_LOCK) {
            caps_lock = !caps_lock;
            set_leds(dev, instance);
            continue;
        }
        emit_key(key, r->modifier);
        // The newest key is the one that repeats, if it's on a real keyboard.
        // Keys from the web page's remote control don't: the browser repeats
        // a held key itself, and a key-up that arrives late (the board busy
        // checking a password, say) would otherwise repeat it here meanwhile.
        if (key_in(&phys_report, key)) {
            repeat_key = key;
            repeat_at  = make_timeout_time_ms(KBD_REPEAT_DELAY_MS);
        } else repeat_key = 0;
    }
    if (repeat_key && !key_in(r, repeat_key)) repeat_key = 0;   // released
    prev_report = *r;
}

uint32_t keyboard_activity(void) { return presses + cur_modifiers; }   // (changes with any key, Shift too)
void keyboard_set_asleep(bool on) { asleep = on; if (on) repeat_key = 0; }

void keyboard_task(void) {
    remote_drain();
    if (repeat_key && time_reached(repeat_at)) {
        emit_key(repeat_key, cur_modifiers);
        repeat_at = make_timeout_time_ms(KBD_REPEAT_RATE_MS);
    }
}

// ---------------------------------------------------------------------------
// Core 0
// ---------------------------------------------------------------------------

void keyboard_print_reports(void) {
    uint32_t n = raw_n, first = n > RAW_LOG ? n - RAW_LOG : 0;
    printf("Keyboard reports with something held, oldest first (of the last %lu; modifiers:\n"
           "01 LCtrl 02 LShift 04 LAlt 08 LWin, 10-80 the right ones; keys: HID codes, F4 = 3D):\n",
           (unsigned long)(n - first));
    for (uint32_t i = first; i < n; i++) {
        hid_keyboard_report_t r = raw_log[i % RAW_LOG];
        bool any = r.modifier != 0;
        for (int k = 0; k < 6; k++) any |= r.keycode[k] != 0;
        if (!any) continue;                             // (all keys up)
        printf("  mods %02X  keys %02X %02X %02X %02X %02X %02X\n", r.modifier,
               r.keycode[0], r.keycode[1], r.keycode[2], r.keycode[3], r.keycode[4], r.keycode[5]);
    }
}

void keyboard_status(void) {
    printf("Caps Lock   : %s\n", caps_lock ? "on" : "off");
    printf("Keys typed  : %lu\n", (unsigned long)keys_typed);
}

// While on, key presses aren't typed into the console (and don't scroll it)
void keyboard_set_capture(bool on) {
    capture = on;
    if (on) repeat_key = 0;
}

// Is this key (HID usage code) down right now? The report is written on
// core 1; a byte-wise read here can at worst be one report out of date.
bool keyboard_key_held(uint8_t usage) {
    if (usage < 4) return false;                         // 0-3 aren't keys
    for (int i = 0; i < 6; i++) if (prev_report.keycode[i] == usage) return true;
    return false;
}

uint8_t keyboard_modifiers(void) { return cur_modifiers; }
