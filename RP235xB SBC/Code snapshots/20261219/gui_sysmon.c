// shredx System monitor: how busy each core is, the chip temperature and the
// 5 V and 3.3 V supplies, as graphs of the last minute; memory and uptime.
// A click on the PSRAM bar opens the PSRAM map: what all of the PSRAM is for
// (shred OS's own variables by module, then the pool: shredx's windows,
// shred OS's borrowed buffers, the programs, and what's free). A click on
// the RAM bars opens the Memory window: where the internal RAM and the PSRAM
// go, the stacks' deepest use, and the heap and the pool over ten minutes.

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "cpuload.h"
#include "sysmon.h"
#include "psramctl.h"
#include "console.h"
#include "gui_widgets.h"
#include "ppool.h"
#include "psram_map.h"
#include "memstat.h"
#include "app.h"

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
    bar(s, PAD + 8 + 2 * (bw + 12), y + 8, bw, "PSRAM pool", gui_pool_used(), gui_pool_size());
    int mw = gfx_text_width(&font_ui, "Map");                // (a click on this bar: the PSRAM map)
    int mx = PAD + 8 + 2 * (bw + 12) + bw - mw;
    gfx_text(s, mx, y + 8, &font_ui, "Map", GUI_C_ACCENT, GFX_NONE, 0);
    gfx_hline(s, mx, y + 20, mw, GUI_C_ACCENT);
    mw = gfx_text_width(&font_ui, "Details");               // (on the RAM bars: the Memory window)
    mx = PAD + 8 + bw + 12 + bw - mw;
    gfx_text(s, mx, y + 8, &font_ui, "Details", GUI_C_ACCENT, GFX_NONE, 0);
    gfx_hline(s, mx, y + 20, mw, GUI_C_ACCENT);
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

static void psmap_open(void);
static void memwin_open(void);

