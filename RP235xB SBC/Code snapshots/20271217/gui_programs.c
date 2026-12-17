// shredx Programs: the desktop programs (.binx) in \shredx, as icons. A double
// click (or Enter) runs one. The list is read again whenever the window
// comes to the front, so programs copied in meanwhile show up.

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"

#define PG_W        420
#define PG_H        250
#define CELL_W      96
#define CELL_H      70
#define PAD         8
#define STATUS_H    22
#define PROGS_MAX   64

typedef struct {
    char name[PROGS_MAX][40];       // file names
    int  n, sel, top;               // top: first row shown
} pg_t;

static gui_win_t *pg_win;

static void load(pg_t *p) {
    static gui_dir_t d;
    p->n = 0;
    if (gui_dir_load(&d, "/shredx", "*.binx", GUI_SORT_NAME, false)) {
        for (int i = 0; i < d.n && p->n < PROGS_MAX; i++) {
            if (d.e[i].attr & AM_DIR) continue;
            const char *nm = gui_dir_name(&d, i);
            if (strlen(nm) >= sizeof p->name[0]) continue;
            strcpy(p->name[p->n++], nm);
        }
        gui_dir_free(&d);
    }
    if (p->sel >= p->n) p->sel = p->n - 1;
    if (p->sel < 0 && p->n) p->sel = 0;
}

static int cols(gui_win_t *w) { int c = (w->client.w - PAD) / CELL_W; return c < 1 ? 1 : c; }
static int rows_shown(gui_win_t *w) { int r = (w->client.h - STATUS_H - PAD) / CELL_H; return r < 1 ? 1 : r; }

static void label_of(const char *file, char *out, int n) {
    snprintf(out, (size_t)n, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot) *dot = '\0';
    out[0] = (char)toupper((unsigned char)out[0]);
}

static void pg_paint(gui_win_t *w) {
    pg_t *p = w->data;
    if (!p) return;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h - STATUS_H, GUI_C_WINDOW);
    int c = cols(w);
    for (int i = p->top * c; i < p->n; i++) {
        int r = i / c - p->top, k = i % c;
        if (r >= rows_shown(w) + 1) break;
        int x = PAD + k * CELL_W, y = PAD + r * CELL_H;
        char lab[40];
        label_of(p->name[i], lab, sizeof lab);
        bool sel = i == p->sel;
        if (sel) gfx_icon_tint(s, x + (CELL_W - 32) / 2, y + 4, icon_app32, 32, GUI_C_ACCENT);
        else gfx_icon(s, x + (CELL_W - 32) / 2, y + 4, icon_app32, 32);
        int tw = gfx_text_width(&font_ui, lab);
        if (tw > CELL_W - 6) tw = CELL_W - 6;
        int tx = x + (CELL_W - tw) / 2, ty = y + 42;
        if (sel) gfx_fill(s, tx - 3, ty - 1, tw + 6, font_ui.h + 3, GUI_C_SELECT);
        gfx_text(s, tx, ty, &font_ui, lab, GUI_C_TEXT, GFX_NONE, CELL_W - 6);
    }
    if (!p->n) {
        gfx_text(s, PAD + 8, PAD + 8, &font_ui_bold, "No programs here yet", GUI_C_TEXT, GFX_NONE, s->w - 2 * PAD);
        gfx_text(s, PAD + 8, PAD + 30, &font_ui, "Copy desktop programs (NAME.binx) into \\shredx on the", GUI_C_TEXT, GFX_NONE, s->w - 2 * PAD);
        gfx_text(s, PAD + 8, PAD + 46, &font_ui, "SD card. The program kit builds calc.binx and mines.binx.", GUI_C_TEXT, GFX_NONE, s->w - 2 * PAD);
    }
    gfx_surf_t st = gfx_sub(s, 0, s->h - STATUS_H, s->w, STATUS_H);
    gfx_fill(&st, 0, 0, st.w, st.h, GUI_C_FACE);
    char t[80];
    snprintf(t, sizeof t, "%d program%s in \\shredx", p->n, p->n == 1 ? "" : "s");
    gfx_text(&st, 8, (STATUS_H - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT_DIM, GFX_NONE, st.w - 16);
}

