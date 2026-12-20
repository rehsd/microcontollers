// shredx Hardware: everything on the board and plugged into it, by kind,
// with what each one is doing. Brought up to date every two seconds.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "hardware/clocks.h"
#include "gui.h"
#include "gui_widgets.h"
#include "sysmon.h"
#include "psramctl.h"
#include "credstore.h"
#include "sdcard.h"
#include "usbdisk.h"
#include "usbhost.h"
#include "hdmi.h"
#include "lcd.h"
#include "oled.h"
#include "wm8960.h"
#include "audio.h"
#include "w5500.h"
#include "net.h"
#include "rtc.h"
#include "eeprom.h"
#include "ads1115.h"
#include "seg7.h"
#include "nespad.h"
#include "mouse.h"

#define HW_W        470
#define HW_H        400
#define ROW_H       18
#define HEAD_H      26
#define NAME_X      30
#define DETAIL_X    170
#define ROWS_MAX    48

enum { R_HEAD, R_OK, R_OFF, R_WARN };

typedef struct {
    uint8_t kind;
    const uint8_t *icon;            // headings
    char name[28];
    char detail[56];
} hw_row_t;

typedef struct {
    hw_row_t rows[ROWS_MAX];
    int n, top, ticks, thumb_off;
    bool thumb_drag;
} hw_t;

static gui_win_t *hw_win;

static void head(hw_t *h, const char *name, const uint8_t *icon) {
    if (h->n >= ROWS_MAX) return;
    hw_row_t *r = &h->rows[h->n++];
    r->kind = R_HEAD;
    r->icon = icon;
    snprintf(r->name, sizeof r->name, "%s", name);
    r->detail[0] = '\0';
}

static void item(hw_t *h, int kind, const char *name, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void item(hw_t *h, int kind, const char *name, const char *fmt, ...) {
    if (h->n >= ROWS_MAX) return;
    hw_row_t *r = &h->rows[h->n++];
    r->kind = (uint8_t)kind;
    r->icon = NULL;
    snprintf(r->name, sizeof r->name, "%s", name);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->detail, sizeof r->detail, fmt, ap);
    va_end(ap);
}

static void size_text(char *out, int n, uint64_t bytes) {
    if (bytes >= 1000000000ull) snprintf(out, (size_t)n, "%.1f GB", (double)bytes / 1e9);
    else snprintf(out, (size_t)n, "%lu MB", (unsigned long)(bytes / 1000000ull));
}

