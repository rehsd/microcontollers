// shredx System monitor: how busy each core is, the chip temperature and the
// 5 V and 3.3 V supplies, as graphs of the last minute; memory and uptime.

#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "cpuload.h"
#include "sysmon.h"
#include "psramctl.h"
#include "console.h"

#define SM_W        440
#define SM_H        346
#define SAMPLES     60
#define PAD         8

extern char __end__, __HeapLimit;

typedef struct {
    uint8_t cpu[2][SAMPLES];        // percent
    uint8_t temp[SAMPLES];          // degrees C
    uint8_t v5[SAMPLES], v33[SAMPLES];  // hundredths of a volt above 4.5 V / 3.0 V
    int n;                          // samples so far (up to SAMPLES)
    int ticks;
    float temp_now;
    unsigned busy[2];
    uint16_t jobs[2][CPU_JOBS];
    sysinfo_rails_t rails;
    int rails_count;
} sm_t;

static gui_win_t *sm_win;

static void panel(gfx_surf_t *s, int x, int y, int w, int h, const char *title, const char *value) {
    gfx_fill(s, x, y, w, h, 0xFF);
    gfx_frame(s, x, y, w, h, VIDEO_RGB(146, 146, 170));
    gfx_text(s, x + 8, y + 5, &font_ui_bold, title, GUI_C_TEXT, GFX_NONE, w - 16);
    int vw = gfx_text_width(&font_ui, value);
    gfx_text(s, x + w - 8 - vw, y + 5, &font_ui, value, GUI_C_TEXT, GFX_NONE, 0);
}

// A line graph of the samples (oldest on the left), lo..hi
static void graph(gfx_surf_t *s, int x, int y, int w, int h, const uint8_t *v, int n, int lo, int hi, uint8_t color, uint8_t fill) {
    gfx_fill(s, x, y, w, h, VIDEO_RGB(219, 219, 255));
    for (int i = 1; i < 4; i++) gfx_hline(s, x, y + h * i / 4, w, 0xFF);
    if (n < 1) return;
    int px = -1, py = 0;
    for (int i = 0; i < n; i++) {
        int k = SAMPLES - n + i;                            // newest at the right edge
        int xx = x + (w - 1) * k / (SAMPLES - 1);
        int val = v[i];
        if (val < lo) val = lo;
        if (val > hi) val = hi;
        int yy = y + h - 1 - (h - 1) * (val - lo) / (hi - lo);
        if (px >= 0) for (int fx = px + 1; fx <= xx; fx++) {     // the area under the line
            int fy = py + (yy - py) * (fx - px) / (xx - px);
            gfx_vline(s, fx, fy, y + h - fy, fill);
        }
        px = xx;
        py = yy;
    }
    // (redraw the line over the fill)
    px = -1;
    for (int i = 0; i < n; i++) {
        int k = SAMPLES - n + i, xx = x + (w - 1) * k / (SAMPLES - 1), val = v[i];
        if (val < lo) val = lo;
        if (val > hi) val = hi;
        int yy = y + h - 1 - (h - 1) * (val - lo) / (hi - lo);
        if (px >= 0) { gfx_line(s, px, py, xx, yy, color); gfx_line(s, px, py - 1, xx, yy - 1, color); }
        px = xx;
        py = yy;
    }
}

static void bar(gfx_surf_t *s, int x, int y, int w, const char *label, uint32_t used, uint32_t total) {
    char t[64];
    unsigned pct = total ? (unsigned)(((uint64_t)used * 100 + total / 2) / total) : 0;
    gfx_text(s, x, y, &font_ui_bold, label, GUI_C_TEXT, GFX_NONE, w);
    snprintf(t, sizeof t, "%lu / %lu KB (%u%%)", (unsigned long)(used / 1024), (unsigned long)(total / 1024), pct);
    gfx_text(s, x, y + 16, &font_ui, t, GUI_C_TEXT_DIM, GFX_NONE, w);
    gfx_fill(s, x, y + 34, w, 8, VIDEO_RGB(219, 219, 255));
    int fw = total ? (int)((uint64_t)w * used / total) : 0;
    gfx_fill(s, x, y + 34, fw, 8, used * 10 > total * 9 ? GUI_C_CLOSE : GUI_C_ACCENT);
}

static const char *top_job(const uint16_t *jobs) {
    int best = -1;
    for (int j = 0; j < CPU_JOBS; j++)
        if (j != CPU_IDLE && (best < 0 || jobs[j] > jobs[best])) best = j;
    return best >= 0 && jobs[best] >= 20 ? cpuload_name(best) : "nothing much";
}