static void run_sel(pg_t *p) {
    if (p->sel < 0 || p->sel >= p->n) return;
    char path[64];
    snprintf(path, sizeof path, "/shredx/%s", p->name[p->sel]);
    gui_run_program(path);
}

static int index_at(gui_win_t *w, pg_t *p, int x, int y) {
    if (y >= w->client.h - STATUS_H || x < PAD || y < PAD) return -1;
    int k = (x - PAD) / CELL_W, r = (y - PAD) / CELL_H + p->top;
    if (k >= cols(w)) return -1;
    int i = r * cols(w) + k;
    return i < p->n ? i : -1;
}

static void show_sel(gui_win_t *w, pg_t *p) {
    if (p->sel < 0) return;
    int r = p->sel / cols(w);
    if (r < p->top) p->top = r;
    if (r >= p->top + rows_shown(w)) p->top = r - rows_shown(w) + 1;
}

static bool pg_event(gui_win_t *w, const gui_event_t *e) {
    pg_t *p = w->data;
    if (!p) return false;
    int c = cols(w);
    switch (e->type) {
        case GUI_EV_FOCUS:
            load(p);
            gui_window_repaint(w);
            return true;
        case GUI_EV_MOUSE_DOWN: {
            int i = index_at(w, p, e->x, e->y);
            p->sel = i;
            gui_window_repaint(w);
            if (i >= 0 && e->dbl && e->button == SHRED_MOUSE_LEFT) run_sel(p);
            return true;
        }
        case GUI_EV_WHEEL: {
            int max = (p->n + c - 1) / c - rows_shown(w);
            p->top -= e->wheel;
            if (p->top > max) p->top = max;
            if (p->top < 0) p->top = 0;
            gui_window_repaint(w);
            return true;
        }
        case GUI_EV_KEY: {
            int s = p->sel < 0 ? 0 : p->sel;
            switch (e->key) {
                case HID_KEY_ENTER: case HID_KEY_KEYPAD_ENTER: run_sel(p); return true;
                case HID_KEY_ARROW_RIGHT: s++; break;
                case HID_KEY_ARROW_LEFT:  s--; break;
                case HID_KEY_ARROW_DOWN:  s += c; break;
                case HID_KEY_ARROW_UP:    s -= c; break;
                case HID_KEY_HOME:        s = 0; break;
                case HID_KEY_END:         s = p->n - 1; break;
                case HID_KEY_F5:          load(p); gui_window_repaint(w); return true;
                default: return false;
            }
            if (!p->n) return true;
            if (s < 0) s = 0;
            if (s >= p->n) s = p->n - 1;
            p->sel = s;
            show_sel(w, p);
            gui_window_repaint(w);
            return true;
        }
        case GUI_EV_RESIZE:
            return true;
    }
    return false;
}

static void pg_destroy(gui_win_t *w) {
    gui_free(w->data);
    if (pg_win == w) pg_win = NULL;
}

void gui_programs_open(void) {
    if (pg_win) {                                   // already open: bring it up, read the folder again
        load(pg_win->data);
        gui_window_show(pg_win);
        gui_window_repaint(pg_win);
        return;
    }
    pg_t *p = gui_alloc(sizeof *p);
    if (!p) { gui_message("Programs", "Not enough memory."); return; }
    memset(p, 0, sizeof *p);
    p->sel = -1;
    load(p);
    gui_win_t *w = gui_window_new("Programs", icon_programs16, PG_W, PG_H, GUI_WIN_NORMAL);
    if (!w) { gui_free(p); return; }
    w->data = p;
    w->paint = pg_paint;
    w->event = pg_event;
    w->destroy = pg_destroy;
    w->min_w = CELL_W + 2 * PAD;
    w->min_h = CELL_H + STATUS_H + PAD;
    pg_win = w;
    gui_window_repaint(w);
}
