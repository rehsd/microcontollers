// The USB host: PIO-USB and TinyUSB on core 1, hubs, handing devices to
// keyboard.c, mouse.c and usbdisk.c, the USB log, and 'usb'. See usbhost.h.

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/critical_section.h"
#include "hardware/dma.h"
#include "tusb.h"
#include "host/hub.h"
#include "host/usbh_pvt.h"
#include "pio_usb.h"
#include "pio_usb_ll.h"                               // (its endpoint table: setup_watch())
#include "host/hcd.h"
#include "console.h"
#include "gpioctl.h"
#include "usbhost.h"
#include "keyboard.h"
#include "mouse.h"
#include "usbdisk.h"

#define USB_HOST_PIO_TX         0       // PIO0 sends, PIO1 receives
#define USB_HOST_PIO_RX         1       // (I2S uses PIO2)

static volatile bool host_started = false;

// Connected devices (written on core 1, read by 'usb' on core 0)
typedef struct {
    bool     used;
    uint16_t vid, pid;
} usb_dev_info_t;
static usb_dev_info_t devs[CFG_TUH_DEVICE_MAX + 1];      // index = device address

// Mouse interfaces waiting to be switched to their full report format (a bit
// per HID instance). Sent by send_requests(), like the keyboard's LEDs.
static uint8_t switch_pending[CFG_TUH_DEVICE_MAX + 1];

// Our own control requests (mouse protocol, keyboard LEDs) share TinyUSB's
// one control pipe with its hub handling and device setup. TinyUSB doesn't
// check every one of its own requests there: if ours has the pipe at the
// wrong moment, a hub's handling of a plug-in stops halfway and the hub never
// reports a change again. So ours wait until every hub is quietly polling
// (nothing being set up), and go one at a time.
static bool ctrl_ours;                          // one of ours has the pipe
static absolute_time_t ctrl_ours_at;

// ---------------------------------------------------------------------------
// The USB log: TinyUSB's own messages (failed checks, device attach) and ours
// (devices set up and gone, hubs restarted), for 'usb log'. Written mostly on
// core 1; a spin lock covers the odd message from the device stack on core 0.
// ---------------------------------------------------------------------------

#define USB_LOG_SIZE 8192
#include "psramctl.h"
#define USB_LOG_PSRAM __uninitialized_psram("usblog")
static char USB_LOG_PSRAM usb_log[USB_LOG_SIZE];
static volatile uint32_t usb_log_head;              // bytes written so far (the ring wraps)
static bool usb_log_line_start = true;
static critical_section_t usb_log_lock;
static bool usb_log_ready;
static volatile uint32_t task_at_ms;                // when core 1 last ran the USB task
static volatile bool enum_stuck;                    // TinyUSB failed a check while setting a device up