static void sm_paint(gui_win_t *w) {
    sm_t *m = w->data;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    int cw = (s->w - 3 * PAD) / 2;
    char v[48];
    for (int c = 0; c < 2; c++) {
        int x = PAD + c * (cw + PAD), y = PAD;
        snprintf(v, sizeof v, "%u%%", m->busy[c] / 10);
        char title[16];
        snprintf(title, sizeof title, "Core %d", c);
        panel(s, x, y, cw, 118, title, v);
        graph(s, x + 8, y + 24, cw - 16, 72, m->cpu[c], m->n, 0, 100, c ? GUI_C_ACCENT : VIDEO_RGB(0, 146, 0),
              c ? VIDEO_RGB(182, 219, 255) : VIDEO_RGB(182, 255, 170));
        snprintf(v, sizeof v, "Busiest with: %s", top_job(m->jobs[c]));
        gfx_text(s, x + 8, y + 99, &font_ui, v, GUI_C_TEXT_DIM, GFX_NONE, cw - 16);
    }
    int y = PAD + 118 + PAD, pw = (s->w - 4 * PAD) / 3;
    snprintf(v, sizeof v, "%.1f C (%.0f F)", (double)m->temp_now, (double)(m->temp_now * 9.0f / 5.0f + 32.0f));
    panel(s, PAD, y, pw, 100, "Temp", v);
    graph(s, PAD + 8, y + 24, pw - 16, 68, m->temp, m->n, 20, 80, VIDEO_RGB(219, 109, 0), VIDEO_RGB(255, 219, 170));
    if (m->rails.ok) snprintf(v, sizeof v, "%.2f V", (double)m->rails.vsys); else strcpy(v, "?");
    panel(s, 2 * PAD + pw, y, pw, 100, "5V0", v);
    graph(s, 2 * PAD + pw + 8, y + 24, pw - 16, 68, m->v5, m->n, 0, 100, VIDEO_RGB(146, 0, 170), VIDEO_RGB(219, 182, 255));
    if (m->rails.ok) snprintf(v, sizeof v, "%.2f V", (double)m->rails.v3v3); else strcpy(v, "?");
    panel(s, 3 * PAD + 2 * pw, y, pw, 100, "3V3", v);
    graph(s, 3 * PAD + 2 * pw + 8, y + 24, pw - 16, 68, m->v33, m->n, 0, 60, VIDEO_RGB(0, 109, 85), VIDEO_RGB(182, 255, 219));
    y += 100 + PAD;
    panel(s, PAD, y, s->w - 2 * PAD, 58, "", "");
    struct mallinfo mi = mallinfo();
    uint32_t heap_total = (uint32_t)(&__HeapLimit - &__end__);
    uint32_t ram_total = (uint32_t)((uintptr_t)&__HeapLimit - 0x20000000u), ram_static = (uint32_t)((uintptr_t)&__end__ - 0x20000000u);
    int bw = (s->w - 2 * PAD - 16 - 2 * 12) / 3;
    bar(s, PAD + 8, y + 8, bw, "Static RAM", ram_static, ram_total);
    bar(s, PAD + 8 + bw + 12, y + 8, bw, "RAM heap", mi.uordblks, heap_total);
    bar(s, PAD + 8 + 2 * (bw + 12), y + 8, bw, "shredx PSRAM", gui_pool_used(), gui_pool_size());
    y += 58 + PAD;
    uint64_t up = time_us_64() / 1000000ull;
    snprintf(v, sizeof v, "Up %lu:%02lu:%02lu", (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60), (unsigned long)(up % 60));
    char ver[32];
    snprintf(ver, sizeof ver, "shred OS %s", CURRENT_BUILD_VERSION);
    panel(s, PAD, y, s->w - 2 * PAD, s->h - y - PAD, ver, v);
}

static void sample(sm_t *m) {
    if (m->n == SAMPLES) {
        memmove(m->cpu[0], m->cpu[0] + 1, SAMPLES - 1);
        memmove(m->cpu[1], m->cpu[1] + 1, SAMPLES - 1);
        memmove(m->temp, m->temp + 1, SAMPLES - 1);
        memmove(m->v5, m->v5 + 1, SAMPLES - 1);
        memmove(m->v33, m->v33 + 1, SAMPLES - 1);
        m->n--;
    }
    for (int c = 0; c < 2; c++) {
        m->busy[c] = cpuload_get(c, m->jobs[c]);
        m->cpu[c][m->n] = (uint8_t)(m->busy[c] > 1000 ? 100 : m->busy[c] / 10);
    }
    m->temp_now = sysinfo_read_temp_c();
    int t = (int)(m->temp_now + 0.5f);
    m->temp[m->n] = (uint8_t)(t < 0 ? 0 : t > 120 ? 120 : t);
    if (m->rails_count-- <= 0) {                            // the supplies: every 2 seconds (an I2C ADC, a few ms)
        m->rails_count = 1;
        sysinfo_read_rails(&m->rails);
    }
    int a = (int)((m->rails.vsys - 4.5f) * 100.0f + 0.5f), b = (int)((m->rails.v3v3 - 3.0f) * 100.0f + 0.5f);
    m->v5[m->n] = (uint8_t)(a < 0 ? 0 : a > 100 ? 100 : a);
    m->v33[m->n] = (uint8_t)(b < 0 ? 0 : b > 60 ? 60 : b);
    m->n++;
}

static bool sm_event(gui_win_t *w, const gui_event_t *e) {
    sm_t *m = w->data;
    if (e->type == GUI_EV_TICK && ++m->ticks >= 20) {       // once a second
        m->ticks = 0;
        sample(m);
        gui_window_repaint(w);
        return true;
    }
    return e->type == GUI_EV_RESIZE;
}

static void sm_destroy(gui_win_t *w) {
    gui_free(w->data);
    if (sm_win == w) sm_win = NULL;
}

void gui_sysmon_open(void) {
    if (sm_win) { gui_window_show(sm_win); return; }       // one is enough
    gui_win_t *w = gui_window_new("System monitor", icon_sysmon16, SM_W, SM_H, GUI_WIN_MINIMIZE);
    if (!w) return;
    sm_t *m = gui_alloc(sizeof *m);
    if (!m) { gui_window_close(w); return; }
    memset(m, 0, sizeof *m);
    w->data = m;
    w->paint = sm_paint;
    w->event = sm_event;
    w->destroy = sm_destroy;
    w->ticks = true;
    sm_win = w;
    sample(m);
    gui_window_repaint(w);
}