static void gather(hw_t *h) {
    char t[64];
    h->n = 0;

    head(h, "Processor", icon_hardware16);
    sysinfo_chip_text(t, sizeof t);
    item(h, R_OK, "Chip", "%s", t);
    item(h, R_OK, "Cores", "2x Arm Cortex-M33 at %lu MHz", (unsigned long)(clock_get_hz(clk_sys) / 1000000u));
    float c = sysinfo_read_temp_c();
    item(h, R_OK, "Temperature", "%.1f C (%.0f F)", (double)c, (double)(c * 9.0f / 5.0f + 32.0f));

    head(h, "Memory", icon_sysmon16);
    item(h, R_OK, "SRAM", "520 KB, on the chip");
    item(h, R_OK, "Flash", "%lu MB (QSPI)", (unsigned long)(PICO_FLASH_SIZE_BYTES >> 20));
    if (psramctl_ready())
        item(h, R_OK, "PSRAM", "%u MB at %lu MHz (QSPI)", (unsigned)(psramctl_size() >> 20),
             (unsigned long)(psramctl_clock_hz() / 1000000u));
    else item(h, R_OFF, "PSRAM", "not found");
    {   // (shred OS's records sit at the top of it: from the credentials' (the lowest) to the end)
        unsigned used = EEPROM_SIZE - CREDSTORE_EEPROM_ADDR;
        if (eeprom_present())
            item(h, R_OK, "EEPROM", "AT24C32, 4 KB (I2C 0x%02X): %u.%u KB used, settings", EEPROM_ADDR, used / 1024, (used % 1024) * 10 / 1024);
        else item(h, R_OFF, "EEPROM", "not found (I2C 0x%02X)", EEPROM_ADDR);
    }

    head(h, "Storage", icon_folder16);
    if (sdcard_present() && sdcard_sectors()) {
        size_text(t, sizeof t, (uint64_t)sdcard_sectors() * 512u);
        item(h, R_OK, "SD card", "%s (\\)", t);
    } else item(h, R_OFF, "SD card", "no card");
    for (int s = 1; s <= 2; s++) {
        char nm[16];
        snprintf(nm, sizeof nm, "Thumb drive %d", s);
        uint32_t sec = usbdisk_status(s - 1) == 0 ? usbdisk_sectors(s - 1) : 0;      // (slots count from 0)
        if (sec) { size_text(t, sizeof t, (uint64_t)sec * 512u); item(h, R_OK, nm, "%s (\\thumb%d)", t, s); }
        else item(h, R_OFF, nm, "none plugged in");
    }

    head(h, "Displays", icon_image16);
    if (hdmi_connected()) {
        const char *m = hdmi_monitor_name();
        item(h, R_OK, "HDMI", "%s, 640x480 %s", m ? m : "monitor", hdmi_signal_is_hdmi() ? "HDMI" : "DVI");
    } else item(h, R_OFF, "HDMI", "no monitor connected");
    item(h, lcd_ready() ? R_OK : R_OFF, "LCD", lcd_ready() ? "ILI9341 2.8\" %ux%u (SPI)" : "not set up",
         (unsigned)lcd_width(), (unsigned)lcd_height());
    item(h, oled_present() ? R_OK : R_OFF, "OLED", oled_present() ? "SSD1306 128x64 (I2C 0x%02X)" : "not found (I2C 0x%02X)", OLED_ADDR);
    item(h, seg7_present() ? R_OK : R_OFF, "7-segment", seg7_present() ? "2 digits on the MCP23S17 (SPI)" : "MCP23S17 not found");

    head(h, "Sound", icon_about16);
    item(h, wm8960_present() ? R_OK : R_OFF, "Codec", wm8960_present() ? "WM8960, headphones and speaker (I2S)" : "WM8960 not found");
    item(h, R_OK, "Buzzer", "piezo on GPIO%d", BUZZER_PIN);

    head(h, "Network", icon_settings16);
    if (w5500_present()) {
        uint8_t ip[4], mask[4], gw[4], mac[6];
        w5500_get_ip(ip, mask, gw);
        net_get_mac(mac);
        if (w5500_link_up())
            item(h, R_OK, "Ethernet", "W5500, link %s %s, %u.%u.%u.%u", w5500_link_100m() ? "100M" : "10M",
                 w5500_link_full_duplex() ? "full" : "half", ip[0], ip[1], ip[2], ip[3]);
        else item(h, R_WARN, "Ethernet", "W5500, no cable / link down");
        item(h, R_OK, "MAC address", "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else item(h, R_OFF, "Ethernet", "W5500 not found");

    head(h, "USB and controllers", icon_terminal16);
    static char __uninitialized_psram("gui_hwinfo") lines[12][48];
    int nu = usbhost_list(lines, 12);
    if (!nu) item(h, R_OFF, "USB", "nothing plugged in");
    for (int i = 0; i < nu; i++) {                         // "Keyboard\tUSB 413C:2003"
        char *tab = strchr(lines[i], '\t');
        if (tab) *tab = '\0';
        item(h, R_OK, lines[i], "%s", tab ? tab + 1 : "");
    }
    uint8_t b[NESPAD_COUNT];
    bool on[NESPAD_COUNT];
    nespad_read(b, on);
    for (int i = 0; i < NESPAD_COUNT && i < 2; i++) {
        char nm[20];
        snprintf(nm, sizeof nm, "NES controller %d", i + 1);
        item(h, on[i] ? R_OK : R_OFF, nm, on[i] ? "connected" : "not connected");
    }

    head(h, "Clock and sensors", icon_about16);
    rtc_datetime_t now;
    float amb;
    if (rtc_present() && rtc_get(&now)) {
        bool lost = rtc_lost_power();
        if (rtc_temperature(&amb))
            item(h, lost ? R_WARN : R_OK, "Real-time clock", "DS3231 (I2C 0x%02X)%s, %.1f C inside", RTC_ADDR,
                 lost ? ", time lost" : "", (double)amb);
        else item(h, lost ? R_WARN : R_OK, "Real-time clock", "DS3231 (I2C 0x%02X)%s", RTC_ADDR, lost ? ", time lost" : "");
    } else item(h, R_OFF, "Real-time clock", "DS3231 not found");
    item(h, ads1115_present() ? R_OK : R_OFF, "ADC", ads1115_present() ? "ADS1115 (I2C 0x%02X): 5V0 and 3V3" : "ADS1115 not found (I2C 0x%02X)",
         ADS1115_ADDR);
}

static int content_h(const hw_t *h) {
    int y = 6;
    for (int i = 0; i < h->n; i++) y += h->rows[i].kind == R_HEAD ? HEAD_H : ROW_H;
    return y + 6;
}

static void clamp(gui_win_t *w, hw_t *h) {
    int max = content_h(h) - w->client.h;
    if (h->top > max) h->top = max;
    if (h->top < 0) h->top = 0;
}

static void hw_paint(gui_win_t *w) {
    hw_t *h = w->data;
    if (!h) return;
    clamp(w, h);
    gfx_surf_t *s = &w->client;
    int total = content_h(h), vw = total > s->h ? s->w - GW_SCROLL_W : s->w;
    gfx_surf_t v = gfx_sub(s, 0, 0, vw, s->h);
    gfx_fill(&v, 0, 0, v.w, v.h, GUI_C_WINDOW);
    int y = 6 - h->top;
    for (int i = 0; i < h->n; i++) {
        const hw_row_t *r = &h->rows[i];
        int rh = r->kind == R_HEAD ? HEAD_H : ROW_H;
        if (y + rh > 0 && y < v.h) {
            if (r->kind == R_HEAD) {
                gfx_fill(&v, 6, y + 4, v.w - 12, HEAD_H - 6, GUI_C_FACE);
                if (r->icon) gfx_icon(&v, 10, y + 5 + (HEAD_H - 6 - 16) / 2, r->icon, 16);
                gfx_text(&v, NAME_X + 2, y + 4 + (HEAD_H - 6 - font_ui_bold.h) / 2, &font_ui_bold, r->name, GUI_C_TEXT, GFX_NONE, 0);
            } else {
                uint8_t dot = r->kind == R_OK ? VIDEO_RGB(0, 182, 0) : r->kind == R_WARN ? VIDEO_RGB(255, 146, 0)
                                                                        : VIDEO_RGB(182, 182, 170);
                gfx_fill(&v, NAME_X - 12, y + (ROW_H - 6) / 2, 6, 6, dot);
                gfx_text(&v, NAME_X, y + (ROW_H - font_ui.h) / 2, &font_ui, r->name, GUI_C_TEXT, GFX_NONE, DETAIL_X - NAME_X - 6);
                gfx_text(&v, DETAIL_X, y + (ROW_H - font_ui.h) / 2, &font_ui, r->detail,
                         r->kind == R_OFF ? GUI_C_TEXT_DIM : GUI_C_TEXT, GFX_NONE, v.w - DETAIL_X - 6);
            }
        }
        y += rh;
    }
    if (vw < s->w) gw_vscroll_paint(s, vw, 0, s->h, total, s->h, h->top);
}

static void scroll_to(gui_win_t *w, hw_t *h, int top) {
    int was = h->top;
    h->top = top;
    clamp(w, h);
    if (h->top != was) gui_window_repaint(w);
}

static bool hw_event(gui_win_t *w, const gui_event_t *e) {
    hw_t *h = w->data;
    if (!h) return false;
    int total = content_h(h), page = w->client.h - 40;
    bool bar = total > w->client.h;
    switch (e->type) {
        case GUI_EV_TICK:
            if (++h->ticks >= 40) { h->ticks = 0; gather(h); gui_window_repaint(w); }     // every 2 seconds
            return true;
        case GUI_EV_WHEEL:
            scroll_to(w, h, h->top - e->wheel * 3 * ROW_H);
            return true;
        case GUI_EV_KEY:
            if (e->key == HID_KEY_ARROW_DOWN) scroll_to(w, h, h->top + ROW_H);
            else if (e->key == HID_KEY_ARROW_UP) scroll_to(w, h, h->top - ROW_H);
            else if (e->key == HID_KEY_PAGE_DOWN || e->key == HID_KEY_SPACE) scroll_to(w, h, h->top + page);
            else if (e->key == HID_KEY_PAGE_UP) scroll_to(w, h, h->top - page);
            else if (e->key == HID_KEY_HOME) scroll_to(w, h, 0);
            else if (e->key == HID_KEY_END) scroll_to(w, h, total);
            else if (e->key == HID_KEY_F5) { gather(h); gui_window_repaint(w); }
            else return false;
            return true;
        case GUI_EV_MOUSE_DOWN:
            if (bar && e->x >= w->client.w - GW_SCROLL_W) {
                int off = 0, hit = gw_vscroll_hit(e->y, w->client.h, total, w->client.h, h->top, &off);
                if (hit == 0) { h->thumb_drag = true; h->thumb_off = off; }
                else scroll_to(w, h, h->top + (hit == -1 ? -ROW_H : hit == 1 ? ROW_H : hit == -2 ? -page : page));
            }
            return true;
        case GUI_EV_MOUSE_MOVE:
            if (h->thumb_drag) scroll_to(w, h, gw_vscroll_drag(e->y, w->client.h, total, w->client.h, h->thumb_off));
            return true;
        case GUI_EV_MOUSE_UP:
            h->thumb_drag = false;
            return true;
        case GUI_EV_RESIZE:
            return true;
    }
    return false;
}

static void hw_destroy(gui_win_t *w) {
    gui_free(w->data);
    if (hw_win == w) hw_win = NULL;
}

void gui_hwinfo_open(void) {
    if (hw_win) { gui_window_show(hw_win); return; }
    hw_t *h = gui_alloc(sizeof *h);
    if (!h) { gui_message("Hardware", "Not enough memory."); return; }
    memset(h, 0, sizeof *h);
    gather(h);
    gui_win_t *w = gui_window_new("Hardware", icon_hardware16, HW_W, HW_H, GUI_WIN_NORMAL);
    if (!w) { gui_free(h); return; }
    w->data = h;
    w->paint = hw_paint;
    w->event = hw_event;
    w->destroy = hw_destroy;
    w->ticks = true;
    w->min_w = 300;
    w->min_h = 120;
    hw_win = w;
    gui_window_repaint(w);
}