static void log_text(const char *text, int n) {
    uint32_t ms = to_ms_since_boot(get_absolute_time());
    critical_section_enter_blocking(&usb_log_lock);
    for (int i = 0; i < n; i++) {
        char c = text[i];
        if (c == '\r') continue;
        if (usb_log_line_start) {                   // each line starts with the time since start-up
            char stamp[16];
            int k = snprintf(stamp, sizeof stamp, "%6lu.%03lu ", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
            for (int j = 0; j < k; j++) usb_log[usb_log_head++ % USB_LOG_SIZE] = stamp[j];
            usb_log_line_start = false;
        }
        usb_log[usb_log_head++ % USB_LOG_SIZE] = c;
        if (c == '\n') usb_log_line_start = true;
    }
    critical_section_exit(&usb_log_lock);
}

// Our own messages: always kept
int usb_note(const char *fmt, ...) {
    if (!usb_log_ready || !psramctl_ready()) return 0;     // (very early on, the PSRAM isn't up yet)
    char text[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    if (n > (int)sizeof text - 1) n = (int)sizeof text - 1;
    log_text(text, n);
    return n;
}

// Following TinyUSB's device setup (from its messages, below): which hub port
// the device being set up is on, and whether the setup failed
static volatile uint8_t last_reset_hub, last_reset_port;   // the hub port TinyUSB reset last
static bool    enum_on, enum_last_try;                     // a setup is going / on its last try
static uint8_t enum_hub, enum_port;
static void port_failed(uint8_t hub, uint8_t port);

// TinyUSB's messages (CFG_TUSB_DEBUG_PRINTF). It runs at debug level 2 for
// the hub port numbers, which says a great deal: only what matters is kept.
int usb_log_printf(const char *fmt, ...) {
    bool keep = strstr(fmt, "Attach") || strstr(fmt, "attempt") || strstr(fmt, "ASSERT") ||
                strstr(fmt, "Control %s") || strstr(fmt, "HUB Over");
    bool reset = strncmp(fmt, "HUB Set Feature", 15) == 0;
    bool hub_up = strstr(fmt, "is mounted") != NULL;
    if (!keep && !reset && !hub_up) return 0;               // (most messages: not even formatted)
    char text[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    if (n > (int)sizeof text - 1) n = (int)sizeof text - 1;
    unsigned a, p;
    if (reset) {
        if (sscanf(text, "HUB Set Feature: PORT_RESET, addr = %u port = %u", &a, &p) == 2) {
            last_reset_hub = (uint8_t)a;
            last_reset_port = (uint8_t)p;
        }
        return n;
    }
    if (hub_up) {                                           // a hub finished setting up
        enum_on = false;
        return n;
    }
    // A failed check in TinyUSB's device setup ("enum_...: ASSERT FAILED")
    // leaves the setup unfinished: no device plugged in later gets set up
    if (strncmp(text, "enum_", 5) == 0 && strstr(text, "ASSERT FAILED")) enum_stuck = true;
    if (strstr(text, "USBH Device Attach") && !strstr(text, "duplicated")) {
        enum_on = true;
        enum_last_try = false;
        enum_hub = last_reset_hub;                          // (for now: see "attempt" below)
        enum_port = last_reset_port;
        last_reset_hub = 0;                                 // (a device on the root port: no hub port)
    }
    if (strstr(text, "Enumeration attempt")) {             // a retry: TinyUSB knows by now exactly where
        hcd_devtree_info_t di;                              // the new device (address 0) is: its own hub and
        hcd_devtree_get_info(0, &di);                       // port (with hubs on hubs, the last port reset
        enum_hub = di.hub_addr;                             // seen may have been another hub's)
        enum_port = di.hub_port;
    }
    if (strstr(text, "Enumeration attempt 3")) enum_last_try = true;
    if (!usb_log_ready || !psramctl_ready()) return n;
    log_text(text, n);
    return n;
}

static void usb_log_show(void) {
    uint32_t head = usb_log_head, n = head < USB_LOG_SIZE ? head : USB_LOG_SIZE;
    if (!n || !psramctl_ready()) { printf("(nothing logged yet)\n"); return; }
    uint32_t start = head - n;
    if (head > USB_LOG_SIZE) while (n && usb_log[start % USB_LOG_SIZE] != '\n') { start++; n--; }   // from a whole line
    for (uint32_t i = 0; i < n; i++) putchar(usb_log[(start + i) % USB_LOG_SIZE]);
    if (n && usb_log[(head - 1) % USB_LOG_SIZE] != '\n') putchar('\n');
}

// Hubs. TinyUSB hears about plugging and unplugging behind a hub only while
// it keeps a transfer waiting on the hub's status endpoint, and it starts the
// next one only when everything went right: one failed transfer (easily had
// on a bit-banged bus) and the hub goes deaf for good. So check: a hub whose
// status endpoint has been idle for 5 seconds (much longer than setting up a
// new device takes, during which it is idle on purpose) gets its poll started
// again.
#define HUB_FIRST       (CFG_TUH_DEVICE_MAX + 1)        // TinyUSB gives hubs the addresses after the devices'
#define HUB_CHECK_MS    250
#define HUB_DEAD_MS     5000
static absolute_time_t hub_check_at;
static uint32_t hub_idle_ms[CFG_TUH_HUB + 1];
static volatile uint32_t hub_restarts;                  // for 'usb': how often a hub's poll had stopped
static volatile uint32_t mounts, unmounts;              // devices set up / gone, every kind

static bool hub_polling(uint8_t addr) {
    for (uint8_t ep = 1; ep <= 3; ep++) if (usbh_edpt_busy(addr, (uint8_t)(0x80 | ep))) return true;  // (its one IN endpoint)
    return false;
}

#ifndef HUB_RESTART
#define HUB_RESTART 1                                   // 0: only note it in the log
#endif
static void hub_watch(void) {
    if (!time_reached(hub_check_at)) return;
    hub_check_at = make_timeout_time_ms(HUB_CHECK_MS);
    for (int h = 0; h < CFG_TUH_HUB; h++) {
        uint8_t addr = (uint8_t)(HUB_FIRST + h);
        if (!tuh_mounted(addr) || hub_polling(addr)) {
            if (hub_idle_ms[h] >= HUB_DEAD_MS) usb_note("hub %u: status poll running again\n", addr);
            hub_idle_ms[h] = 0;
            continue;
        }
        bool was_dead = hub_idle_ms[h] >= HUB_DEAD_MS;
        hub_idle_ms[h] += HUB_CHECK_MS;
        if (hub_idle_ms[h] < HUB_DEAD_MS || was_dead) continue;
        hub_restarts++;
#if HUB_RESTART
        usb_note("hub %u: status poll idle for %u ms; restarted\n", addr, HUB_DEAD_MS);
        hub_idle_ms[h] = 0;
        hub_edpt_status_xfer(addr);
#else
        usb_note("hub %u: status poll idle for %u ms\n", addr, HUB_DEAD_MS);
#endif
    }
}

// A device being set up that never answers. The hub's built-in "Billboard"
// device sometimes answers every request with NAK ("not yet"), and PIO-USB
// then asks again every millisecond forever. TinyUSB has no time limit, sets
// up one device at a time, and so would never set up anything plugged in
// later (on some boots, a second thumb drive). A request to a new device
// (address 0) that has had no answer for 3 seconds is ended as failed:
// TinyUSB tries twice more, then gives up on that device and carries on.
#define SETUP_GIVE_UP_MS    3000
static uint32_t setup_wait_ms;
static volatile uint32_t setups_ended;              // for 'usb'
static absolute_time_t setup_check_at;

static void setup_watch(void) {
    if (!time_reached(setup_check_at)) return;
    setup_check_at = make_timeout_time_ms(100);
    endpoint_t *stuck = NULL;
    for (int i = 0; i < PIO_USB_EP_POOL_CNT; i++) {
        endpoint_t *ep = PIO_USB_ENDPOINT(i);
        if (ep->size && ep->dev_addr == 0 && (ep->ep_num & 0x7F) == 0 && ep->has_transfer) { stuck = ep; break; }
    }
    if (!stuck) { setup_wait_ms = 0; return; }
    setup_wait_ms += 100;
    if (setup_wait_ms < SETUP_GIVE_UP_MS) return;
    setup_wait_ms = 0;
    uint8_t ep_addr = stuck->ep_num;
    hcd_edpt_abort_xfer(BOARD_TUH_RHPORT, 0, ep_addr);
    hcd_event_xfer_complete(0, ep_addr, 0, XFER_RESULT_FAILED, false);
    setups_ended++;
    usb_note("new device: no answer for %u ms; request ended\n", SETUP_GIVE_UP_MS);
}

// A device behind a hub that fails to set up is given another go: its hub
// port is switched off for a moment and on again, which resets it fully, and
// TinyUSB sees it plugged in afresh. Some hubs have more hub chips inside;
// after the board is reset (not powered off), one of those sometimes doesn't
// answer until its port has been switched off and on. Twice per port at most
// (a device that never works, such as some hubs' built-in Billboard device,
// is then left alone).
#define REPOWER_TRIES       2
#define REPOWER_OFF_MS      500
enum { RP_IDLE, RP_OFF, RP_OFF_SENT, RP_WAIT, RP_ON, RP_ON_SENT };
static uint8_t rp_state, rp_hub, rp_port;
static absolute_time_t rp_at;
static uint8_t rp_tries[CFG_TUH_HUB][8];                // per hub, per port 1-7
static volatile uint32_t repowers;                      // for 'usb'

// Is a device that's working (set up) on this hub port? Then that port is
// left alone: switching it off would restart that device and everything
// behind it (a hub with a keyboard and mouse on it, say).
static bool port_in_use(uint8_t hub, uint8_t port) {
    for (uint8_t a = 1; a < HUB_FIRST + CFG_TUH_HUB; a++) {
        if (!tuh_mounted(a)) continue;
        hcd_devtree_info_t di;
        hcd_devtree_get_info(a, &di);
        if (di.hub_addr == hub && di.hub_port == port) return true;
    }
    return false;
}

static void port_failed(uint8_t hub, uint8_t port) {
    if (hub < HUB_FIRST || hub >= HUB_FIRST + CFG_TUH_HUB || port < 1 || port > 7) return;
    if (port_in_use(hub, port)) {
        usb_note("hub %u port %u: a setup failed, but a working device is there; port left alone\n", hub, port);
        return;
    }
    uint8_t *tries = &rp_tries[hub - HUB_FIRST][port];
    if (*tries >= REPOWER_TRIES || rp_state != RP_IDLE) {
        usb_note("hub %u port %u: the device there couldn't be set up\n", hub, port);
        return;
    }
    (*tries)++;
    usb_note("hub %u port %u: the device there couldn't be set up; switching the port off and on (%u of %u)\n",
             hub, port, *tries, REPOWER_TRIES);
    rp_hub = hub;
    rp_port = port;
    rp_at = make_timeout_time_ms(1000);                 // (let the hub settle first)
    rp_state = RP_OFF;
    repowers++;
}

// Notice a setup that failed: its last try is over once the hubs poll again
static void setup_outcome(void) {
    if (!enum_on || !enum_last_try) return;
    if (enum_hub == 0) { enum_on = false; return; }     // (on the root port there's nothing to switch)
    if (!usbhost_bus_quiet()) return;
    enum_on = false;
    port_failed(enum_hub, enum_port);
}

static void repower_done(tuh_xfer_t *xfer) {
    (void)xfer;
    ctrl_ours = false;
    if (rp_state == RP_OFF_SENT) { rp_state = RP_WAIT; rp_at = make_timeout_time_ms(REPOWER_OFF_MS); }
    else if (rp_state == RP_ON_SENT) rp_state = RP_IDLE;
}

// Is the control pipe free for one of ours: none of ours going, and every hub
// polling (a hub that isn't is in the middle of handling a plug-in)
#define CTRL_OURS_MAX_MS    1000                // one of ours that never finishes (device pulled out) is forgotten
// Every hub polling: none is handling a plug-in or setting a device up
bool usbhost_bus_quiet(void) {
    for (int h = 0; h < CFG_TUH_HUB; h++) {
        uint8_t addr = (uint8_t)(HUB_FIRST + h);
        if (tuh_mounted(addr) && !hub_polling(addr)) return false;
    }
    return true;
}

static bool ctrl_free(void) {
    if (ctrl_ours) {
        if (!time_reached(ctrl_ours_at)) return false;
        ctrl_ours = false;
    }
    return usbhost_bus_quiet();
}

static void ctrl_started(void) {
    ctrl_ours = true;
    ctrl_ours_at = make_timeout_time_ms(CTRL_OURS_MAX_MS);
}

// Send the next of our requests, if the pipe is free (core 1, from the task)
static void send_requests(void) {
    if (rp_state == RP_WAIT && time_reached(rp_at)) rp_state = RP_ON;
    if (!ctrl_free()) return;
    if ((rp_state == RP_OFF || rp_state == RP_ON) && time_reached(rp_at)) {      // switching a port off / on
        if (!tuh_mounted(rp_hub)) { rp_state = RP_IDLE; return; }
        bool off = rp_state == RP_OFF;
        bool ok = off ? hub_port_clear_feature(rp_hub, rp_port, HUB_FEATURE_PORT_POWER, repower_done, 0)
                      : hub_port_set_feature(rp_hub, rp_port, HUB_FEATURE_PORT_POWER, repower_done, 0);
        if (ok) { rp_state = off ? RP_OFF_SENT : RP_ON_SENT; ctrl_started(); }
        return;
    }
    for (uint8_t dev = 1; dev <= CFG_TUH_DEVICE_MAX; dev++) {           // mice to switch
        if (!switch_pending[dev]) continue;
        uint8_t inst = (uint8_t)__builtin_ctz(switch_pending[dev]);
        if (tuh_hid_set_protocol(dev, inst, HID_PROTOCOL_REPORT)) {
            switch_pending[dev] &= (uint8_t)~(1u << inst);
            ctrl_started();
        }
        return;                                         // (refused: the pipe is busy after all; next time)
    }
    if (keyboard_send_leds()) ctrl_started();           // keyboard LEDs (Caps Lock)
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void usbhost_device_init(void) {
    critical_section_init(&usb_log_lock);
    usb_log_ready = true;
    mouse_init();                                        // before core 1 can report a mouse
    tud_init(BOARD_TUD_RHPORT);
}

void usbhost_init(void) {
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
// TinyUSB host callbacks (core 1, from tuh_task)
// ---------------------------------------------------------------------------

void tuh_mount_cb(uint8_t dev_addr) {
    enum_on = false;
    mounts++;
    {
        uint16_t v = 0, p = 0;
        tuh_vid_pid_get(dev_addr, &v, &p);
        usb_note("device %u set up: %04X:%04X\n", dev_addr, v, p);
    }
    if (dev_addr > CFG_TUH_DEVICE_MAX) return;
    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    devs[dev_addr].used = true;
    devs[dev_addr].vid  = vid;
    devs[dev_addr].pid  = pid;
}

void tuh_umount_cb(uint8_t dev_addr) {
    unmounts++;
    usb_note("device %u removed\n", dev_addr);
    if (dev_addr > CFG_TUH_DEVICE_MAX) return;
    keyboard_detach(dev_addr);
    devs[dev_addr].used = false;
    switch_pending[dev_addr] = 0;
    mouse_detach(dev_addr);
}

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, const uint8_t *desc_report, uint16_t desc_len) {
    uint8_t proto = tuh_hid_interface_protocol(dev_addr, instance);
    if (proto != HID_ITF_PROTOCOL_KEYBOARD) {
        // A mouse (a plain one, or one its report descriptor describes)?
        bool switch_protocol = false;
        if (!mouse_attach(dev_addr, instance, proto, desc_report, desc_len, &switch_protocol)) return;
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(dev_addr, &vid, &pid);
        printf(ANSI_BGREEN "USB mouse connected" ANSI_RESET " (%04X:%04X)\n", vid, pid);
        if (switch_protocol && dev_addr <= CFG_TUH_DEVICE_MAX && instance < 8) {
            switch_pending[dev_addr] |= (uint8_t)(1u << instance);  // switched (and read) once the device is set up
            return;
        }
        if (switch_protocol) mouse_protocol_set(dev_addr, instance, HID_PROTOCOL_BOOT);
        tuh_hid_receive_report(dev_addr, instance);
        return;
    }

    keyboard_attach(dev_addr, instance);
    tuh_hid_receive_report(dev_addr, instance);          // ask for the first report
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance) {
    (void)dev_addr; (void)instance;
}

// A mouse has been switched to its full report format (or refused, and stays in the boot one)
void tuh_hid_set_protocol_complete_cb(uint8_t dev_addr, uint8_t instance, uint8_t protocol) {
    ctrl_ours = false;
    if (mouse_is(dev_addr, instance)) {
        mouse_protocol_set(dev_addr, instance, protocol);
        tuh_hid_receive_report(dev_addr, instance);
    }
}

// The keyboard's LEDs have been set
void tuh_hid_set_report_complete_cb(uint8_t dev_addr, uint8_t instance, uint8_t report_id, uint8_t report_type, uint16_t len) {
    (void)dev_addr; (void)instance; (void)report_id; (void)report_type; (void)len;
    ctrl_ours = false;
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, const uint8_t *report, uint16_t len) {
    if (tuh_hid_interface_protocol(dev_addr, instance) == HID_ITF_PROTOCOL_KEYBOARD) {
        keyboard_report(dev_addr, instance, report, len);
    } else if (mouse_is(dev_addr, instance)) {
        mouse_report(dev_addr, instance, report, len);
    }
    tuh_hid_receive_report(dev_addr, instance);          // and the next one
}

// ---------------------------------------------------------------------------
// Task and console
// ---------------------------------------------------------------------------

void usbhost_task(void) {
    if (!host_started) return;
    task_at_ms = to_ms_since_boot(get_absolute_time());
    tuh_task();
    hub_watch();
    setup_watch();
    setup_outcome();
    send_requests();
    keyboard_task();
    usbdisk_task();
}

static void print_usb(void);

bool usbhost_handle(const char *line) {
    if (strcmp(line, "usb log") == 0) { usb_log_show(); return true; }
    if (strcmp(line, "usb keys") == 0) { keyboard_print_reports(); return true; }
    if (strcmp(line, "usb log clear") == 0) { usb_log_head = 0; usb_log_line_start = true; printf("USB log cleared\n"); return true; }
    if (strncmp(line, "usb ", 4) == 0) {
        printf("Usage: usb             the USB host and what's plugged in\n");
        printf("       usb log         what the USB host has reported (problems, devices\n");
        printf("                       set up and removed); usb log clear empties it\n");
        return true;
    }
    if (strcmp(line, "usb") != 0) return false;
    print_usb();
    return true;
}

// For shredx's Hardware: what's plugged in, one line each
int usbhost_list(char lines[][48], int max) {
    int n = 0;
    for (int a = 1; a <= CFG_TUH_DEVICE_MAX && n < max; a++) {
        if (!devs[a].used) continue;
        bool kb = keyboard_on_device((uint8_t)a), ms = mouse_on_device((uint8_t)a);
        int disk = usbdisk_slot_of_dev((uint8_t)a);
        char what[32] = "";
        if (kb) strcat(what, "Keyboard");
        if (ms) strcat(what, what[0] ? " + mouse" : "Mouse");
        if (disk) snprintf(what + strlen(what), sizeof what - strlen(what), "%sThumb drive", what[0] ? " + " : "");
        if (!what[0]) strcpy(what, "Device");
        if (disk) snprintf(lines[n++], 48, "%s\tUSB %04X:%04X (\\thumb%d)", what, devs[a].vid, devs[a].pid, disk);
        else snprintf(lines[n++], 48, "%s\tUSB %04X:%04X", what, devs[a].vid, devs[a].pid);
    }
    for (int h = 0; h < CFG_TUH_HUB && n < max; h++) {
        uint8_t addr = (uint8_t)(HUB_FIRST + h);
        if (!tuh_mounted(addr)) continue;
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(addr, &vid, &pid);
        snprintf(lines[n++], 48, "USB hub\tUSB %04X:%04X", vid, pid);
    }
    return n;
}

static void print_usb(void) {

    printf("\n================= USB host ==========================================\n");
    printf("Port        : PIO-USB on GPIO%d (D+) / %d (D-), PIO%d/PIO%d, core 1\n",
           PIN_USB_HOST_DP, PIN_USB_HOST_DM, USB_HOST_PIO_TX, USB_HOST_PIO_RX);
    if (host_started) {
        printf("Port power  : %s\n", gpio_get(PIN_USB_HOST_OC) ? "OK"
                                      : ANSI_RED "FAULT (overcurrent reported on GPIO3)" ANSI_RESET);
    }
    printf("Status      : %s\n", host_started ? ANSI_BGREEN "running" ANSI_RESET
                                              : ANSI_YELLOW "not started (core 1 not running?)" ANSI_RESET);
    if (host_started) {
        uint32_t ago = to_ms_since_boot(get_absolute_time()) - task_at_ms;
        if (ago > 200) printf("Core 1      : " ANSI_RED "the USB task hasn't run for %lu ms (core 1 stuck?)" ANSI_RESET "\n", (unsigned long)ago);
    }
    int n = 0;
    for (int a = 1; a <= CFG_TUH_DEVICE_MAX; a++) {
        if (!devs[a].used) continue;
        bool kb = keyboard_on_device((uint8_t)a), ms = mouse_on_device((uint8_t)a);
        int disk = usbdisk_slot_of_dev((uint8_t)a);
        char what[40] = "";
        if (kb) strcat(what, "keyboard");
        if (ms) strcat(what, what[0] ? ", mouse" : "mouse");
        if (disk) snprintf(what + strlen(what), sizeof what - strlen(what), "%sthumb drive (\\thumb%d)", what[0] ? ", " : "", disk);
        printf("Device %d    : %04X:%04X%s%s\n", a, devs[a].vid, devs[a].pid, what[0] ? "  " : "", what);
        n++;
    }
    if (n == 0) printf("Devices     : none\n");
    for (int h = 0; h < CFG_TUH_HUB; h++) {
        uint8_t addr = (uint8_t)(HUB_FIRST + h);
        if (!tuh_mounted(addr)) continue;
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(addr, &vid, &pid);
        printf("Hub         : %04X:%04X (address %u)\n", vid, pid, addr);
    }
    printf("Plug-ins    : %lu set up, %lu removed since start-up\n", (unsigned long)mounts, (unsigned long)unmounts);
    if (repowers) printf("Port resets : %lu (a device that failed to set up was given another go)\n", (unsigned long)repowers);
    {
        extern volatile uint32_t pio_usb_bulk_packets, pio_usb_bulk_frames, pio_usb_bulk_refused;
        uint32_t p = pio_usb_bulk_packets, f = pio_usb_bulk_frames, r = pio_usb_bulk_refused;
        if (p || r) printf("Drive data  : %lu packets in %lu frames (%.1f a frame), %lu refused (busy)\n",
                           (unsigned long)p, (unsigned long)f, f ? (double)p / f : 0.0, (unsigned long)r);
    }
    if (setups_ended) printf("Unanswered  : %lu request%s to a new device ended after %u s\n",
                             (unsigned long)setups_ended, setups_ended == 1 ? "" : "s", SETUP_GIVE_UP_MS / 1000);
    if (enum_stuck) {
        printf("Setup       : " ANSI_RED "stuck (a device couldn't be set up; see 'usb log')" ANSI_RESET "\n");
        printf("              Devices plugged in from now on won't work until a restart\n");
    }
    if (hub_restarts) printf("Hub restarts: %lu (it had stopped reporting plug-ins)\n", (unsigned long)hub_restarts);
    keyboard_status();
    printf("\n");
}
