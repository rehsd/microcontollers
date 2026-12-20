// shredx Settings: the board's settings in one window, on six tabs. Each
// change takes effect and is saved at once, except a new address, which
// waits for Apply, and the Advanced tab's, which are applied together after a
// warning (a new PSRAM speed on trial: settings.c). The same
// settings have console commands:
//
//   General   Pointer speed     'mouse speed N'        (mouse.c, 0x0E40)
//             Time zone, DST    'ntp zone H RULE'      (ntp.c, 0x0F38)
//   Network   Address           'net dhcp', 'net ip'   (net.c, \CONFIG\NETWORK.CFG)
//   Services  Start / Stop      'telnet on', 'ftp on', 'web on https', 'ssh on'
//             Password          'telnet passwd' ...    (pwstore.c, each its own record)
//             Autostart         'autostart NAME on'    (settings.c, 0x0E38)
//   Advanced  PSRAM speed       'psram speed ...'      (psramctl.c + settings.c, 0x0E38)
//             W5500 SPI speed   'net spi MHZ'          (net.c + settings.c, 0x0E38)
//
// Starting and stopping run the console commands with their output caught
// (console_capture_begin), and the window shows the first line of it.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "gui.h"
#include "remote.h"
#include "gui_widgets.h"
#include "console.h"
#include "mouse.h"
#include "ntp.h"
#include "net.h"
#include "w5500.h"
#include "psramctl.h"
#include "settings.h"
#include "pwstore.h"
#include "telnetd.h"
#include "ftpd.h"
#include "httpd.h"
#include "sshd.h"
#include "login.h"
#include "backup.h"
#include "sched.h"
#include "blank.h"
#include "sdcard.h"
#include "psramctl.h"

#define SW_W        460
#define TAB_H       30          // the tabs along the top
#define TAB_W       72
#define ROW_H       28
#define HEAD_H      26
#define TOP         (TAB_H + 8)
#define LABEL_X     28
#define VALUE_X     160
#define STATUS_H    22
#define BTN_W       30
#define BTN_H       24

enum { TAB_GENERAL, TAB_NETWORK, TAB_SERVICES, TAB_SECURITY, TAB_BACKUP, TAB_ADVANCED, NTABS };
static const char *const tab_names[NTABS] = { "General", "Network", "Services", "Security", "Backup", "Advanced" };

enum {
    R_MOUSE, R_BLANK, R_SLEEP, R_ZONE, R_DST, R_PSRAM,        // General
    R_SPI, R_LINK, R_NOW, R_USE, R_IP, R_MASK, R_GW, R_DNS, R_APPLY,    // Network
    R_TELNET, R_FTP, R_WEB, R_WEBHOW, R_SSH,                            // Services
    R_LOGIN, R_LOGINPW, R_IDLE, R_REMOTE,                               // Security
    R_BKLAST, R_BKUSB, R_BKWEB, R_BKNIGHT, R_BKCMD,                     // Backup
    R_SDSPEED, R_HANG, R_ADVBTN,                                        // Advanced (with R_PSRAM, R_SPI)
    NROWS
};

// What each tab shows, top to bottom: section titles (row -1) and rows
static const struct { int tab, row; const char *text; } items[] = {
    { TAB_GENERAL,  -1, "Mouse" },          { TAB_GENERAL,  R_MOUSE,  "Pointer speed" },
    { TAB_GENERAL,  -1, "Screen" },         { TAB_GENERAL,  R_BLANK,  "Blank after" },
                                            { TAB_GENERAL,  R_SLEEP,  "When blank" },
    { TAB_GENERAL,  -1, "Clock" },          { TAB_GENERAL,  R_ZONE,   "Time zone" },
                                            { TAB_GENERAL,  R_DST,    "Daylight saving" },


    { TAB_NETWORK,  -1, "W5500" },          { TAB_NETWORK,  R_LINK,   "Link" },
    { TAB_NETWORK,  -1, "Address" },        { TAB_NETWORK,  R_NOW,    "In use" },
                                            { TAB_NETWORK,  R_USE,    "Get it from" },
                                            { TAB_NETWORK,  R_IP,     "IP address" },
                                            { TAB_NETWORK,  R_MASK,   "Subnet mask" },
                                            { TAB_NETWORK,  R_GW,     "Gateway" },
                                            { TAB_NETWORK,  R_DNS,    "DNS server" },
                                            { TAB_NETWORK,  R_APPLY,  "" },

    { TAB_SERVICES, -1, "Telnet: a console (port 23, not encrypted)" },     { TAB_SERVICES, R_TELNET, "" },
    { TAB_SERVICES, -1, "FTP: files in \\ftproot (port 21, not encrypted)" }, { TAB_SERVICES, R_FTP, "" },
    { TAB_SERVICES, -1, "Web: status, files and a console in a browser" },  { TAB_SERVICES, R_WEB, "" },
                                                                             { TAB_SERVICES, R_WEBHOW, "Starts as" },
    { TAB_SERVICES, -1, "SSH: a console and SFTP, encrypted (port 22)" },   { TAB_SERVICES, R_SSH, "" },

    { TAB_SECURITY, -1, "Console login: the USB serial port and this screen" },
                                            { TAB_SECURITY, R_LOGIN,   "Login" },
                                            { TAB_SECURITY, R_LOGINPW, "Password" },
                                            { TAB_SECURITY, R_IDLE,    "Lock when idle" },
    { TAB_SECURITY, -1, "Web page: this screen's keyboard and mouse (HTTPS)" },
                                            { TAB_SECURITY, R_REMOTE,  "Remote control" },

    { TAB_ADVANCED, -1, "Speeds (changed only when applied)" },
                                            { TAB_ADVANCED, R_PSRAM,  "PSRAM" },
                                            { TAB_ADVANCED, R_SPI,    "Network (W5500)" },
                                            { TAB_ADVANCED, R_SDSPEED, "SD card" },
    { TAB_ADVANCED, -1, "If the board stops responding" },
                                            { TAB_ADVANCED, R_HANG,   "Restart it" },
                                            { TAB_ADVANCED, R_ADVBTN, "" },
    { TAB_BACKUP,   -1, "Backups of the SD card" },
                                            { TAB_BACKUP,   R_BKLAST,  "Last backup" },
                                            { TAB_BACKUP,   R_BKUSB,   "Thumb drive" },
                                            { TAB_BACKUP,   R_BKWEB,   "Web download" },
    { TAB_BACKUP,   -1, "Nightly backup (a scheduled task)" },
                                            { TAB_BACKUP,   R_BKNIGHT, "Nightly" },
                                            { TAB_BACKUP,   R_BKCMD,   "Runs" },
};

// Lock when idle: the steps offered (minutes, 0: never)
static const uint8_t idle_steps[] = { 0, 1, 2, 5, 10, 15, 30, 60, 120, 240 };
#define NIDLE ((int)(sizeof idle_steps / sizeof idle_steps[0]))

