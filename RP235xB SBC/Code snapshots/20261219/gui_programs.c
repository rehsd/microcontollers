// shredx Programs: the desktop programs (.binx) in \shredx, as icons. A double
// click (or Enter) runs one. The list is read again whenever the window
// comes to the front, so programs copied in meanwhile show up. Doom and the
// NES emulator come first when they're installed: they aren't files but
// images in flash, which the board restarts into ('doom', 'nes').

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "doomboot.h"
#include "nesboot.h"

#define PG_W        420
#define PG_H        250
#define CELL_W      96
#define CELL_H      70
#define PAD         8
#define STATUS_H    22
#define PROGS_MAX   64

enum { PK_FILE, PK_DOOM, PK_NES };
typedef struct {
    char name[PROGS_MAX][40];       // file names (Doom and NES: the names shown)
    uint8_t kind[PROGS_MAX];        // PK_*
    int  n, nfiles, sel, top;       // top: first row shown
} pg_t;

static gui_win_t *pg_win;

// ---------------------------------------------------------------------------
// A program's own icon: NAME.icn beside NAME.binx (the program kit makes them
// from a PNG: tools/mkicon.py). "SXIC", version 1, 32 x 32 then 16 x 16, each
// pixel RGB332, GFX_KEY (0xE3) see-through: 1288 bytes. Kept once read (in
// PSRAM); read again after gui_program_icons_forget(). None: NULL, and the
// caller draws the usual one.
// ---------------------------------------------------------------------------

#define ICN_MAX     48
#define ICN_SIZE    (8 + 32 * 32 + 16 * 16)
typedef struct { char path[64]; bool have, fresh; uint8_t px[32 * 32 + 16 * 16]; } icn_t;
static icn_t __uninitialized_psram("gui") icns[ICN_MAX];
static int nicns;

// (entries stay where they are: a window's icon points into one; read again when next asked for)
void gui_program_icons_forget(void) { for (int i = 0; i < nicns; i++) icns[i].fresh = false; }

// path: the program's file ("/shredx/mines.binx")
const uint8_t *gui_program_icon(const char *path, int size) {
    if (!path || (size != 16 && size != 32)) return NULL;
    icn_t *c = NULL;
    for (int i = 0; i < nicns; i++) if (!strcasecmp(icns[i].path, path)) { c = &icns[i]; break; }
    if (!c) {
        if (strlen(path) >= sizeof icns[0].path || nicns == ICN_MAX) return NULL;     // (full: the usual icon)
        c = &icns[nicns++];
        snprintf(c->path, sizeof c->path, "%s", path);
        c->fresh = false;
    }
    if (!c->fresh) {
        c->fresh = true;
        static uint8_t __uninitialized_psram("gui") tmp[32 * 32 + 16 * 16];
        bool have = false;
        char ip[72];
        snprintf(ip, sizeof ip, "%s", path);
        char *dot = strrchr(ip, '.'), *sl = strrchr(ip, '/');
        if (dot && (!sl || dot > sl)) *dot = '\0';
        strncat(ip, ".icn", sizeof ip - strlen(ip) - 1);
        FIL f;
        if (f_open(&f, ip, FA_READ) == FR_OK) {
            uint8_t hd[8];
            UINT got = 0, got2 = 0;
            if (f_size(&f) == ICN_SIZE && f_read(&f, hd, 8, &got) == FR_OK && got == 8 && !memcmp(hd, "SXIC", 4) && hd[4] == 1 &&
                f_read(&f, tmp, sizeof tmp, &got2) == FR_OK && got2 == sizeof tmp) have = true;
            f_close(&f);
        }
        if (have) memcpy(c->px, tmp, sizeof tmp);
        c->have = have;
    }
    if (!c->have) return NULL;
    return size == 32 ? c->px : c->px + 32 * 32;
}

static void load(pg_t *p) {
    static gui_dir_t d;
    p->n = p->nfiles = 0;
    if (doom_installed()) { strcpy(p->name[p->n], "Doom"); p->kind[p->n++] = PK_DOOM; }
    if (nes_installed()) { strcpy(p->name[p->n], "NES"); p->kind[p->n++] = PK_NES; }
    if (gui_dir_load(&d, "/shredx", "*.binx", GUI_SORT_NAME, false)) {
        for (int i = 0; i < d.n && p->n < PROGS_MAX; i++) {
            if (d.e[i].attr & AM_DIR) continue;
            const char *nm = gui_dir_name(&d, i);
            if (strlen(nm) >= sizeof p->name[0]) continue;
            strcpy(p->name[p->n], nm);
            p->kind[p->n++] = PK_FILE;
            p->nfiles++;
        }
        gui_dir_free(&d);
    }
    if (p->sel >= p->n) p->sel = p->n - 1;
    if (p->sel < 0 && p->n) p->sel = 0;
}