static bool sm_event(gui_win_t *w, const gui_event_t *e) {
    sm_t *m = w->data;
    if (e->type == GUI_EV_MOUSE_DOWN && e->button == SHRED_MOUSE_LEFT) {     // the PSRAM bar: its map
        gfx_surf_t *s = &w->client;
        int bw = (s->w - 2 * PAD - 16 - 2 * 12) / 3, x = PAD + 8 + 2 * (bw + 12);
        int y = PAD + 118 + PAD + 100 + PAD;
        if (e->x >= x && e->x < x + bw && e->y >= y && e->y < y + 58) { psmap_open(); return true; }
        if (e->x >= PAD + 8 && e->x < x - 12 && e->y >= y && e->y < y + 58) { memwin_open(); return true; }   // the RAM bars
    }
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

// ---------------------------------------------------------------------------
// The PSRAM map
// ---------------------------------------------------------------------------

#define PM_W        600
#define PM_H        430
#define PM_ROWS     (PPOOL_BLOCKS_MAX + 48)
#define STRIP_Y     (PAD + 24)
#define STRIP_H     30

enum { MK_FIXED, MK_SHREDX, MK_SYSTEM, MK_PROGRAM, MK_FREE, MK_N };
static const char *const mk_name[MK_N] = { "shred OS", "shredx", "Borrowed", "Program", "Free" };
static const char *const mk_legend[MK_N] = { "shred OS", "shredx", "Borrowed", "Programs", "Free" };

typedef struct {
    uintptr_t addr;
    uint32_t  size;
    uint8_t   kind, shade;
    char      what[40];
} pm_row_t;

typedef struct {
    gw_form_t form;
    gw_t *list, *note;
    pm_row_t rows[PM_ROWS];         // in address order
    int nrows;
    int order[PM_ROWS];             // as listed
    int sort;                       // 0 address, 1 size (biggest first), 2 what
    uint32_t totals[MK_N];
    uintptr_t base;
    uint32_t total;
    ppool_block_t blocks[PPOOL_BLOCKS_MAX];
    psram_group_t groups[48];
    int ticks;
} pm_t;

static gui_win_t *pm_win;

static uint8_t mk_color(int kind, int shade) {
    switch (kind) {
        case MK_FIXED:   return VIDEO_RGB(109, 109, 146);
        case MK_SHREDX:  return shade ? VIDEO_RGB(73, 146, 255) : VIDEO_RGB(36, 73, 219);
        case MK_SYSTEM:  return shade ? VIDEO_RGB(255, 182, 36) : VIDEO_RGB(219, 109, 0);
        case MK_PROGRAM: return shade ? VIDEO_RGB(73, 219, 73) : VIDEO_RGB(0, 146, 0);
        default:         return 0xFF;
    }
}

static void size_text(char *b, int n, uint32_t v) {
    if (v >= 1024u * 1024u) snprintf(b, (size_t)n, "%lu.%lu MB", (unsigned long)(v >> 20), (unsigned long)(((v & 0xFFFFFu) * 10u) >> 20));
    else if (v >= 1024u) snprintf(b, (size_t)n, "%lu KB", (unsigned long)((v + 512u) / 1024u));
    else snprintf(b, (size_t)n, "%lu B", (unsigned long)v);
}

static void pm_add(pm_t *t, uintptr_t addr, uint32_t size, int kind, const char *what) {
    if (!size) return;
    pm_row_t *l = t->nrows ? &t->rows[t->nrows - 1] : NULL;
    if (l && l->kind == kind && kind != MK_FIXED && !strcmp(l->what, what) && l->addr + l->size == addr) { l->size += size; return; }
    if (t->nrows >= PM_ROWS) return;
    pm_row_t *r = &t->rows[t->nrows++];
    r->addr = addr;
    r->size = size;
    r->kind = (uint8_t)kind;
    r->shade = l && l->kind == kind ? (uint8_t)!l->shade : 0;     // (neighbors of a kind: two shades, to tell them apart)
    snprintf(r->what, sizeof r->what, "%s", what);
}

static int pm_cmp(pm_t *t, int a, int b) {
    const pm_row_t *x = &t->rows[a], *y = &t->rows[b];
    if (t->sort == 1) return x->size > y->size ? -1 : x->size < y->size;
    if (t->sort == 2) { int c = strcasecmp(x->what, y->what); if (c) return c; }
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static void pm_build(pm_t *t) {
    uintptr_t keep = 0;                                     // (the row picked stays picked)
    int sel = gw_list_selected(t->list);
    if (sel >= 0 && sel < t->nrows && gw_list_count_selected(t->list)) keep = t->rows[t->order[sel]].addr;
    t->nrows = 0;
    memset(t->totals, 0, sizeof t->totals);
    t->base = PSRAMCTL_CACHED_BASE;
    t->total = psramctl_size() > 16u * 1024 * 1024 ? 16u * 1024 * 1024 : psramctl_size();
    // shred OS's own variables, by module
    int ng = psram_groups(t->groups, (int)(sizeof t->groups / sizeof t->groups[0]));
    uintptr_t at = t->base;
    for (int i = 0; i < ng; i++) {
        if (t->groups[i].addr > at) {               // (a few bytes lining the next group up: counted with the one before)
            if (t->nrows && t->groups[i].addr - at < 4096) t->rows[t->nrows - 1].size += (uint32_t)(t->groups[i].addr - at);
            else pm_add(t, at, (uint32_t)(t->groups[i].addr - at), MK_FIXED, "(between)");
        }
        pm_add(t, t->groups[i].addr, t->groups[i].size, MK_FIXED, t->groups[i].what);
        at = t->groups[i].addr + t->groups[i].size;
    }
    // the pool
    uintptr_t ps = ppool_start();
    if (ps > at) { pm_add(t, at, (uint32_t)(ps - at), MK_FIXED, "(rounding up to 64 KB)"); at = ps; }
    int nb = ppool_blocks(t->blocks, PPOOL_BLOCKS_MAX);
    for (int i = 0; i < nb; i++) {
        const ppool_block_t *b = &t->blocks[i];
        int k = b->owner == PP_FREE ? MK_FREE : b->owner == PP_GUI ? MK_SHREDX : b->owner == PP_SYS ? MK_SYSTEM : MK_PROGRAM;
        char what[40];
        if (k == MK_FREE) snprintf(what, sizeof what, "free");
        else if (k == MK_PROGRAM) snprintf(what, sizeof what, "%s", b->what[0] ? b->what : "a program");
        else if (k == MK_SHREDX) snprintf(what, sizeof what, "%s", !b->what[0] || !strcmp(b->what, "shredx") ? "the desktop" : b->what);
        else snprintf(what, sizeof what, "%s", b->what[0] ? b->what : "shred OS");
        pm_add(t, b->addr, b->size, k, what);
        at = b->addr + b->size;
    }
    if (t->base + t->total > at) pm_add(t, at, (uint32_t)(t->base + t->total - at), MK_FREE, "(not in the pool)");
    for (int i = 0; i < t->nrows; i++) t->totals[t->rows[i].kind] += t->rows[i].size;
    // the list's order
    for (int i = 0; i < t->nrows; i++) t->order[i] = i;
    for (int i = 1; i < t->nrows; i++)
        for (int j = i; j > 0 && pm_cmp(t, t->order[j], t->order[j - 1]) < 0; j--) { int x = t->order[j]; t->order[j] = t->order[j - 1]; t->order[j - 1] = x; }
    gw_list_set_rows(t->list, t->nrows);
    for (int i = 0; i < t->nrows && keep; i++) if (t->rows[t->order[i]].addr == keep) { gw_list_select(t->list, i, true); break; }
    char a[16], b[16];
    size_text(a, sizeof a, t->total - t->totals[MK_FREE]);
    size_text(b, sizeof b, t->totals[MK_FREE]);
    char n[120];
    snprintf(n, sizeof n, "%lu MB PSRAM: %s used, %s free", (unsigned long)(t->total >> 20), a, b);
    gw_set_text(t->note, n);
}

static const char *pm_cell(gw_t *g, int row, int col, const uint8_t **icon) {
    pm_t *t = g->form->win->data;
    static char buf[4][24];
    static int k;
    (void)icon;
    if (row < 0 || row >= t->nrows) return "";
    const pm_row_t *r = &t->rows[t->order[row]];
    char *b = buf[k = (k + 1) & 3];
    switch (col) {
        case 0: return r->what;
        case 1: return mk_name[r->kind];
        case 2: snprintf(b, sizeof buf[0], "%08lX", (unsigned long)r->addr); return b;
        default: size_text(b, sizeof buf[0], r->size); return b;
    }
}

static void pm_header(gw_t *g, int col) {
    pm_t *t = g->form->win->data;
    t->sort = col == 3 ? 1 : col == 0 || col == 1 ? 2 : 0;
    pm_build(t);
    gui_window_repaint(g->form->win);
}

static void pm_change(gw_t *g) { gui_window_repaint(g->form->win); }

static void pm_paint(gui_win_t *w) {
    pm_t *t = w->data;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    gw_form_paint(&t->form);
    // The strip: all of the PSRAM, from 0x11000000 on the left
    int sx = PAD, sw = s->w - 2 * PAD;
    gfx_fill(s, sx, STRIP_Y, sw, STRIP_H, 0xFF);
    for (int i = 0; i < t->nrows && t->total; i++) {
        const pm_row_t *r = &t->rows[i];
        int x0 = sx + (int)((uint64_t)(r->addr - t->base) * (uint32_t)sw / t->total);
        int x1 = sx + (int)((uint64_t)(r->addr + r->size - t->base) * (uint32_t)sw / t->total);
        if (x1 <= x0) x1 = x0 + 1;
        if (r->kind != MK_FREE) gfx_fill(s, x0, STRIP_Y, x1 - x0, STRIP_H, mk_color(r->kind, r->shade));
    }
    gfx_frame(s, sx, STRIP_Y, sw, STRIP_H, VIDEO_RGB(73, 73, 109));
    int sel = gw_list_count_selected(t->list) ? gw_list_selected(t->list) : -1;
    if (sel >= 0 && sel < t->nrows && t->total) {             // the row picked: framed on the strip, with a mark under it
        const pm_row_t *r = &t->rows[t->order[sel]];
        int x0 = sx + (int)((uint64_t)(r->addr - t->base) * (uint32_t)sw / t->total);
        int x1 = sx + (int)((uint64_t)(r->addr + r->size - t->base) * (uint32_t)sw / t->total);
        if (x1 - x0 < 3) { x0 = (x0 + x1) / 2 - 1; x1 = x0 + 3; }
        gfx_frame(s, x0, STRIP_Y - 2, x1 - x0, STRIP_H + 4, 0x00);
        gfx_frame(s, x0 + 1, STRIP_Y - 1, x1 - x0 - 2, STRIP_H + 2, 0xFF);
        int mx = (x0 + x1) / 2;
        for (int k = 0; k < 5; k++) gfx_hline(s, mx - k, STRIP_Y + STRIP_H + 3 + k, 2 * k + 1, 0x00);
    }
    // The scale: a mark each MB
    int mbs = (int)(t->total >> 20);
    for (int m = 0; m <= mbs && mbs; m++) {
        int x = sx + (sw - 1) * m / mbs;
        gfx_vline(s, x, STRIP_Y + STRIP_H, 3, VIDEO_RGB(73, 73, 109));
        if (m % (mbs > 8 ? 4 : 2) == 0 || m == mbs) {
            char l[8];
            snprintf(l, sizeof l, "%d MB", m);
            int lw = gfx_text_width(&font_ui, l);
            int lx = m == 0 ? x : m == mbs ? x - lw : x - lw / 2;
            gfx_text(s, lx, STRIP_Y + STRIP_H + 9, &font_ui, l, GUI_C_TEXT_DIM, GFX_NONE, 0);
        }
    }
    // The legend, with the totals
    int lx = sx, ly = STRIP_Y + STRIP_H + 26;
    for (int k = 0; k < MK_N; k++) {
        char l[48], z[16];
        size_text(z, sizeof z, t->totals[k]);
        snprintf(l, sizeof l, "%s %s", mk_legend[k], z);
        gfx_fill(s, lx, ly + 1, 10, 10, mk_color(k, 0));
        gfx_frame(s, lx, ly + 1, 10, 10, VIDEO_RGB(73, 73, 109));
        gfx_text(s, lx + 14, ly, &font_ui, l, GUI_C_TEXT, GFX_NONE, 0);
        lx += 14 + gfx_text_width(&font_ui, l) + 12;
    }
}

static bool pm_event(gui_win_t *w, const gui_event_t *e) {
    pm_t *t = w->data;
    if (e->type == GUI_EV_TICK) {
        if (++t->ticks >= 40) { t->ticks = 0; pm_build(t); gui_window_repaint(w); }      // (every 2 s)
        return true;
    }
    if (e->type == GUI_EV_MOUSE_DOWN && e->button == SHRED_MOUSE_LEFT && e->y >= STRIP_Y && e->y < STRIP_Y + STRIP_H && t->total) {
        int sw = w->client.w - 2 * PAD;                      // a click on the strip: that row
        uintptr_t a = t->base + (uintptr_t)((uint64_t)(e->x - PAD) * t->total / (uint32_t)(sw > 0 ? sw : 1));
        for (int i = 0; i < t->nrows; i++) {
            const pm_row_t *r = &t->rows[t->order[i]];
            if (a >= r->addr && a < r->addr + r->size) { gw_list_select(t->list, i, true); gw_list_show(t->list, i); gui_window_repaint(w); break; }
        }
        return true;
    }
    return gw_form_event(&t->form, e);
}

static void pm_destroy(gui_win_t *w) {
    pm_t *t = w->data;
    for (int i = 0; i < t->form.n; i++) { gui_free(t->form.g[i]->sel); gui_free(t->form.g[i]); }
    gui_free(t);
    pm_win = NULL;
}

static void psmap_open(void) {
    if (pm_win) { gui_window_show(pm_win); return; }
    gui_win_t *w = gui_window_new("PSRAM map", icon_sysmon16, PM_W, PM_H, GUI_WIN_MINIMIZE);
    if (!w) return;
    pm_t *t = gui_alloc(sizeof *t);
    if (!t) { gui_window_close(w); return; }
    memset(t, 0, sizeof *t);
    w->data = t;
    pm_win = w;
    gw_form_init(&t->form, w);
    t->form.bg = GUI_C_FACE;
    t->note = gw_add(&t->form, GW_LABEL, PAD, PAD, PM_W - 2 * PAD, 18, "");
    int ly = STRIP_Y + STRIP_H + 46;
    t->list = gw_add(&t->form, GW_LIST, PAD, ly, PM_W - 2 * PAD, PM_H - ly - PAD, NULL);
    if (!t->note || !t->list || !gw_list_setup(t->list, PM_ROWS)) { gui_window_close(w); return; }
    t->list->ncols = 4;
    t->list->cols[0] = (gw_col_t){ "What", 270, false };
    t->list->cols[1] = (gw_col_t){ "Kind", 90, false };
    t->list->cols[2] = (gw_col_t){ "Address", 100, false };
    t->list->cols[3] = (gw_col_t){ "Size", 0, true };
    t->list->cell = pm_cell;
    t->list->on_header = pm_header;
    t->list->on_change = pm_change;
    w->paint = pm_paint;
    w->event = pm_event;
    w->destroy = pm_destroy;
    w->ticks = true;
    pm_build(t);
    gw_focus(t->list);
    gui_window_repaint(w);
}

// ---------------------------------------------------------------------------
// The Memory window: where the internal RAM and the PSRAM go (memstat.c),
// with the heap and the PSRAM pool over the last ten minutes
// ---------------------------------------------------------------------------

#define MW_W        560
#define MW_H        430
#define MW_EVERY    200                     // ticks between graph samples (10 s)

enum { RK_FB, RK_DATA, RK_BSS, RK_HEAP, RK_FREE, RK_N };

typedef struct {
    memstat_t m;
    uint8_t heap[SAMPLES], pool[SAMPLES];   // percent in use, oldest first
    int n, ticks, since;
} mw_t;

static gui_win_t *mw_win;

static uint8_t rk_color(int k) {
    switch (k) {
        case RK_FB:   return VIDEO_RGB(109, 109, 146);
        case RK_DATA: return VIDEO_RGB(146, 36, 170);
        case RK_BSS:  return VIDEO_RGB(219, 109, 0);
        case RK_HEAP: return VIDEO_RGB(219, 36, 36);
        default:      return 0xFF;
    }
}

// A strip with a part for each size, in order
static void strip(gfx_surf_t *s, int x, int y, int w, int h, const uint32_t *v, const uint8_t *c, int n, uint32_t total) {
    gfx_fill(s, x, y, w, h, 0xFF);
    uint64_t at = 0;
    for (int i = 0; i < n; i++) {
        int x0 = (int)(at * (uint64_t)w / total);
        at += v[i];
        int x1 = (int)(at * (uint64_t)w / total);
        if (x1 > w) x1 = w;
        if (x1 > x0) gfx_fill(s, x + x0, y, x1 - x0, h, c[i]);
    }
    gfx_frame(s, x, y, w, h, VIDEO_RGB(146, 146, 170));
}

// A legend line: a colored square, the name and its size
static void key(gfx_surf_t *s, int x, int y, int w, uint8_t c, const char *name, uint32_t bytes) {
    char t[24];
    gfx_fill(s, x, y + 3, 10, 10, c);
    gfx_frame(s, x, y + 3, 10, 10, VIDEO_RGB(146, 146, 170));
    size_text(t, sizeof t, bytes);
    int tw = gfx_text_width(&font_ui, t);
    gfx_text(s, x + 16, y, &font_ui, name, GUI_C_TEXT, GFX_NONE, w - 16 - tw - 8);
    gfx_text(s, x + w - tw, y, &font_ui, t, GUI_C_TEXT, GFX_NONE, 0);
}

static void mw_paint(gui_win_t *w) {
    mw_t *t = w->data;
    const memstat_t *m = &t->m;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    char v[96], a[24], b[24], c[24];
    int pw = s->w - 2 * PAD, x = PAD + 8, iw = pw - 16, cw = (iw - 24) / 2, y = PAD;

    // Internal RAM
    uint32_t stat = m->ram_total - m->heap_total;
    snprintf(v, sizeof v, "%lu KB, %lu%% static", (unsigned long)(m->ram_total / 1024),
             (unsigned long)(((uint64_t)stat * 100 + m->ram_total / 2) / m->ram_total));
    panel(s, PAD, y, pw, 152, "Internal RAM", v);
    uint32_t rv[RK_N] = { m->fb, m->data, m->bss, m->heap_used, m->heap_free };
    uint8_t rc[RK_N];
    for (int k = 0; k < RK_N; k++) rc[k] = rk_color(k);
    strip(s, x, y + 26, iw, 16, rv, rc, RK_N, m->ram_total);
    int ly = y + 48;
    key(s, x, ly, cw, rc[RK_FB], "Frame buffer", m->fb);
    key(s, x, ly + 16, cw, rc[RK_DATA], "Code in RAM, set variables", m->data);
    key(s, x, ly + 32, cw, rc[RK_BSS], "Other variables", m->bss);
    key(s, x + cw + 24, ly, cw, rc[RK_HEAP], "Heap in use", m->heap_used);
    key(s, x + cw + 24, ly + 16, cw, rc[RK_FREE], "Heap free", m->heap_free);
    size_text(a, sizeof a, m->heap_reached);
    size_text(b, sizeof b, m->heap_top_free);
    snprintf(v, sizeof v, "Heap: the most it has reached is %s; %s free in one piece at the top.", a, b);
    gfx_text(s, x, ly + 54, &font_ui, v, GUI_C_TEXT_DIM, GFX_NONE, iw);
    for (int k = 0; k < 2; k++) {                           // the stacks: deepest use since start-up
        int sx = x + k * (cw + 24), sy = ly + 76;
        snprintf(v, sizeof v, "Core %d stack: deepest %lu of %lu bytes", k, (unsigned long)m->stack_peak[k], (unsigned long)m->stack_size[k]);
        gfx_text(s, sx, sy, &font_ui, v, GUI_C_TEXT, GFX_NONE, cw);
        gfx_fill(s, sx, sy + 17, cw, 6, VIDEO_RGB(219, 219, 255));
        int fw = m->stack_size[k] ? (int)((uint64_t)cw * m->stack_peak[k] / m->stack_size[k]) : 0;
        gfx_fill(s, sx, sy + 17, fw, 6, m->stack_peak[k] * 4 > m->stack_size[k] * 3 ? GUI_C_CLOSE : GUI_C_ACCENT);
    }
    y += 152 + PAD;

    // PSRAM
    if (m->psram) {
        size_text(a, sizeof a, m->psram_total);
        snprintf(v, sizeof v, "%s, %lu%% of the pool in use", a,
                 (unsigned long)(m->pool_total ? ((uint64_t)m->pool_used * 100 + m->pool_total / 2) / m->pool_total : 0));
    } else strcpy(v, "not found");
    panel(s, PAD, y, pw, 142, "PSRAM", v);
    if (m->psram) {
        uint32_t pv[5] = { m->psram_fixed, m->pool_gui, m->pool_sys, m->pool_programs, m->pool_total - m->pool_used };
        uint8_t pc[5] = { mk_color(MK_FIXED, 0), mk_color(MK_SHREDX, 0), mk_color(MK_SYSTEM, 0), mk_color(MK_PROGRAM, 0), 0xFF };
        strip(s, x, y + 26, iw, 16, pv, pc, 5, m->psram_fixed + m->pool_total);
        ly = y + 48;
        key(s, x, ly, cw, pc[0], "shred OS's own variables", pv[0]);
        key(s, x, ly + 16, cw, pc[1], "shredx (windows, apps)", pv[1]);
        key(s, x, ly + 32, cw, pc[2], "Borrowed by commands", pv[2]);
        key(s, x + cw + 24, ly, cw, pc[3], "Programs", pv[3]);
        key(s, x + cw + 24, ly + 16, cw, pc[4], "Free", pv[4]);
        size_text(a, sizeof a, m->pool_peak);
        size_text(b, sizeof b, m->pool_largest);
        snprintf(v, sizeof v, "Pool: the most ever in use is %s; the largest free block is %s.", a, b);
        gfx_text(s, x, ly + 54, &font_ui, v, GUI_C_TEXT_DIM, GFX_NONE, iw);
        int n = snprintf(v, sizeof v, "Programs:");
        bool any = false;
        for (int i = 0; i < APP_TASKS && n < (int)sizeof v - 1; i++) {
            const char *path = app_task_path(i);
            uint32_t bytes = app_task_memory(i);
            if (!path || !bytes) continue;
            const char *name = strrchr(path, '/');
            size_text(c, sizeof c, bytes);
            n += snprintf(v + n, sizeof v - (size_t)n, "%s %s %s", any ? "," : "", name ? name + 1 : path, c);
            any = true;
        }
        if (!any) snprintf(v, sizeof v, "Programs: none running");
        gfx_text(s, x, ly + 72, &font_ui, v, GUI_C_TEXT, GFX_NONE, iw);
    }
    y += 142 + PAD;

    // Over the last ten minutes
    int gh = s->h - y - PAD, gw = (pw - PAD) / 2;
    snprintf(v, sizeof v, "%lu%%", (unsigned long)(t->n ? t->heap[t->n - 1] : 0));
    panel(s, PAD, y, gw, gh, "Heap, last 10 min", v);
    graph(s, PAD + 8, y + 24, gw - 16, gh - 32, t->heap, t->n, 0, 100, rk_color(RK_HEAP), VIDEO_RGB(255, 182, 182));
    snprintf(v, sizeof v, "%lu%%", (unsigned long)(t->n ? t->pool[t->n - 1] : 0));
    panel(s, 2 * PAD + gw, y, gw, gh, "PSRAM pool, last 10 min", v);
    graph(s, 2 * PAD + gw + 8, y + 24, gw - 16, gh - 32, t->pool, t->n, 0, 100, mk_color(MK_PROGRAM, 0), VIDEO_RGB(182, 255, 182));
}

static void mw_sample(mw_t *t) {
    memstat_get(&t->m);
    if (t->n == SAMPLES) {
        memmove(t->heap, t->heap + 1, SAMPLES - 1);
        memmove(t->pool, t->pool + 1, SAMPLES - 1);
        t->n--;
    }
    const memstat_t *m = &t->m;
    t->heap[t->n] = (uint8_t)(m->heap_total ? ((uint64_t)m->heap_used * 100 + m->heap_total / 2) / m->heap_total : 0);
    t->pool[t->n] = (uint8_t)(m->pool_total ? ((uint64_t)m->pool_used * 100 + m->pool_total / 2) / m->pool_total : 0);
    t->n++;
}

static bool mw_event(gui_win_t *w, const gui_event_t *e) {
    mw_t *t = w->data;
    if (e->type == GUI_EV_TICK) {
        if (++t->since >= MW_EVERY) { t->since = 0; mw_sample(t); }        // the graphs: every 10 s
        else if (++t->ticks >= 20) { t->ticks = 0; memstat_get(&t->m); }   // the numbers: every second
        else return true;
        gui_window_repaint(w);
        return true;
    }
    return e->type == GUI_EV_RESIZE;
}

static void mw_destroy(gui_win_t *w) {
    gui_free(w->data);
    if (mw_win == w) mw_win = NULL;
}

static void memwin_open(void) {
    if (mw_win) { gui_window_show(mw_win); return; }
    gui_win_t *w = gui_window_new("Memory", icon_sysmon16, MW_W, MW_H, GUI_WIN_MINIMIZE);
    if (!w) return;
    mw_t *t = gui_alloc(sizeof *t);
    if (!t) { gui_window_close(w); return; }
    memset(t, 0, sizeof *t);
    w->data = t;
    w->paint = mw_paint;
    w->event = mw_event;
    w->destroy = mw_destroy;
    w->ticks = true;
    mw_win = w;
    mw_sample(t);
    gui_window_repaint(w);
}
