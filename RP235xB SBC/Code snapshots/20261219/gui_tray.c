// shredx taskbar corner: the clock opens a calendar, the speaker a volume
// slider.
//
// Calendar: the time (with seconds) and date, and a month you can page
// through (the arrows, or the wheel); today is filled in.
//
// Volume: drag the slider, click on its track, or turn the wheel (over the
// slider or over the speaker on the taskbar), 5% a notch. Mute remembers the
// level to come back to. The volume is kept in the EEPROM (for start-up) when
// the slider closes, not at every step.

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "rtc.h"
#include "wm8960.h"
#include "vfont.h"

#define CAL_W       224
#define CAL_H       246
#define CELL_W      30
#define CELL_H      21
#define VOL_W       64
#define VOL_H       196
#define TRACK_Y     34
#define TRACK_H     120

static const char *const month_names[12] = { "January", "February", "March", "April", "May", "June", "July",
                                              "August", "September", "October", "November", "December" };
static const char *const day_names[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

static int days_in(int y, int m) {
    static const uint8_t d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : d[m - 1];
}

static int weekday(int y, int m, int d) {              // 0: Sunday (Sakamoto)
    static const uint8_t t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

// The 8x16 console font at twice the size (the big clock)
static void big_text(gfx_surf_t *s, int x, int y, const char *t, uint8_t c) {
    for (; *t; t++, x += 2 * VFONT_W) {
        int ch = (unsigned char)*t - VFONT_FIRST;
        if (ch < 0 || ch >= VFONT_COUNT) continue;
        for (int r = 0; r < VFONT_H; r++)
            for (int b = 0; b < VFONT_W; b++)
                if (vfont_8x16[ch][r] & (0x80 >> b)) gfx_fill(s, x + 2 * b, y + 2 * r, 2, 2, c);
    }
}

// ---------------------------------------------------------------------------
// Calendar
// ---------------------------------------------------------------------------

static struct { bool open; int year, month; int hot; } cal;    // hot: 0 none, -1 / +1 the arrows

static void arrow(gfx_surf_t *s, int x, int y, int dir, bool hot) {
    if (hot) gfx_fill(s, x, y, 20, 20, GUI_C_SELECT);
    for (int i = 0; i < 5; i++) {                       // a small triangle
        int cx = dir < 0 ? x + 7 + i : x + 12 - i;
        gfx_vline(s, cx, y + 10 - i, 2 * i + 1, GUI_C_TEXT);
    }
}

// The clock, if it reads as a real date
static bool clock_now(rtc_datetime_t *t) {
    return rtc_get(t) && t->month >= 1 && t->month <= 12 && t->day >= 1 && t->day <= 31 && t->hour < 24 && t->minute < 60 && t->second < 60;
}

static void cal_paint(gfx_surf_t *s, void *ctx) {
    (void)ctx;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    gfx_frame(s, 0, 0, s->w, s->h, GUI_C_FRAME);
    rtc_datetime_t t;
    bool have = clock_now(&t);
    char line[48];
    if (have) {
        snprintf(line, sizeof line, "%d:%02d:%02d", t.hour % 12 ? t.hour % 12 : 12, t.minute, t.second);
        big_text(s, 12, 8, line, GUI_C_TEXT);
        gfx_text(s, 14 + (int)strlen(line) * 16, 22, &font_ui_bold, t.hour < 12 ? "AM" : "PM", GUI_C_TEXT, GFX_NONE, 0);
        snprintf(line, sizeof line, "%s, %s %d, %d", day_names[weekday(t.year, t.month, t.day)], month_names[t.month - 1], t.day, t.year);
        gfx_text(s, 12, 42, &font_ui, line, GUI_C_ACCENT, GFX_NONE, s->w - 16);
    } else gfx_text(s, 12, 20, &font_ui, "The clock isn't set ('date', or NTP).", GUI_C_TEXT, GFX_NONE, s->w - 16);
    gfx_hline(s, 8, 62, s->w - 16, GUI_C_INACTIVE);

    snprintf(line, sizeof line, "%s %d", month_names[cal.month - 1], cal.year);
    gfx_text(s, 12, 70, &font_ui_bold, line, GUI_C_TEXT, GFX_NONE, 0);
    arrow(s, s->w - 52, 68, -1, cal.hot == -1);
    arrow(s, s->w - 28, 68, 1, cal.hot == 1);
    int gx = (s->w - 7 * CELL_W) / 2, gy = 94;
    static const char *const ab[7] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };
    for (int i = 0; i < 7; i++)
        gfx_text(s, gx + i * CELL_W + (CELL_W - gfx_text_width(&font_ui, ab[i])) / 2, gy, &font_ui, ab[i], GUI_C_TEXT_DIM, GFX_NONE, 0);
    gy += 18;
    int first = weekday(cal.year, cal.month, 1), n = days_in(cal.year, cal.month);
    int py = cal.month == 1 ? cal.year - 1 : cal.year, pm = cal.month == 1 ? 12 : cal.month - 1, pn = days_in(py, pm);
    for (int cell = 0; cell < 42; cell++) {
        int d = cell - first + 1, shown = d;
        bool in = d >= 1 && d <= n;
        if (d < 1) shown = pn + d;
        else if (d > n) shown = d - n;
        int x = gx + (cell % 7) * CELL_W, y = gy + (cell / 7) * CELL_H;
        bool today = in && have && t.year == cal.year && t.month == cal.month && t.day == d;
        if (today) gfx_fill(s, x + 2, y, CELL_W - 4, CELL_H - 2, GUI_C_ACCENT);
        char num[4];
        snprintf(num, sizeof num, "%d", shown);
        gfx_text(s, x + (CELL_W - gfx_text_width(&font_ui, num)) / 2, y + (CELL_H - 2 - font_ui.h) / 2, &font_ui, num,
                 today ? 0xFF : in ? GUI_C_TEXT : GUI_C_INACTIVE, GFX_NONE, 0);
    }
}

static void cal_step(int by) {
    cal.month += by;
    while (cal.month < 1) { cal.month += 12; cal.year--; }
    while (cal.month > 12) { cal.month -= 12; cal.year++; }
    if (cal.year < 1900) cal.year = 1900;
    if (cal.year > 2199) cal.year = 2199;
    gui_popup_redraw();
}

static int cal_arrow_at(int x, int y) {
    if (y < 68 || y >= 88) return 0;
    if (x >= CAL_W - 52 && x < CAL_W - 32) return -1;
    if (x >= CAL_W - 28 && x < CAL_W - 8) return 1;
    return 0;
}

static void cal_event(const gui_event_t *e, void *ctx) {
    (void)ctx;
    if (e->type == GUI_EV_MOUSE_MOVE) {
        int h = cal_arrow_at(e->x, e->y);
        if (h != cal.hot) { cal.hot = h; gui_popup_redraw(); }
    } else if (e->type == GUI_EV_MOUSE_DOWN) {
        int a = cal_arrow_at(e->x, e->y);
        if (a) cal_step(a);
        else if (e->y >= 66 && e->y < 90) {             // the month's name: back to this month
            rtc_datetime_t t;
            if (clock_now(&t)) { cal.year = t.year; cal.month = t.month; gui_popup_redraw(); }
        }
    } else if (e->type == GUI_EV_WHEEL) cal_step(-e->wheel);
}

static void cal_closed(void *ctx) { (void)ctx; cal.open = false; }

static const gui_popup_ops_t cal_ops = { cal_paint, cal_event, cal_closed };

void gui_tray_clock_click(void) {
    rtc_datetime_t t;
    if (clock_now(&t)) { cal.year = t.year; cal.month = t.month; }
    else if (!cal.year) { cal.year = 2026; cal.month = 1; }
    cal.hot = 0;
    cal.open = gui_popup_open(NULL, gfx_rect(GUI_W - CAL_W - 2, GUI_DESK_H - CAL_H - 2, CAL_W, CAL_H), &cal_ops, NULL);
}

// ---------------------------------------------------------------------------
// Volume
// ---------------------------------------------------------------------------

static struct { bool open, dragging, changed, hot_mute; } vol;
static int muted_from = -1;                             // the level before Mute (-1: not muted)

void gui_tray_speaker(gfx_surf_t *s, int x, int y, uint8_t c) {   // a 16 x 16 speaker
    int v = wm8960_get_volume();
    gfx_fill(s, x + 1, y + 5, 4, 6, c);
    for (int i = 0; i < 5; i++) gfx_vline(s, x + 5 + i, y + 5 - i, 6 + 2 * i, c);
    if (v == 0) {                                       // muted: a cross
        gfx_line(s, x + 11, y + 5, x + 15, y + 10, c);
        gfx_line(s, x + 11, y + 10, x + 15, y + 5, c);
        return;
    }
    gfx_vline(s, x + 12, y + 6, 4, c);
    if (v > 33) gfx_vline(s, x + 14, y + 4, 8, c);
    if (v > 66) gfx_vline(s, x + 16, y + 2, 12, c);
}

static void vol_paint(gfx_surf_t *s, void *ctx) {
    (void)ctx;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    gfx_frame(s, 0, 0, s->w, s->h, GUI_C_FRAME);
    int v = wm8960_get_volume();
    char t[8];
    snprintf(t, sizeof t, "%d%%", v);
    gfx_text(s, (s->w - gfx_text_width(&font_ui_bold, t)) / 2, 10, &font_ui_bold, t, GUI_C_TEXT, GFX_NONE, 0);
    int tx = s->w / 2 - 2;
    gfx_fill(s, tx, TRACK_Y, 4, TRACK_H, GUI_C_INACTIVE);
    int fill = TRACK_H * v / 100;
    gfx_fill(s, tx, TRACK_Y + TRACK_H - fill, 4, fill, GUI_C_ACCENT);
    int ky = TRACK_Y + TRACK_H - fill - 5;
    gfx_fill(s, s->w / 2 - 10, ky, 20, 10, vol.dragging ? GUI_C_ACCENT_HI : GUI_C_ACCENT);
    gfx_frame(s, s->w / 2 - 10, ky, 20, 10, GUI_C_FRAME);
    int by = TRACK_Y + TRACK_H + 12;                    // Mute button
    gfx_fill(s, 6, by, s->w - 12, 22, vol.hot_mute ? VIDEO_RGB(182, 219, 255) : 0xFF);
    gfx_frame(s, 6, by, s->w - 12, 22, GUI_C_INACTIVE);
    const char *m = muted_from >= 0 ? "Unmute" : "Mute";
    gfx_text(s, (s->w - gfx_text_width(&font_ui, m)) / 2, by + (22 - font_ui.h) / 2, &font_ui, m, GUI_C_TEXT, GFX_NONE, 0);
}

static void vol_set(int v) {
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v == wm8960_get_volume()) return;
    wm8960_set_volume(v);
    vol.changed = true;
    muted_from = -1;
    gui_popup_redraw();
    gui_taskbar_redraw();
}