static int cols(gui_win_t *w) { int c = (w->client.w - PAD) / CELL_W; return c < 1 ? 1 : c; }
static int rows_shown(gui_win_t *w) { int r = (w->client.h - STATUS_H - PAD) / CELL_H; return r < 1 ? 1 : r; }

static void label_of(const char *file, char *out, int n);
// The name shown: the file's without .binx, with a capital first letter,
// unless the file name has capitals of its own (MyGame.binx stays MyGame);
// a few names have their own way of being written
void gui_programs_label(const char *file, char *out, int n) { label_of(file, out, n); }

static void label_of(const char *file, char *out, int n) {
    static const char *const known[][2] = { { "qbasic", "QBasic" }, { "vb", "Visual Basic" } };
    snprintf(out, (size_t)n, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot) *dot = '\0';
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!strcasecmp(out, known[i][0])) { snprintf(out, (size_t)n, "%s", known[i][1]); return; }
    for (const char *q = out + 1; *q; q++) if (isupper((unsigned char)*q)) return;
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
        const uint8_t *icon = p->kind[i] == PK_DOOM ? icon_doom32 : p->kind[i] == PK_NES ? icon_nes32 : NULL;
        if (!icon) {
            char path[64];
            snprintf(path, sizeof path, "/shredx/%s", p->name[i]);
            icon = gui_program_icon(path, 32);
            if (!icon) icon = icon_app32;
        }
        if (sel) gfx_icon_tint(s, x + (CELL_W - 32) / 2, y + 4, icon, 32, GUI_C_ACCENT);
        else gfx_icon(s, x + (CELL_W - 32) / 2, y + 4, icon, 32);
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
    snprintf(t, sizeof t, "%d program%s in \\shredx%s", p->nfiles, p->nfiles == 1 ? "" : "s",
             p->n > p->nfiles ? "; Doom and NES restart the board into them" : "");
    gfx_text(&st, 8, (STATUS_H - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT_DIM, GFX_NONE, st.w - 16);
}

// Doom and NES: the board restarts into them, so it asks first
static void flash_answer(int b, void *ctx) {
    int kind = (int)(intptr_t)ctx;
    if (b != 0) return;
    if (kind == PK_DOOM) doomboot_handle("doom");    // (doesn't come back: the board restarts)
    else nesboot_handle("nes");
}

void gui_programs_flash(bool doom) {
    static const char *const b[] = { "Start", "Cancel" };
    gui_ask(NULL, doom ? "Doom" : "NES emulator",
                doom ? "The board restarts into Doom (shredx and anything open\n"
                       "close). Quit Doom from its menu to come back to shred OS."
                     : "The board restarts into the NES emulator (shredx and\n"
                       "anything open close); it lists the games in \\NES.\n"
                       "Settings > Return to boot loader comes back to shred OS.",
            b, 2, flash_answer, (void *)(intptr_t)(doom ? PK_DOOM : PK_NES));
}

static void run_sel(pg_t *p) {
    if (p->sel < 0 || p->sel >= p->n) return;
    if (p->kind[p->sel] != PK_FILE) { gui_programs_flash(p->kind[p->sel] == PK_DOOM); return; }
    char path[64];
    snprintf(path, sizeof path, "/shredx/%s", p->name[p->sel]);
    gui_run_program(path);
}

static void label_of(const char *file, char *out, int n);
static void pg_menu_chosen(int item, void *ctx) {
    gui_win_t *w = ctx;
    if (w != pg_win || !w->data) return;
    pg_t *p = w->data;
    if (p->sel < 0 || p->sel >= p->n) return;
    if (item == 0) run_sel(p);
    else if (item == 2) {
        char lab[40], target[64];
        label_of(p->name[p->sel], lab, sizeof lab);
        if (p->kind[p->sel] == PK_DOOM) snprintf(target, sizeof target, "@doom");
        else if (p->kind[p->sel] == PK_NES) snprintf(target, sizeof target, "@nes");
        else snprintf(target, sizeof target, "/shredx/%s", p->name[p->sel]);
        gui_desktop_add(lab, target);
    }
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
            gui_program_icons_forget();             // (icons copied in meanwhile show up too)
            load(p);
            gui_window_repaint(w);
            return true;
        case GUI_EV_MOUSE_DOWN: {
            int i = index_at(w, p, e->x, e->y);
            p->sel = i;
            gui_window_repaint(w);
            if (i >= 0 && e->button == SHRED_MOUSE_RIGHT) {
                static const char *const items[] = { "Open\tEnter", "-", "Add to desktop" };
                int sx, sy;
                gui_client_to_screen(w, e->x, e->y, &sx, &sy);
                gui_menu(w, sx, sy, items, 3, pg_menu_chosen, w);
                return true;
            }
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