// The nightly backup's task, and its command word for finding it
#define NIGHTLY_TASK    "2:00am daily backup thumb1 /y"
#define NIGHTLY_WORD    "backup"
#define PW_LOGIN        NSV                 // pw_for: the console password
#define NITEMS ((int)(sizeof items / sizeof items[0]))

// The services, in the order of their rows
enum { SV_TELNET, SV_FTP, SV_WEB, SV_SSH, NSV };
static const int sv_row[NSV] = { R_TELNET, R_FTP, R_WEB, R_SSH };
static const int sv_bit[NSV] = { SVC_TELNET, SVC_FTP, SVC_WEB, SVC_SSH };
static const char *const sv_cmd[NSV] = { "telnet", "ftp", "web", "ssh" };
static const char *const sv_title[NSV] = { "Telnet", "FTP", "Web", "SSH" };

// The W5500 speeds offered: 126 MHz divided by an even number
static const uint32_t w5500_speeds[] = { 10500000, 15750000, 21000000, 31500000 };
#define NSPEEDS ((int)(sizeof w5500_speeds / sizeof w5500_speeds[0]))

typedef struct {
    gw_form_t form;
    int tab;
    int ticks;
    // General and Network
    gw_t *minus[NROWS], *plus[NROWS];       // - and + (or one "Change" button in minus)
    gw_t *ip, *mask, *gw, *dns, *apply;
    bool want_static;                       // the "Get it from" choice, until Apply
    // Services
    gw_t *startstop[NSV], *passwd[NSV], *autostart[NSV];
    int pw_for;                             // the service the password dialog is for
    char status[120];
    // Advanced: what's chosen, applied only with Apply... (and a confirmation)
    int adv_psram, adv_spi, adv_sd, adv_hang;
    gw_t *adv_apply, *adv_undo;
} sw_t;

static gui_win_t *sw_win;
static int row_tab[NROWS];

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

// Top of a row on its tab (below its section's title)
static int row_y(int row) {
    int tab = row_tab[row], y = TOP;
    bool first = true;
    for (int i = 0; i < NITEMS; i++) {
        if (items[i].tab != tab) continue;
        if (items[i].row < 0) { y += first ? HEAD_H : HEAD_H + 6; first = false; continue; }
        if (items[i].row == row) return y;
        y += ROW_H;
    }
    return y;
}

static int tab_h(int tab) {
    int y = TOP;
    bool first = true;
    for (int i = 0; i < NITEMS; i++) {
        if (items[i].tab != tab) continue;
        y += items[i].row < 0 ? (first ? HEAD_H : HEAD_H + 6) : ROW_H;
        if (items[i].row < 0) first = false;
    }
    return y + 6;
}

static int content_h(void) {
    int h = 0;
    for (int t = 0; t < NTABS; t++) if (tab_h(t) > h) h = tab_h(t);
    return h;
}

static void place(gw_t *g, int x, int y, int w) { if (g) g->r = gfx_rect(x, y, w, BTN_H); }

static void place_widgets(gui_win_t *w, sw_t *s) {
    int right = w->client.w - 16;
    for (int r = 0; r < NROWS; r++) {
        if (!s->minus[r]) continue;
        int y = row_y(r) + (ROW_H - BTN_H) / 2;
        if (!s->plus[r]) place(s->minus[r], right - 70, y, 70);         // a "Change" button
        else {
            place(s->minus[r], right - 2 * BTN_W - 4, y, BTN_W);
            place(s->plus[r], right - BTN_W, y, BTN_W);
        }
    }
    gw_t *boxes[4] = { s->ip, s->mask, s->gw, s->dns };
    for (int i = 0; i < 4; i++) place(boxes[i], VALUE_X, row_y(R_IP + i) + (ROW_H - BTN_H) / 2, 150);
    place(s->apply, right - 80, row_y(R_APPLY) + (ROW_H - BTN_H) / 2, 80);
    place(s->adv_apply, right - 80, row_y(R_ADVBTN) + (ROW_H - BTN_H) / 2, 80);
    place(s->adv_undo, right - 80 - 4 - 104, row_y(R_ADVBTN) + (ROW_H - BTN_H) / 2, 104);
    for (int i = 0; i < NSV; i++) {
        int y = row_y(sv_row[i]) + (ROW_H - BTN_H) / 2;
        place(s->autostart[i], right - 116, y, 116);
        place(s->passwd[i], right - 116 - 4 - 84, y, 84);
        place(s->startstop[i], right - 116 - 4 - 84 - 4 - 56, y, 56);
    }
}

// The widgets of the tab showing, and none of the others'
static void show_tab(sw_t *s) {
    for (int i = 0; i < s->form.n; i++) {
        gw_t *g = s->form.g[i];
        g->visible = (int)(intptr_t)g->user >> 8 == s->tab;
    }
    if (s->form.focus && !s->form.focus->visible) s->form.focus = NULL;
    s->form.hot = s->form.capture = NULL;
}

// ---------------------------------------------------------------------------
// What the rows say
// ---------------------------------------------------------------------------

static bool sv_on(int i) {
    switch (i) {
        case SV_TELNET: return telnetd_running();
        case SV_FTP:    return ftpd_running();
        case SV_WEB:    return httpd_mode() != 0;
        default:        return sshd_running();
    }
}

static bool sv_has_password(int i) {
    switch (i) {
        case SV_TELNET: return telnetd_iterations() != 0;
        case SV_FTP:    return ftpd_iterations() != 0;
        case SV_WEB:    return httpd_iterations() != 0;
        default:        return sshd_iterations() != 0;
    }
}

static const char *web_how_text(int how) {
    return how == WEB_HOW_HTTP ? "HTTP (port 80, not encrypted)"
         : how == WEB_HOW_BOTH ? "HTTPS and HTTP (443 and 80)" : "HTTPS (port 443, encrypted)";
}

static void ipfmt(char *out, size_t n, const uint8_t ip[4]) { snprintf(out, n, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]); }

static int w5500_index(void);
static sw_t *adv_s(void) { return sw_win ? sw_win->data : NULL; }
static const char *psram_name(int sp) { return sp == PSRAM_SPEED_RATED ? "84 MHz (within its rating)" : "126 MHz (fast)"; }
static const char *hang_name(int i) {
    static const char *const t[ADV_HANG_N] = { "Never", "After 30 seconds", "After 60 seconds", "After 2 minutes" };
    return t[i >= 0 && i < ADV_HANG_N ? i : 0];
}
static bool adv_changed(const sw_t *s) {
    return s && (s->adv_psram != settings_psram_speed() || (w5500_present() && s->adv_spi != w5500_index()) ||
                 s->adv_sd != settings_sd_speed() || s->adv_hang != settings_hang());
}