static int vol_at(int y) { return (TRACK_Y + TRACK_H - y) * 100 / TRACK_H; }

static bool on_mute(int x, int y) { int by = TRACK_Y + TRACK_H + 12; return x >= 6 && x < VOL_W - 6 && y >= by && y < by + 22; }

static void mute_toggle(void) {
    if (muted_from >= 0) { int back = muted_from > 0 ? muted_from : 50; muted_from = -1; wm8960_set_volume(back); }
    else { muted_from = wm8960_get_volume(); wm8960_set_volume(0); }
    vol.changed = true;
    gui_popup_redraw();
    gui_taskbar_redraw();
}

static void vol_event(const gui_event_t *e, void *ctx) {
    (void)ctx;
    switch (e->type) {
        case GUI_EV_MOUSE_DOWN:
            if (on_mute(e->x, e->y)) { mute_toggle(); return; }
            if (e->y >= TRACK_Y - 8 && e->y < TRACK_Y + TRACK_H + 8) { vol.dragging = true; vol_set(vol_at(e->y)); }
            break;
        case GUI_EV_MOUSE_MOVE: {
            if (vol.dragging) {
                if (!(e->buttons & SHRED_MOUSE_LEFT)) { vol.dragging = false; gui_popup_redraw(); }
                else vol_set(vol_at(e->y));
            }
            bool h = on_mute(e->x, e->y);
            if (h != vol.hot_mute) { vol.hot_mute = h; gui_popup_redraw(); }
            break;
        }
        case GUI_EV_MOUSE_UP:
            if (vol.dragging) { vol.dragging = false; gui_popup_redraw(); }
            break;
        case GUI_EV_WHEEL:
            vol_set(wm8960_get_volume() + 5 * e->wheel);
            break;
    }
}

