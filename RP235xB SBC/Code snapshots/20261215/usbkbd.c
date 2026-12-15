#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "tusb.h"
#include "pio_usb.h"
#include "console.h"
#include "gpioctl.h"
#include "usbkbd.h"
#include "vterm.h"

#define KBD_REPEAT_DELAY_MS     500     // hold this long before a key repeats
#define KBD_REPEAT_RATE_MS      33      // then repeat every 33 ms (30 per second)
#define USB_HOST_PIO_TX         0       // PIO0 sends, PIO1 receives
#define USB_HOST_PIO_RX         1       // (I2S uses PIO2)

static const uint8_t keycode2ascii[128][2] = { HID_KEYCODE_TO_ASCII };

static volatile bool host_started = false;

// Connected devices (written on core 1, read by 'usb' on core 0)
typedef struct {
    bool     used;
    bool     keyboard;
    uint16_t vid, pid;
} usb_dev_info_t;
static usb_dev_info_t devs[CFG_TUH_DEVICE_MAX + 1];      // index = device address

// Keyboard state (core 1 only)
static hid_keyboard_report_t prev_report;
static bool     caps_lock = false;
static uint8_t  led_report = 0;                          // must stay valid while it is sent
static uint8_t  repeat_key = 0;                          // key held down and repeating, 0 = none
static uint8_t  cur_modifiers = 0;
static volatile bool capture = false;       // a program has the keyboard: keys aren't typed into the console
static absolute_time_t repeat_at;
static uint32_t keys_typed = 0;

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void usbkbd_device_init(void) {
    tud_init(BOARD_TUD_RHPORT);
}

void usbkbd_host_init(void) {
    // Power switch fault output (open drain, low = overcurrent on the host port)
    gpio_init(PIN_USB_HOST_OC);
    gpio_set_dir(PIN_USB_HOST_OC, GPIO_IN);
    gpio_pull_up(PIN_USB_HOST_OC);

    pio_usb_configuration_t cfg = PIO_USB_DEFAULT_CONFIG;
    cfg.pin_dp     = PIN_USB_HOST_DP;                    // D- is the next pin (GPIO11)
    cfg.pio_tx_num = USB_HOST_PIO_TX;
    cfg.sm_tx      = 0;
    cfg.pio_rx_num = USB_HOST_PIO_RX;
    cfg.sm_rx      = 0;
    cfg.sm_eop     = 1;
    // PIO-USB claims its DMA channel by number, so find one that is free
    int ch = dma_claim_unused_channel(true);
    dma_channel_unclaim((uint)ch);
    cfg.tx_ch = (uint8_t)ch;
    // alarm_pool NULL: PIO-USB makes its own 1 ms timer on this core (core 1)

    tuh_configure(BOARD_TUH_RHPORT, TUH_CFGID_RPI_PIO_USB_CONFIGURATION, &cfg);
    tuh_init(BOARD_TUH_RHPORT);
    host_started = true;
}

// ---------------------------------------------------------------------------
// Keys to console characters
// ---------------------------------------------------------------------------

static void send_str(const char *s) {
    while (*s) console_input_char((uint8_t)*s++);
}

// Send what one press of 'key' types, given the modifier keys held
static void emit_key(uint8_t key, uint8_t mods) {
    if (capture) return;                                 // a program is reading the keys as held / not held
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
    led_report = caps_lock ? KEYBOARD_LED_CAPSLOCK : 0;
    tuh_hid_set_report(dev_addr, instance, 0, HID_REPORT_TYPE_OUTPUT, &led_report, 1);
}

static bool key_in(const hid_keyboard_report_t *r, uint8_t key) {
    for (int i = 0; i < 6; i++) if (r->keycode[i] == key) return true;
    return false;
}

static void process_report(uint8_t dev_addr, uint8_t instance, const hid_keyboard_report_t *r) {
    cur_modifiers = r->modifier;

    for (int i = 0; i < 6; i++) {                        // newly pressed keys
        uint8_t key = r->keycode[i];
        if (key == 0 || key == 1 || key_in(&prev_report, key)) continue;   // 1 = too many keys
        if (key == HID_KEY_CAPS_LOCK) {
            caps_lock = !caps_lock;
            set_leds(dev_addr, instance);
            continue;
        }
        emit_key(key, r->modifier);
        repeat_key = key;                                // the newest key is the one that repeats
        repeat_at  = make_timeout_time_ms(KBD_REPEAT_DELAY_MS);
    }
    if (repeat_key && !key_in(r, repeat_key)) repeat_key = 0;   // released
    prev_report = *r;
}