static void value_text(int row, char *out, size_t n) {
    int q, rule;
    net_info_t ni;
    switch (row) {
        case R_BLANK: {
            int m = blank_minutes();
            if (m) snprintf(out, n, "%d minute%s", m, m == 1 ? "" : "s");
            else snprintf(out, n, "Never");
            break;
        }
        case R_SLEEP:
            snprintf(out, n, "%s", blank_sleep() ? "Signal off: the monitor sleeps" : "Black picture, signal on");
            break;
        case R_MOUSE: {
            int sp = mouse_get_speed();
            snprintf(out, n, "%d%s", sp, sp == 8 ? " (one to one)" : sp < 8 ? " (slower)" : " (faster)");
            break;
        }
        case R_ZONE:
            ntp_get_zone(&q, NULL);
            snprintf(out, n, "UTC%c%d:%02d", q < 0 ? '-' : '+', abs(q) / 4, abs(q) % 4 * 15);
            break;
        case R_DST:
            ntp_get_zone(NULL, &rule);
            snprintf(out, n, "%s", rule == 1 ? "US rules" : rule == 2 ? "EU rules" : "None");
            break;
        case R_PSRAM: if (adv_s() && adv_s()->tab == TAB_ADVANCED) {
            sw_t *s = adv_s();
            if (!psramctl_ready()) { snprintf(out, n, "No PSRAM found"); break; }
            if (s->adv_psram != settings_psram_speed()) snprintf(out, n, "%s  (now %s)", psram_name(s->adv_psram), psram_name(settings_psram_speed()));
            else snprintf(out, n, "%s", psram_name(psramctl_speed_in_use()));
            break;
        } else {
            int saved = settings_psram_speed(), now = psramctl_speed_in_use();
            if (!psramctl_ready()) snprintf(out, n, "No PSRAM found");
            else if (saved == now)
                snprintf(out, n, "%lu MHz (%s)", (unsigned long)(psramctl_clock_hz() / 1000000),
                         now == PSRAM_SPEED_RATED ? "within its rating" : "fast");
            else snprintf(out, n, "%s after restart", saved == PSRAM_SPEED_RATED ? "84 MHz" : "126 MHz");
            break;
        }
        case R_SPI:
            if (adv_s() && w5500_present() && adv_s()->adv_spi != w5500_index()) {
                snprintf(out, n, "%.2f MHz  (now %.2f)", w5500_speeds[adv_s()->adv_spi] / 1e6, w5500_spi_actual_hz() / 1e6);
                break;
            }
            if (!w5500_present()) snprintf(out, n, "W5500 not found");
            else snprintf(out, n, "%.2f MHz%s", w5500_spi_actual_hz() / 1e6, settings_w5500_hz() ? "" : " (default)");
            break;
        case R_LINK:
            net_get_info(&ni);
            if (!ni.found) snprintf(out, n, "W5500 not found");
            else snprintf(out, n, "%s, MAC %02X:%02X:%02X:%02X:%02X:%02X", !ni.link ? "Down" : ni.link_100m ? "100 Mbps" : "10 Mbps",
                          ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
            break;
        case R_NOW: {
            net_get_info(&ni);
            if (!ni.have_ip) { snprintf(out, n, "No address (%s)", ni.how); break; }
            char ip[16];
            ipfmt(ip, sizeof ip, ni.ip);
            snprintf(out, n, "%s/%d (%s)", ip, net_mask_bits(ni.mask), ni.how);
            break;
        }
        case R_USE: {
            sw_t *s = sw_win ? sw_win->data : NULL;
            snprintf(out, n, "%s", s && s->want_static ? "A static address (below)" : "DHCP");
            break;
        }
        case R_WEBHOW: snprintf(out, n, "%s", web_how_text(settings_web_how())); break;
        case R_TELNET: case R_FTP: case R_WEB: case R_SSH: {
            int i = row == R_TELNET ? SV_TELNET : row == R_FTP ? SV_FTP : row == R_WEB ? SV_WEB : SV_SSH;
            if (sv_on(i)) {
                if (i == SV_WEB) {
                    int m = httpd_mode();
                    snprintf(out, n, "On: %s", m == (WEB_HTTP | WEB_HTTPS) ? "HTTPS + HTTP" : m == WEB_HTTPS ? "HTTPS" : "HTTP");
                } else snprintf(out, n, "On");
            } else snprintf(out, n, "%s", sv_has_password(i) ? "Off" : "Off, no password");
            break;
        }
        case R_LOGIN:
            snprintf(out, n, "%s", login_enabled() ? "On" : login_password_set() ? "Off" : "Off (set a password first)");
            break;
        case R_REMOTE: {
            uint8_t ip[4];
            if (!remote_allowed()) snprintf(out, n, "Off");
            else if (remote_holder(ip)) snprintf(out, n, "On, in use from %u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
            else snprintf(out, n, "On (HTTPS only)");
            break;
        }
        case R_LOGINPW:
            if (login_password_set()) snprintf(out, n, "Set (%lu iterations)", (unsigned long)login_iterations());
            else snprintf(out, n, "None");
            break;
        case R_IDLE: {
            int m = login_idle_minutes();
            if (!m) snprintf(out, n, "Never");
            else snprintf(out, n, "After %d minute%s%s", m, m == 1 ? "" : "s", login_enabled() ? "" : " (login off)");
            break;
        }
        case R_BKLAST: {
            uint32_t t = backup_last_time();
            if (!t) { snprintf(out, n, "None yet"); break; }
            static const char *const mon[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
            int mo = (int)(t >> 21 & 15), h = (int)(t >> 11 & 31);
            snprintf(out, n, "%s %lu, %lu  %d:%02lu %s", mon[(mo >= 1 && mo <= 12) ? mo - 1 : 0], (unsigned long)(t >> 16 & 31),
                     (unsigned long)(1980 + (t >> 25)), h % 12 ? h % 12 : 12, (unsigned long)(t >> 5 & 63), h < 12 ? "AM" : "PM");
            break;
        }
        case R_BKUSB: case R_BKWEB: {
            uint32_t r = row == R_BKUSB ? backup_usb_rate() : backup_web_rate();
            if (r) snprintf(out, n, "%lu KB/s (the last whole one)", (unsigned long)(r / 1024));
            else snprintf(out, n, "Not measured yet");
            break;
        }
        case R_BKNIGHT: case R_BKCMD: {
            char t[100];
            if (!sched_find(NIGHTLY_WORD, t, sizeof t)) { snprintf(out, n, row == R_BKNIGHT ? "Off" : "-"); break; }
            char *colon = strstr(t, ": ");                 // "2:00 AM daily: backup thumb1 /y"
            if (!colon) { snprintf(out, n, "%s", t); break; }
            *colon = '\0';
            if (row == R_BKNIGHT) snprintf(out, n, "On: %s", t);
            else snprintf(out, n, "%s", colon + 2);
            break;
        }
        case R_SDSPEED: {
            sw_t *s = adv_s();
            int i = s ? s->adv_sd : settings_sd_speed();
            if (i != settings_sd_speed()) snprintf(out, n, "%.1f MHz  (now %.1f)", settings_sd_speed_hz(i) / 1e6, sdcard_speed_hz() / 1e6);
            else snprintf(out, n, "%.1f MHz%s", sdcard_speed_hz() / 1e6, i == 0 ? " (default)" : "");
            break;
        }
        case R_HANG: {
            sw_t *s = adv_s();
            int i = s ? s->adv_hang : settings_hang();
            snprintf(out, n, "%s%s", hang_name(i), i != settings_hang() ? "  (changed)" : i ? " without a sign of life" : "");
            break;
        }
        case R_ADVBTN: {
            sw_t *s = adv_s();
            snprintf(out, n, "%s", adv_changed(s) ? "Changes not applied yet" : "");
            break;
        }
        default: out[0] = '\0';
    }
}

// The buttons' captions that follow the state
static void refresh_captions(sw_t *s) {
    for (int i = 0; i < NSV; i++) {
        if (!s->startstop[i]) continue;
        const char *ss = sv_on(i) ? "Stop" : "Start";
        if (strcmp(s->startstop[i]->text, ss)) gw_set_text(s->startstop[i], ss);
        const char *pw = sv_has_password(i) ? "Password..." : "Set password";
        if (strcmp(s->passwd[i]->text, pw)) gw_set_text(s->passwd[i], pw);
        const char *as = (settings_services() & sv_bit[i]) ? "Autostart: On" : "Autostart: Off";
        if (strcmp(s->autostart[i]->text, as)) gw_set_text(s->autostart[i], as);
    }
    bool st = s->want_static;
    gw_t *boxes[4] = { s->ip, s->mask, s->gw, s->dns };
    for (int i = 0; i < 4; i++) if (boxes[i]) boxes[i]->enabled = st;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

static void paint_tabs(gfx_surf_t *c, int cur) {
    gfx_fill(c, 0, 0, c->w, TAB_H, GUI_C_FACE);
    gfx_fill(c, 0, TAB_H - 1, c->w, 1, GUI_C_FRAME);
    for (int t = 0; t < NTABS; t++) {
        int x = 8 + t * (TAB_W + 2), y = t == cur ? 4 : 7;
        int h = TAB_H - y - (t == cur ? 0 : 1);
        gfx_fill(c, x, y, TAB_W, h, t == cur ? GUI_C_WINDOW : GUI_C_FACE);
        gfx_frame(c, x, y, TAB_W, h + (t == cur ? 1 : 0), GUI_C_FRAME);
        if (t == cur) gfx_fill(c, x + 1, TAB_H - 1, TAB_W - 2, 1, GUI_C_WINDOW);       // open into the page
        const gfx_font_t *f = t == cur ? &font_ui_bold : &font_ui;
        gfx_text(c, x + (TAB_W - gfx_text_width(f, tab_names[t])) / 2, y + (h - f->h) / 2, f, tab_names[t],
                 GUI_C_TEXT, GFX_NONE, 0);
    }
}

static void sw_paint(gui_win_t *w) {
    sw_t *s = w->data;
    gfx_surf_t *c = &w->client;
    gfx_fill(c, 0, 0, c->w, c->h, GUI_C_WINDOW);
    paint_tabs(c, s->tab);
    refresh_captions(s);
    place_widgets(w, s);
    bool first = true;
    int y = TOP;
    for (int i = 0; i < NITEMS; i++) {
        if (items[i].tab != s->tab) continue;
        if (items[i].row < 0) {
            if (!first) y += 6;
            first = false;
            gfx_fill(c, 8, y + 2, c->w - 16, HEAD_H - 4, GUI_C_FACE);
            gfx_text(c, 14, y + 2 + (HEAD_H - 4 - font_ui_bold.h) / 2, &font_ui_bold, items[i].text, GUI_C_TEXT, GFX_NONE, c->w - 28);
            y += HEAD_H;
            continue;
        }
        int r = items[i].row, ty = y + (ROW_H - font_ui.h) / 2;
        y += ROW_H;
        if (r >= R_IP && r <= R_APPLY && r != R_APPLY) {           // a text box: just the label
            gfx_text(c, LABEL_X, ty, &font_ui, items[i].text, GUI_C_TEXT, GFX_NONE, VALUE_X - LABEL_X - 6);
            continue;
        }
        if (r == R_APPLY) continue;
        char v[80];
        value_text(r, v, sizeof v);
        int vx = items[i].text[0] ? VALUE_X : LABEL_X;              // service rows: no label
        int limit = c->w - 16 - vx - 8;
        if (s->minus[r]) limit = s->minus[r]->r.x - vx - 8;
        for (int k = 0; k < NSV; k++) if (sv_row[k] == r && s->startstop[k]) limit = s->startstop[k]->r.x - vx - 8;
        if (items[i].text[0]) gfx_text(c, LABEL_X, ty, &font_ui, items[i].text, GUI_C_TEXT, GFX_NONE, VALUE_X - LABEL_X - 6);
        bool on = (r == R_TELNET || r == R_FTP || r == R_WEB || r == R_SSH || r == R_LOGIN || r == R_REMOTE || r == R_BKNIGHT) && !strncmp(v, "On", 2);
        gfx_text(c, vx, ty, &font_ui_bold, v, on ? VIDEO_RGB(0, 146, 0) : GUI_C_TEXT, GFX_NONE, limit);
    }
    int sy = c->h - STATUS_H;
    gfx_fill(c, 0, sy, c->w, STATUS_H, GUI_C_FACE);
    const char *hint = s->tab == TAB_NETWORK ? "A new address is used and saved when you click Apply."
                     : s->tab == TAB_SERVICES ? "Each server needs its own password before it starts."
                     : s->tab == TAB_SECURITY ? "Kept in the EEPROM, not on the SD card."
                     : s->tab == TAB_BACKUP ? "Back up now: 'backup thumb1' in the Terminal."
                     : s->tab == TAB_ADVANCED ? (adv_changed(s) ? "Not applied yet: Apply... to use them." : "Changes take effect only when applied.")
                     : "Changes are saved as you make them.";
    gfx_text(c, 8, sy + (STATUS_H - font_ui.h) / 2, &font_ui, s->status[0] ? s->status : hint, GUI_C_TEXT, GFX_NONE, c->w - 16);
    gw_form_paint(&s->form);
}

static void say(gui_win_t *w, const char *msg) {
    sw_t *s = w->data;
    snprintf(s->status, sizeof s->status, "%s", msg);
    gui_window_repaint(w);
}

// ---------------------------------------------------------------------------
// General and Network: - / + and Change
// ---------------------------------------------------------------------------

#define STR_(x) #x
#define STR(x) STR_(x)
#define PW_MAX_TEXT STR(PWSTORE_PASSWORD_MAX)

static void first_line(char *msg, size_t n, const char *out);
static void pw_done(const char *text, void *ctx);

// Console colors out of caught output (the status line is plain text)
static void strip_ansi(char *t) {
    char *o = t;
    for (const char *p = t; *p; ) {
        if (*p == 0x1b && p[1] == '[') { p += 2; while (*p && !(*p >= '@' && *p <= '~')) p++; if (*p) p++; continue; }
        *o++ = *p++;
    }
    *o = '\0';
}

static int w5500_index(void) {          // the offered speed nearest the one in use
    uint32_t now = w5500_spi_hz();
    int best = 0;
    for (int i = 1; i < NSPEEDS; i++)
        if (labs((long)w5500_speeds[i] - (long)now) < labs((long)w5500_speeds[best] - (long)now)) best = i;
    return best;
}

static void fill_address(sw_t *s) {     // the boxes from what's in use
    net_info_t ni;
    net_get_info(&ni);
    if (!ni.have_ip) return;
    char t[16];
    ipfmt(t, sizeof t, ni.ip);   gw_set_text(s->ip, t);
    ipfmt(t, sizeof t, ni.mask); gw_set_text(s->mask, t);
    ipfmt(t, sizeof t, ni.gw);   gw_set_text(s->gw, t);
    ipfmt(t, sizeof t, ni.dns);  gw_set_text(s->dns, t);
}

static void change(gui_win_t *w, int row, int dir) {
    sw_t *s = w->data;
    char msg[120];
    bool ok;
    int q, rule;
    switch (row) {
        case R_BLANK: {
            static const uint8_t steps[] = { 0, 1, 2, 5, 10, 15, 20, 30, 45, 60, 120 };
            int m = blank_minutes(), i = 0, ns = (int)sizeof steps;
            while (i < ns - 1 && steps[i] < m) i++;
            if (steps[i] != m && dir < 0) i--;
            else i += dir;
            if (i < 0) i = 0;
            if (i >= ns) i = ns - 1;
            ok = blank_set_minutes(steps[i]);
            if (steps[i]) snprintf(msg, sizeof msg, "Blank after %d minute%s%s", steps[i], steps[i] == 1 ? "" : "s", ok ? ": saved." : " (not saved).");
            else snprintf(msg, sizeof msg, "Screen blanking off%s", ok ? ": saved." : " (not saved).");
            break;
        }
        case R_MOUSE:
            ok = mouse_set_speed(mouse_get_speed() + dir);
            snprintf(msg, sizeof msg, ok ? "Pointer speed %d: saved." : "Pointer speed %d (not saved).", mouse_get_speed());
            break;
        case R_ZONE:
        case R_DST:
            ntp_get_zone(&q, &rule);
            if (row == R_ZONE) { q += 4 * dir; if (q < -48) q = -48; if (q > 56) q = 56; }
            else rule = (rule + 1) % 3;
            ok = ntp_set_zone(q, rule);
            snprintf(msg, sizeof msg, ok ? "Saved. The clock follows the next time 'ntp' runs."
                                         : "Not saved: the EEPROM didn't take it.");
            break;
        case R_SLEEP:
            ok = blank_set_sleep(!blank_sleep());
            snprintf(msg, sizeof msg, "%s%s", blank_sleep() ? "Blank turns the HDMI signal off, so the monitor can sleep"
                                                            : "Blank is a black picture; the signal stays on",
                     ok ? ": saved." : " (not saved).");
            break;
        case R_PSRAM: if (s->tab == TAB_ADVANCED) {
            if (!psramctl_ready()) { snprintf(msg, sizeof msg, "There's no PSRAM."); break; }
            s->adv_psram = s->adv_psram == PSRAM_SPEED_RATED ? PSRAM_SPEED_FAST : PSRAM_SPEED_RATED;
            snprintf(msg, sizeof msg, "PSRAM %s, once applied (the board restarts for it).", psram_name(s->adv_psram));
            break;
        } else {
            if (!psramctl_ready()) { snprintf(msg, sizeof msg, "There's no PSRAM."); break; }
            int want = settings_psram_speed() == PSRAM_SPEED_RATED ? PSRAM_SPEED_FAST : PSRAM_SPEED_RATED;
            ok = settings_set_psram_speed(want);
            snprintf(msg, sizeof msg, !ok ? "Not saved: the EEPROM didn't take it."
                     : want == psramctl_speed_in_use() ? "Saved: as it is now."
                     : want == PSRAM_SPEED_RATED ? "Saved: 84 MHz, within the chip's rating, from the next restart."
                     : "Saved: 126 MHz (faster, above the 3.3 V rating) from the next restart.");
            break;
        }
        case R_SPI: if (s->tab == TAB_ADVANCED) {
            if (!w5500_present()) { snprintf(msg, sizeof msg, "There's no W5500 to change."); break; }
            int i = s->adv_spi + dir;
            if (i < 0 || i >= NSPEEDS) { snprintf(msg, sizeof msg, "That's the %s speed offered here.", dir < 0 ? "lowest" : "highest"); break; }
            s->adv_spi = i;
            snprintf(msg, sizeof msg, "Network %.2f MHz, once applied.", w5500_speeds[i] / 1e6);
            break;
        } else {
            if (!w5500_present()) { snprintf(msg, sizeof msg, "There's no W5500 to change."); break; }
            int i = w5500_index() + dir;
            if (i < 0 || i >= NSPEEDS) { snprintf(msg, sizeof msg, "That's the %s speed offered here.", dir < 0 ? "lowest" : "highest"); break; }
            char res[100];
            ok = net_spi_try(w5500_speeds[i], res, sizeof res);
            if (ok) ok = settings_set_w5500_hz(w5500_speeds[i] == W5500_SPI_HZ ? 0 : w5500_speeds[i]);
            snprintf(msg, sizeof msg, "%s%s", res, ok ? "; saved." : "");
            break;
        }
        case R_SDSPEED: {
            int i = s->adv_sd - dir;                // (+: faster, which is the lower index)
            if (i < 0 || i >= ADV_SD_N) { snprintf(msg, sizeof msg, "That's the %s speed offered here.", dir > 0 ? "highest" : "lowest"); break; }
            s->adv_sd = i;
            snprintf(msg, sizeof msg, "SD card %.1f MHz, once applied.", settings_sd_speed_hz(i) / 1e6);
            break;
        }
        case R_HANG: {
            int i = s->adv_hang + dir;
            if (i < 0) i = 0;
            if (i >= ADV_HANG_N) i = ADV_HANG_N - 1;
            s->adv_hang = i;
            snprintf(msg, sizeof msg, "Restart if it hangs: %s, once applied.", hang_name(i));
            break;
        }
        case R_USE:
            s->want_static = !s->want_static;
            if (s->want_static && !s->ip->text[0]) fill_address(s);
            snprintf(msg, sizeof msg, s->want_static ? "Type the address (the rest can stay empty), then Apply."
                                                     : "DHCP: click Apply to use it.");
            if (s->want_static) gw_focus(s->ip);
            break;
        case R_WEBHOW: {
            int how = settings_web_how();
            how = how == WEB_HOW_HTTPS ? WEB_HOW_HTTP : how == WEB_HOW_HTTP ? WEB_HOW_BOTH : WEB_HOW_HTTPS;
            ok = settings_set_web_how(how);
            snprintf(msg, sizeof msg, !ok ? "Not saved: the EEPROM didn't take it."
                     : httpd_mode() ? "Saved. Stop and Start the web server to use it." : "Saved.");
            break;
        }
        case R_LOGIN: {
            if (!login_enabled() && !login_password_set()) { snprintf(msg, sizeof msg, "Set a password first (Set..., below)."); break; }
            char out[300];
            console_capture_begin(out, sizeof out);
            login_handle(login_enabled() ? "login off" : "login on");
            console_capture_end();
            strip_ansi(out);
            first_line(msg, sizeof msg, out);
            break;
        }
        case R_REMOTE: {
            bool on = !remote_allowed();
            ok = remote_set_allowed(on);
            snprintf(msg, sizeof msg, "%s%s", on ? "Remote control allowed from the web page's Screen tab"
                                                 : "Remote control off", ok ? ": saved." : " (not saved).");
            break;
        }
        case R_LOGINPW: {
            s->pw_for = PW_LOGIN;
            gui_password(w, "Console password",
                         "Up to " PW_MAX_TEXT " characters. Only a salted hash is kept (in the\n"
                         "EEPROM), never the password itself. The USB serial port\n"
                         "and this screen ask for it when login is on.\n"
                         "Leave both empty to remove it; login then turns off.", pw_done, w);
            return;
        }
        case R_IDLE: {
            int m = login_idle_minutes(), i = 0;
            while (i < NIDLE - 1 && idle_steps[i] < m) i++;
            if (idle_steps[i] != m && dir < 0) i--;         // (a value set at the console, between steps)
            else i += dir;
            if (i < 0 || i >= NIDLE) { snprintf(msg, sizeof msg, "That's the %s.", dir < 0 ? "shortest (never)" : "longest offered here"); break; }
            char cmd[24], out[200];
            snprintf(cmd, sizeof cmd, "login idle %u", idle_steps[i]);
            console_capture_begin(out, sizeof out);
            login_handle(cmd);
            console_capture_end();
            strip_ansi(out);
            first_line(msg, sizeof msg, out);
            break;
        }
        case R_BKNIGHT: {
            char t[100];
            bool on = sched_find(NIGHTLY_WORD, t, sizeof t);
            const char *why = on ? sched_remove(NIGHTLY_WORD) : sched_add(NIGHTLY_TASK);
            if (why) snprintf(msg, sizeof msg, "Not changed: %s.", why);
            else if (on) snprintf(msg, sizeof msg, "Nightly backup off (removed from \\CONFIG\\SCHEDULE.CFG).");
            else snprintf(msg, sizeof msg, "Nightly at 2:00 AM to thumb1; it needs the drive plugged in.");
            break;
        }
        default: return;
    }
    say(w, msg);
}

static int row_of(gw_t *g) { return (int)(intptr_t)g->user & 0xFF; }
static void b_minus(gw_t *g) { change(g->form->win, row_of(g), -1); }
static void b_plus(gw_t *g)  { change(g->form->win, row_of(g), +1); }

// Apply: DHCP, or the static address typed
static void b_apply(gw_t *g) {
    gui_win_t *w = g->form->win;
    sw_t *s = w->data;
    char msg[120];
    bool saved;
    const char *why;
    if (!s->want_static) {
        why = net_use_dhcp(&saved);
        if (why) snprintf(msg, sizeof msg, "Not changed: %s.", why);
        else snprintf(msg, sizeof msg, "DHCP: asking for an address%s", saved ? "; saved." : " (not saved to the card).");
        say(w, msg);
        return;
    }
    uint8_t ip[4], mask[4] = { 255, 255, 255, 0 }, gw[4], dns[4];
    char t[GW_TEXT_MAX];
    snprintf(t, sizeof t, "%s", s->ip->text);
    char *slash = strchr(t, '/');                   // 192.168.1.50/24 works too
    if (slash) {
        *slash = '\0';
        int bits = atoi(slash + 1);
        if (bits < 1 || bits > 30) { say(w, "The /bits after the address must be 1 to 30."); return; }
        uint32_t m = 0xFFFFFFFFu << (32 - bits);
        mask[0] = (uint8_t)(m >> 24); mask[1] = (uint8_t)(m >> 16); mask[2] = (uint8_t)(m >> 8); mask[3] = (uint8_t)m;
    }
    if (!net_parse_ip(t, ip)) { say(w, "The IP address isn't one (like 192.168.1.50)."); gw_focus(s->ip); return; }
    if (!slash && s->mask->text[0] && !net_parse_ip(s->mask->text, mask)) { say(w, "The subnet mask isn't one (like 255.255.255.0)."); gw_focus(s->mask); return; }
    if (s->gw->text[0]) {
        if (!net_parse_ip(s->gw->text, gw)) { say(w, "The gateway isn't an address."); gw_focus(s->gw); return; }
    } else { memcpy(gw, ip, 3); gw[3] = 1; }
    if (s->dns->text[0]) {
        if (!net_parse_ip(s->dns->text, dns)) { say(w, "The DNS server isn't an address."); gw_focus(s->dns); return; }
    } else memcpy(dns, gw, 4);
    why = net_use_static(ip, mask, gw, dns, &saved);
    if (why) { snprintf(msg, sizeof msg, "Not changed: %s.", why); say(w, msg); return; }
    fill_address(s);
    snprintf(msg, sizeof msg, saved ? "In use, and saved in \\CONFIG\\NETWORK.CFG."
                                    : "In use until restart (not saved: is there an SD card?).");
    say(w, msg);
}

// ---------------------------------------------------------------------------
// Advanced: chosen, then applied together after a warning
// ---------------------------------------------------------------------------

static void adv_reset(sw_t *s) {                    // what's chosen = what's in use
    s->adv_psram = settings_psram_speed();
    s->adv_spi = w5500_present() ? w5500_index() : 0;
    s->adv_sd = settings_sd_speed();
    s->adv_hang = settings_hang();
}

static void adv_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    if (w != sw_win || b != 1) return;              // (Cancel, or Settings closed meanwhile)
    sw_t *s = w->data;
    char msg[240] = "", part[120];
    int k = 0;
    #define ADD(...) do { snprintf(part, sizeof part, __VA_ARGS__); k += snprintf(msg + k, sizeof msg - (size_t)k, "%s%s", k ? " " : "", part); } while (0)
    if (w5500_present() && s->adv_spi != w5500_index()) {
        char res[100];
        bool ok = net_spi_try(w5500_speeds[s->adv_spi], res, sizeof res);
        if (ok) ok = settings_set_w5500_hz(w5500_speeds[s->adv_spi] == W5500_SPI_HZ ? 0 : w5500_speeds[s->adv_spi]);
        ADD("Network: %s%s.", res, ok ? ", saved" : "");
    }
    if (s->adv_sd != settings_sd_speed()) {
        uint32_t hz;
        const char *why = settings_set_sd_speed(s->adv_sd, &hz);
        if (why) ADD("SD card: %s.", why);
        else ADD("SD card: %.1f MHz, saved.", hz / 1e6);
    }
    if (s->adv_hang != settings_hang()) {
        const char *why = settings_set_hang(s->adv_hang);
        ADD("Restart if it hangs: %s.", why ? why : hang_name(s->adv_hang));
    }
    bool restart = false;
    if (s->adv_psram != settings_psram_speed()) {
        const char *why = settings_psram_trial(s->adv_psram);
        if (why) ADD("PSRAM: not changed (%s).", why);
        else restart = true;
    }
    #undef ADD
    adv_reset(s);
    say(w, msg[0] ? msg : "Applied.");
    if (restart) gui_term_command("reboot");        // (shredx asks first if a window has unsaved work)
}

static void b_adv_apply(gw_t *g) {
    gui_win_t *w = g->form->win;
    sw_t *s = w->data;
    if (!adv_changed(s)) { say(w, "Nothing's been changed."); return; }
    char text[900];
    int k = snprintf(text, sizeof text, "These change how the board's chips are driven:\n\n");
    if (s->adv_psram != settings_psram_speed())
        k += snprintf(text + k, sizeof text - (size_t)k, "  PSRAM: %s -> %s (the board restarts)\n",
                      psram_name(settings_psram_speed()), psram_name(s->adv_psram));
    if (w5500_present() && s->adv_spi != w5500_index())
        k += snprintf(text + k, sizeof text - (size_t)k, "  Network: %.2f -> %.2f MHz\n", w5500_spi_actual_hz() / 1e6, w5500_speeds[s->adv_spi] / 1e6);
    if (s->adv_sd != settings_sd_speed())
        k += snprintf(text + k, sizeof text - (size_t)k, "  SD card: %.1f -> %.1f MHz\n", sdcard_speed_hz() / 1e6, settings_sd_speed_hz(s->adv_sd) / 1e6);
    if (s->adv_hang != settings_hang())
        k += snprintf(text + k, sizeof text - (size_t)k, "  Restart if it hangs: %s -> %s\n", hang_name(settings_hang()), hang_name(s->adv_hang));
    k += snprintf(text + k, sizeof text - (size_t)k,
                  "\nToo fast a speed can make the board unreliable: files on\n"
                  "the SD card could be damaged, the network could drop, or\n"
                  "the board could crash. The network and SD card speeds\n"
                  "are tried first, and the old one kept if they fail.");
    if (s->adv_psram != settings_psram_speed())
        snprintf(text + k, sizeof text - (size_t)k,
                 "\n\nThe board restarts with the new PSRAM speed, and asks\n"
                 "you to keep it. If it isn't kept within two minutes, or\n"
                 "the board crashes or hangs first, it goes back to the old\n"
                 "speed on its own.");
    static const char *const b[] = { "Cancel", "Apply" };
    gui_ask(w, "Apply the advanced settings?", text, b, 2, adv_answer, w);
}

static void b_adv_undo(gw_t *g) {
    gui_win_t *w = g->form->win;
    adv_reset(w->data);
    say(w, "Back to the settings in use.");
}

// The start-up after a new PSRAM speed: keep it? (shredx shows this; the
// console has 'advanced keep')
static bool trial_asked;
static void trial_answer(int b, void *ctx) {
    (void)ctx;
    if (b == 0) settings_trial_keep();
    else { settings_trial_undo(false); gui_term_command("reboot"); }   // (shredx asks first if a window has unsaved work)
}

void gui_settings_trial_task(void) {
    int st = settings_trial_state();
    if (st == ADV_TRIAL_STATE_FELL_BACK) {
        settings_trial_seen();
        gui_message("PSRAM speed", "The board didn't start properly with the new PSRAM\n"
                    "speed, so it went back to the old one.");
        return;
    }
    if (st != ADV_TRIAL_STATE_ASK || trial_asked) return;
    trial_asked = true;
    char text[300];
    snprintf(text, sizeof text, "The board is running with the new PSRAM speed:\n%s.\n\n"
             "Keep it? If it isn't kept within %lu seconds, the\n"
             "board goes back to the old speed and restarts.",
             psram_name(psramctl_speed_in_use()), (unsigned long)(settings_trial_ms_left() / 1000));
    static const char *const b[] = { "Keep", "Go back" };
    gui_ask(NULL, "Keep the new PSRAM speed?", text, b, 2, trial_answer, NULL);
}

// ---------------------------------------------------------------------------
// Services
// ---------------------------------------------------------------------------

static int sv_of(gw_t *g) { return (int)(intptr_t)g->user & 0xFF; }

// The first line of what a command printed
static void first_line(char *msg, size_t n, const char *out) {
    while (*out == '\n' || *out == ' ') out++;
    size_t k = strcspn(out, "\n");
    if (k >= n) k = n - 1;
    memcpy(msg, out, k);
    msg[k] = '\0';
}

static void b_startstop(gw_t *g) {
    gui_win_t *w = g->form->win;
    int i = sv_of(g);
    char cmd[32], out[400], msg[120];
    if (sv_on(i)) snprintf(cmd, sizeof cmd, "%s off", sv_cmd[i]);
    else if (i == SV_WEB) snprintf(cmd, sizeof cmd, "%s", settings_web_command());
    else snprintf(cmd, sizeof cmd, "%s on", sv_cmd[i]);
    console_capture_begin(out, sizeof out);
    switch (i) {
        case SV_TELNET: telnetd_handle(cmd); break;
        case SV_FTP:    ftpd_handle(cmd); break;
        case SV_WEB:    httpd_handle(cmd); break;
        default:        sshd_handle(cmd); break;
    }
    console_capture_end();
    first_line(msg, sizeof msg, out);
    if (strstr(out, "Telnet turned off")) strncat(msg, " (telnet turned off: they share a socket)", sizeof msg - strlen(msg) - 1);
    say(w, msg[0] ? msg : "Done.");
}

static void pw_done(const char *text, void *ctx) {
    gui_win_t *w = sw_win;
    if (!text || !w || w != ctx) return;            // cancelled, or Settings closed meanwhile
    sw_t *s = w->data;
    char msg[120], out[200];
    int r;
    console_capture_begin(out, sizeof out);         // (removing it prints "... off")
    switch (s->pw_for) {
        case PW_LOGIN:  r = login_set_password(text, msg, sizeof msg); break;
        case SV_TELNET: r = telnetd_set_password(text, msg, sizeof msg); break;
        case SV_FTP:    r = ftpd_set_password(text, msg, sizeof msg); break;
        case SV_WEB:    r = httpd_set_password(text, msg, sizeof msg); break;
        default:        r = sshd_set_password(text, msg, sizeof msg); break;
    }
    console_capture_end();
    if (r == PWSTORE_REMOVED && s->pw_for == PW_LOGIN && !login_enabled() && strstr(msg, "emoved"))
        strncat(msg, " Login is off.", sizeof msg - strlen(msg) - 1);
    else if (r == PWSTORE_REMOVED && strstr(out, "off")) strncat(msg, " The server was stopped.", sizeof msg - strlen(msg) - 1);
    say(w, msg);
}

static void b_passwd(gw_t *g) {
    gui_win_t *w = g->form->win;
    sw_t *s = w->data;
    int i = sv_of(g);
    s->pw_for = i;
    char title[40], text[300];
    snprintf(title, sizeof title, "%s password", sv_title[i]);
    snprintf(text, sizeof text,
             "Up to %d characters. Only a salted hash is kept (in the\n"
             "EEPROM), never the password itself.%s\n"
             "Leave both empty to remove it; the server then stops.",
             PWSTORE_PASSWORD_MAX,
             i == SV_SSH ? "" : i == SV_WEB ? "\nPlain HTTP sends it readable; HTTPS encrypts it."
                                            : "\nIt still crosses the network unencrypted.");
    gui_password(w, title, text, pw_done, w);
}

static void b_autostart(gw_t *g) {
    gui_win_t *w = g->form->win;
    int i = sv_of(g);
    bool on = !(settings_services() & sv_bit[i]);
    const char *why = settings_set_service(sv_bit[i], on);
    char msg[120];
    if (why) snprintf(msg, sizeof msg, "Not changed: %s.", why);
    else snprintf(msg, sizeof msg, on ? "%s starts at power-on%s." : "%s doesn't start at power-on.",
                  sv_title[i], on && !sv_has_password(i) ? " (once it has a password)" : "");
    say(w, msg);
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

static void set_tab(gui_win_t *w, int tab) {
    sw_t *s = w->data;
    if (s->tab == TAB_ADVANCED && (tab + NTABS) % NTABS != TAB_ADVANCED && adv_changed(s)) {
        adv_reset(s);                               // (not applied: dropped)
        snprintf(s->status, sizeof s->status, "The advanced changes weren't applied, so they were dropped.");
        s->tab = (tab + NTABS) % NTABS;
        show_tab(s);
        gui_window_repaint(w);
        return;
    }
    s->tab = (tab + NTABS) % NTABS;
    s->status[0] = '\0';
    show_tab(s);
    gui_window_repaint(w);
}

static bool sw_event(gui_win_t *w, const gui_event_t *e) {
    sw_t *s = w->data;
    if (!s) return false;
    if (e->type == GUI_EV_TICK) {                   // the states shown, about once a second
        if (++s->ticks >= 20) {
            s->ticks = 0;
            if (s->tab != TAB_GENERAL && !w->modal) gui_window_repaint(w);
        }
        return true;
    }
    if (e->type == GUI_EV_MOUSE_DOWN && e->y < TAB_H) {
        for (int t = 0; t < NTABS; t++) {
            int x = 8 + t * (TAB_W + 2);
            if (e->x >= x && e->x < x + TAB_W) { if (t != s->tab) set_tab(w, t); return true; }
        }
        return true;
    }
    if (e->type == GUI_EV_KEY && e->key == HID_KEY_TAB && (e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL))) {
        set_tab(w, s->tab + ((e->mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT)) ? -1 : 1));
        return true;
    }
    return gw_form_event(&s->form, e);
}

static void sw_destroy(gui_win_t *w) {
    sw_t *s = w->data;
    for (int i = 0; i < s->form.n; i++) gui_free(s->form.g[i]);
    gui_free(s);
    if (sw_win == w) sw_win = NULL;
}

// A widget, remembering its tab (high byte) and row or service (low byte)
static gw_t *add(sw_t *s, int tab, int type, const char *text, int id, void (*click)(gw_t *)) {
    gw_t *g = gw_add(&s->form, type, 0, 0, 10, BTN_H, text);
    if (!g) return NULL;
    g->user = (void *)(intptr_t)(tab << 8 | id);
    g->on_click = click;
    return g;
}

void gui_settings_open(void) {
    if (sw_win) { gui_window_show(sw_win); return; }
    for (int i = 0; i < NITEMS; i++) if (items[i].row >= 0) row_tab[items[i].row] = items[i].tab;
    sw_t *s = gui_alloc(sizeof *s);
    if (!s) { gui_message("Settings", "Not enough memory."); return; }
    memset(s, 0, sizeof *s);
    gui_win_t *w = gui_window_new("Settings", icon_settings16, SW_W, content_h() + STATUS_H, GUI_WIN_MINIMIZE);
    if (!w) { gui_free(s); return; }
    w->data = s;
    w->destroy = sw_destroy;
    sw_win = w;
    gw_form_init(&s->form, w);
    s->form.bg = GUI_C_WINDOW;
    bool ok = true;
    // - and + rows, and Change rows
    static const int pm_rows[] = { R_MOUSE, R_BLANK, R_ZONE, R_SPI, R_IDLE, R_SDSPEED, R_HANG };
    static const int change_rows[] = { R_SLEEP, R_DST, R_PSRAM, R_USE, R_WEBHOW, R_LOGIN, R_LOGINPW, R_REMOTE, R_BKNIGHT };
    for (int k = 0; k < (int)(sizeof pm_rows / sizeof pm_rows[0]); k++) {
        int r = pm_rows[k];
        s->minus[r] = add(s, row_tab[r], GW_BUTTON, "-", r, b_minus);
        s->plus[r] = add(s, row_tab[r], GW_BUTTON, "+", r, b_plus);
        ok = ok && s->minus[r] && s->plus[r];
    }
    for (int k = 0; k < (int)(sizeof change_rows / sizeof change_rows[0]); k++) {
        int r = change_rows[k];
        s->minus[r] = add(s, row_tab[r], GW_BUTTON, r == R_LOGINPW ? "Set..." : "Change", r, b_plus);
        ok = ok && s->minus[r];
    }
    // Advanced
    adv_reset(s);
    s->adv_apply = add(s, TAB_ADVANCED, GW_BUTTON, "Apply...", R_ADVBTN, b_adv_apply);
    s->adv_undo = add(s, TAB_ADVANCED, GW_BUTTON, "Undo changes", R_ADVBTN, b_adv_undo);
    ok = ok && s->adv_apply && s->adv_undo;
    // The address
    s->ip = add(s, TAB_NETWORK, GW_TEXT, "", R_IP, NULL);
    s->mask = add(s, TAB_NETWORK, GW_TEXT, "", R_MASK, NULL);
    s->gw = add(s, TAB_NETWORK, GW_TEXT, "", R_GW, NULL);
    s->dns = add(s, TAB_NETWORK, GW_TEXT, "", R_DNS, NULL);
    s->apply = add(s, TAB_NETWORK, GW_BUTTON, "Apply", R_APPLY, b_apply);
    ok = ok && s->ip && s->mask && s->gw && s->dns && s->apply;
    // The services
    for (int i = 0; i < NSV; i++) {
        s->startstop[i] = add(s, TAB_SERVICES, GW_BUTTON, "Start", i, b_startstop);
        s->passwd[i] = add(s, TAB_SERVICES, GW_BUTTON, "Password...", i, b_passwd);
        s->autostart[i] = add(s, TAB_SERVICES, GW_BUTTON, "Autostart: Off", i, b_autostart);
        ok = ok && s->startstop[i] && s->passwd[i] && s->autostart[i];
    }
    if (!ok) { gui_window_close(w); gui_message("Settings", "Not enough memory."); return; }
    net_info_t ni;
    net_get_info(&ni);
    s->want_static = ni.is_static;
    fill_address(s);
    s->form.focus = NULL;
    s->tab = TAB_GENERAL;
    show_tab(s);
    w->paint = sw_paint;
    w->event = sw_event;
    gui_window_repaint(w);
}