static void vol_closed(void *ctx) {
    (void)ctx;
    vol.open = vol.dragging = false;
    if (vol.changed) { vol.changed = false; wm8960_save_volume(); }
}

static const gui_popup_ops_t vol_ops = { vol_paint, vol_event, vol_closed };

void gui_tray_volume_click(int speaker_x) {
    memset(&vol, 0, sizeof vol);
    vol.open = gui_popup_open(NULL, gfx_rect(speaker_x + 8 - VOL_W / 2, GUI_DESK_H - VOL_H - 2, VOL_W, VOL_H), &vol_ops, NULL);
}

// The wheel over the speaker on the taskbar (saved a moment later, as the slider is)
static absolute_time_t save_at;
static bool save_due;

void gui_tray_wheel(int wheel) {
    int v = wm8960_get_volume() + 5 * wheel;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    wm8960_set_volume(v);
    muted_from = -1;
    gui_taskbar_redraw();
    if (vol.open) { vol.changed = true; gui_popup_redraw(); }
    else { save_due = true; save_at = make_timeout_time_ms(2000); }
}

// Once a second: the calendar's clock; a wheel's volume into the EEPROM
void gui_tray_tick(void) {
    if (cal.open) gui_popup_redraw();
    if (save_due && time_reached(save_at)) { save_due = false; wm8960_save_volume(); }
}