// ---------------------------------------------------------------------------
// TinyUSB host callbacks (core 1, from tuh_task)
// ---------------------------------------------------------------------------

void tuh_mount_cb(uint8_t dev_addr) {
    if (dev_addr > CFG_TUH_DEVICE_MAX) return;
    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    // Called after the class drivers have mounted, so keep the keyboard flag
    // that tuh_hid_mount_cb() may already have set for this address
    devs[dev_addr].used = true;
    devs[dev_addr].vid  = vid;
    devs[dev_addr].pid  = pid;
}

void tuh_umount_cb(uint8_t dev_addr) {
    if (dev_addr > CFG_TUH_DEVICE_MAX) return;
    if (devs[dev_addr].keyboard) {
        printf(ANSI_YELLOW "USB keyboard disconnected" ANSI_RESET "\n");
        memset(&prev_report, 0, sizeof(prev_report));
        repeat_key = 0;
    }
    devs[dev_addr].used = false;
    devs[dev_addr].keyboard = false;
}

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, const uint8_t *desc_report, uint16_t desc_len) {
    (void)desc_report; (void)desc_len;
    if (tuh_hid_interface_protocol(dev_addr, instance) != HID_ITF_PROTOCOL_KEYBOARD) return;

    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    if (dev_addr <= CFG_TUH_DEVICE_MAX) devs[dev_addr].keyboard = true;
    printf(ANSI_BGREEN "USB keyboard connected" ANSI_RESET " (%04X:%04X)\n", vid, pid);

    memset(&prev_report, 0, sizeof(prev_report));
    set_leds(dev_addr, instance);
    tuh_hid_receive_report(dev_addr, instance);          // ask for the first report
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance) {
    (void)dev_addr; (void)instance;
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, const uint8_t *report, uint16_t len) {
    if (tuh_hid_interface_protocol(dev_addr, instance) == HID_ITF_PROTOCOL_KEYBOARD &&
        len >= sizeof(hid_keyboard_report_t)) {
        process_report(dev_addr, instance, (const hid_keyboard_report_t *)report);
    }
    tuh_hid_receive_report(dev_addr, instance);          // and the next one
}

// ---------------------------------------------------------------------------
// Keys held down, for programs (app.c)
// ---------------------------------------------------------------------------

// While on, key presses aren't typed into the console (and don't scroll it)
void usbkbd_set_capture(bool on) {
    capture = on;
    if (on) repeat_key = 0;
}

// Is this key (HID usage code) down right now? The report is written on
// core 1; a byte-wise read here can at worst be one report out of date.
bool usbkbd_key_held(uint8_t usage) {
    if (usage < 4) return false;                         // 0-3 aren't keys
    for (int i = 0; i < 6; i++) if (prev_report.keycode[i] == usage) return true;
    return false;
}

uint8_t usbkbd_modifiers(void) { return cur_modifiers; }

// ---------------------------------------------------------------------------
// Task and console
// ---------------------------------------------------------------------------

void usbkbd_task(void) {
    if (!host_started) return;
    tuh_task();
    if (repeat_key && time_reached(repeat_at)) {
        emit_key(repeat_key, cur_modifiers);
        repeat_at = make_timeout_time_ms(KBD_REPEAT_RATE_MS);
    }
}

bool usbkbd_handle(const char *line) {
    if (strcmp(line, "usb") != 0) return false;

    printf("\n================= USB host ==========================================\n");
    printf("Port        : PIO-USB on GPIO%d (D+) / %d (D-), PIO%d/PIO%d, core 1\n",
           PIN_USB_HOST_DP, PIN_USB_HOST_DM, USB_HOST_PIO_TX, USB_HOST_PIO_RX);
    if (host_started) {
        printf("Port power  : %s\n", gpio_get(PIN_USB_HOST_OC) ? "OK"
                                      : ANSI_RED "FAULT (overcurrent reported on GPIO3)" ANSI_RESET);
    }
    printf("Status      : %s\n", host_started ? ANSI_BGREEN "running" ANSI_RESET
                                              : ANSI_YELLOW "not started (core 1 not running?)" ANSI_RESET);
    int n = 0;
    for (int a = 1; a <= CFG_TUH_DEVICE_MAX; a++) {
        if (!devs[a].used) continue;
        printf("Device %d    : %04X:%04X%s\n", a, devs[a].vid, devs[a].pid,
               devs[a].keyboard ? "  keyboard" : "");
        n++;
    }
    if (n == 0) printf("Devices     : none\n");
    printf("Caps Lock   : %s\n", caps_lock ? "on" : "off");
    printf("Keys typed  : %lu\n\n", (unsigned long)keys_typed);
    return true;
}
