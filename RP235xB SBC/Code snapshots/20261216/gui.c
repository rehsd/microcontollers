// The graphical desktop: window manager, compositor, taskbar, start menu,
// desktop icons. See gui.h.

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "tusb.h"                   // HID key codes
#include "gui.h"
#include "video.h"
#include "vterm.h"
#include "mouse.h"
#include "keyboard.h"
#include "psramctl.h"
#include "rtc.h"
#include "console.h"
#include "player.h"
#include "app.h"
#include "ff.h"

#define GUI_MAX_WIN     16
#define ICON_CELL_W     84          // desktop icons: a column on the left
#define ICON_CELL_H     49          // (nine of them fit in the 452 rows above the taskbar)
#define BAND_ROWS       16
#define DIRTY_MAX       24
#define COMPOSE_MS      12          // at most this often (about 80 per second)
#define DBL_CLICK_MS    450
#define TICK_MS         50

// ---------------------------------------------------------------------------
// PSRAM for window pictures: 3 MB above the program area (programs load at
// 0x11400000 and use 1 MB), plus what's left between shred OS's own PSRAM
// variables and the program area (about 1 MB). A first-fit list of blocks.
// ---------------------------------------------------------------------------

#ifndef GUI_HOST
#define POOL_BASE   ((uintptr_t)0x11500000u)
#define POOL_LOW_END ((uintptr_t)0x11400000u)       // SHRED_APP_BASE
extern char __psram_end__;                          // (linker) end of shred OS's own PSRAM use
#else
extern uint8_t host_pool[];                 // (the PC test build)
#define POOL_BASE   ((uintptr_t)host_pool)
#endif
#define POOL_SIZE   0x00300000u
#define POOL_BLOCKS 64

typedef struct { uintptr_t addr; uint32_t size; bool used; } block_t;
static block_t blocks[POOL_BLOCKS];         // in address order
static int nblocks;
static uint32_t pool_used, pool_total;

static void pool_init(void) {
    nblocks = 0;
#ifndef GUI_HOST
    uintptr_t low = ((uintptr_t)&__psram_end__ + 4095u) & ~(uintptr_t)4095u;
    if (low + 65536u <= POOL_LOW_END) blocks[nblocks++] = (block_t){ low, (uint32_t)(POOL_LOW_END - low), false };
#endif
    blocks[nblocks++] = (block_t){ POOL_BASE, POOL_SIZE, false };
    pool_total = 0;
    for (int i = 0; i < nblocks; i++) pool_total += blocks[i].size;
    pool_used = 0;
}

void *gui_alloc(uint32_t bytes) {
    bytes = (bytes + 31u) & ~31u;
    for (int i = 0; i < nblocks; i++) {
        block_t *b = &blocks[i];
        if (b->used || b->size < bytes) continue;
        if (b->size > bytes && nblocks < POOL_BLOCKS) {         // split off the rest
            memmove(&blocks[i + 2], &blocks[i + 1], sizeof(block_t) * (size_t)(nblocks - i - 1));
            blocks[i + 1] = (block_t){ b->addr + bytes, b->size - bytes, false };
            b->size = bytes;
            nblocks++;
        }
        b->used = true;
        pool_used += b->size;
        return (void *)b->addr;
    }
    return NULL;
}

static bool touching(int i) { return blocks[i].addr + blocks[i].size == blocks[i + 1].addr; }

void gui_free(void *p) {
    if (!p) return;
    uintptr_t addr = (uintptr_t)p;
    for (int i = 0; i < nblocks; i++) {
        if (blocks[i].addr != addr || !blocks[i].used) continue;
        blocks[i].used = false;
        pool_used -= blocks[i].size;
        if (i + 1 < nblocks && !blocks[i + 1].used && touching(i)) {        // join with the next free block
            blocks[i].size += blocks[i + 1].size;
            memmove(&blocks[i + 1], &blocks[i + 2], sizeof(block_t) * (size_t)(nblocks - i - 2));
            nblocks--;
        }
        if (i > 0 && !blocks[i - 1].used && touching(i - 1)) {              // and the one before
            blocks[i - 1].size += blocks[i].size;
            memmove(&blocks[i], &blocks[i + 1], sizeof(block_t) * (size_t)(nblocks - i - 1));
            nblocks--;
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

static bool running, suspended;
static gui_win_t *wins[GUI_MAX_WIN];        // bottom to top
static int nwins;
static gfx_surf_t screen;                   // the frame buffer
static gfx_surf_t desk;                     // desktop picture (PSRAM)
static gfx_surf_t bar;                      // taskbar picture (PSRAM)
static uint8_t band[GUI_W * BAND_ROWS];     // where the screen is put together

static gfx_rect_t dirty[DIRTY_MAX];
static int ndirty;
static absolute_time_t compose_at, tick_at, clock_at;
static int last_minute = -1;

// Pointer
static int mx = GUI_W / 2, my = GUI_H / 2;
static uint8_t mbuttons;

// Dragging
enum { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE, DRAG_BUTTON, DRAG_CLIENT };
static int drag;
static gui_win_t *drag_win;
static int drag_dx, drag_dy, drag_part;
static gfx_rect_t resize_rect;              // the outline while resizing

// Title bar buttons
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_CLOSE, HIT_MAX, HIT_MIN, HIT_RIGHT, HIT_BOTTOM, HIT_CORNER };
static gui_win_t *hover_win;
static int hover_part;

// Double clicks
static absolute_time_t last_click_at;
static int last_click_x, last_click_y;

// Start menu
static bool menu_open;
static gfx_surf_t menu;
static gfx_rect_t menu_r;
static int menu_hover = -1;

// Desktop icons
static int icon_sel = -1;

// An app's pop-up (a menu)
static struct {
    bool open;
    gfx_surf_t s;
    gfx_rect_t r;
    gui_win_t *owner;
    const gui_popup_ops_t *ops;
    void *ctx;
} pop;

// Clipboard
#define CLIP_MAX (64 * 1024)
static char *clip;
static int clip_len;

static void message_about(void);
static void gui_stop(void);

typedef struct { const char *label, *short_label; const uint8_t *icon32, *icon16; void (*open)(void); } launcher_t;
static void exit_gui(void) { gui_stop(); }
static void open_files(void) { gui_files_open(NULL); }
static void open_notepad(void) { gui_notepad_open(NULL); }
static void open_paint(void) { gui_paint_open(NULL); }
static void open_viewer(void) { gui_viewer_open(NULL); }
static const launcher_t apps[] = {
    { "Files",          "Files",    icon_folder32,   icon_folder16,   open_files },
    { "Notepad",        "Notepad",  icon_notepad32,  icon_notepad16,  open_notepad },
    { "Paint",          "Paint",    icon_paint32,    icon_paint16,    open_paint },
    { "Image viewer",   "Pictures", icon_image32,    icon_image16,    open_viewer },
    { "System monitor", "System",   icon_sysmon32,   icon_sysmon16,   gui_sysmon_open },
    { "Hardware",       "Hardware", icon_hardware32, icon_hardware16, gui_hwinfo_open },
    { "Terminal",       "Terminal", icon_terminal32, icon_terminal16, gui_term_open },
    { "Programs",       "Programs", icon_programs32, icon_programs16, gui_programs_open },
    { "About shred OS", "About",    icon_about32,    icon_about16,    message_about },
};
#define NAPPS ((int)(sizeof apps / sizeof apps[0]))

// The start menu: the apps, a line, then leaving the GUI
#define MENU_ITEM_H 28
#define MENU_W      200
#define MENU_HEAD_H 34
static const launcher_t menu_end = { "Exit to text console", "Exit", icon_power32, icon_power16, exit_gui };
#define MENU_ITEMS  (NAPPS + 1)

// ---------------------------------------------------------------------------
// Dirty areas
// ---------------------------------------------------------------------------

static void mark(gfx_rect_t r) {
    if (!gfx_rect_clip(&r, gfx_rect(0, 0, GUI_W, GUI_H))) return;
    for (int i = 0; i < ndirty; i++) {
        if (gfx_rect_overlap(dirty[i], r)) {                    // merge with one it touches
            dirty[i] = gfx_rect_union(dirty[i], r);
            return;
        }
    }
    if (ndirty < DIRTY_MAX) { dirty[ndirty++] = r; return; }
    for (int i = 1; i < ndirty; i++) dirty[0] = gfx_rect_union(dirty[0], dirty[i]);
    dirty[0] = gfx_rect_union(dirty[0], r);
    ndirty = 1;
}

static void mark_all(void) { ndirty = 0; mark(gfx_rect(0, 0, GUI_W, GUI_H)); }

static gfx_rect_t cursor_rect(void) { return gfx_rect(mx, my, 12, 19); }

void gui_dirty(gui_win_t *w, gfx_rect_t r) {
    if (!w || !w->visible || w->minimized) return;
    gfx_rect_t c = gfx_rect(0, 0, w->client.w, w->client.h);
    if (!gfx_rect_clip(&r, c)) return;
    int ox = (int)(w->client.px - w->surf.px) % w->surf.stride;
    int oy = (int)(w->client.px - w->surf.px) / w->surf.stride;
    mark(gfx_rect(w->r.x + ox + r.x, w->r.y + oy + r.y, r.w, r.h));
}

// ---------------------------------------------------------------------------
// Compositor
// ---------------------------------------------------------------------------

// The pointer: 1 = black, 2 = white
static const char *const arrow[19] = {
    "1           ", "11          ", "121         ", "1221        ", "12221       ",
    "122221      ", "1222221     ", "12222221    ", "122222221   ", "1222222221  ",
    "12222222221 ", "122222111111", "1221221     ", "121 1221    ", "11  1221    ",
    "1    1221   ", "     1221   ", "      121   ", "      11    ",
};

// Copy the part of a picture at screen position (sx, sy) that falls into the band
static void put(const gfx_surf_t *b, int bx, int by, const gfx_surf_t *src, int sx, int sy) {
    gfx_blit(b, sx - bx, sy - by, src, 0, 0, src->w, src->h);
}

static void outline(const gfx_surf_t *b, int bx, int by, gfx_rect_t r) {
    for (int t = 0; t < 2; t++) {
        gfx_frame(b, r.x - bx + t, r.y - by + t, r.w - 2 * t, r.h - 2 * t, t ? 0xFF : GUI_C_FRAME);
    }
}

static void compose(gfx_rect_t r) {
    for (int y0 = r.y; y0 < r.y + r.h; y0 += BAND_ROWS) {
        int bh = r.y + r.h - y0;
        if (bh > BAND_ROWS) bh = BAND_ROWS;
        gfx_surf_t b = { band, r.w, bh, r.w };
        put(&b, r.x, y0, &desk, 0, 0);
        for (int i = 0; i < nwins; i++) {
            gui_win_t *w = wins[i];
            if (w->visible && !w->minimized) put(&b, r.x, y0, &w->surf, w->r.x, w->r.y);
        }
        if (pop.open) put(&b, r.x, y0, &pop.s, pop.r.x, pop.r.y);
        if (menu_open) put(&b, r.x, y0, &menu, menu_r.x, menu_r.y);
        put(&b, r.x, y0, &bar, 0, GUI_DESK_H);
        if (drag == DRAG_RESIZE) outline(&b, r.x, y0, resize_rect);
        for (int py = 0; py < 19; py++) {                       // the pointer, on top
            int yy = my + py - y0;
            if (yy < 0 || yy >= bh) continue;
            for (int px = 0; px < 12; px++) {
                char c = arrow[py][px];
                int xx = mx + px - r.x;
                if (c == ' ' || xx < 0 || xx >= r.w) continue;
                band[yy * r.w + xx] = c == '1' ? 0x00 : 0xFF;
            }
        }
        for (int i = 0; i < bh; i++) memcpy(screen.px + (y0 + i) * GUI_W + r.x, band + i * r.w, (size_t)r.w);
    }
}

static void flush(void) {
    if (!ndirty || !time_reached(compose_at)) return;
    for (int i = 0; i < ndirty; i++) compose(dirty[i]);
    ndirty = 0;
    compose_at = make_timeout_time_ms(COMPOSE_MS);
}

// ---------------------------------------------------------------------------
// Window frames
// ---------------------------------------------------------------------------

#define BTN_W   28

static int buttons_of(const gui_win_t *w) {     // how many title bar buttons
    return 1 + ((w->flags & GUI_WIN_MAXIMIZE) ? 1 : 0) + ((w->flags & GUI_WIN_MINIMIZE) ? 1 : 0);
}

// Which title bar button is at index i from the right: close, max, min
static int button_part(const gui_win_t *w, int i) {
    if (i == 0) return HIT_CLOSE;
    if (i == 1 && (w->flags & GUI_WIN_MAXIMIZE)) return HIT_MAX;
    return HIT_MIN;
}

static void paint_frame(gui_win_t *w) {
    gfx_surf_t *s = &w->surf;
    bool active = gui_window_active(w);
    uint8_t bg = active ? GUI_C_ACCENT : GUI_C_INACTIVE;
    gfx_frame(s, 0, 0, s->w, s->h, GUI_C_FRAME);
    gfx_fill(s, 1, 1, s->w - 2, GUI_TITLE_H, bg);
    int tx = 8;
    if (w->icon16) { gfx_icon(s, 6, 1 + (GUI_TITLE_H - 16) / 2, w->icon16, 16); tx = 28; }
    int nb = buttons_of(w);
    gfx_text(s, tx, 1 + (GUI_TITLE_H - font_ui_bold.h) / 2, &font_ui_bold, w->title, 0xFF, GFX_NONE,
             s->w - 1 - nb * BTN_W - tx - 4);
    for (int i = 0; i < nb; i++) {
        int part = button_part(w, i);
        int bx = s->w - 1 - (i + 1) * BTN_W, by = 1;
        bool hot = hover_win == w && hover_part == part;
        uint8_t fill = hot ? (part == HIT_CLOSE ? GUI_C_CLOSE : GUI_C_ACCENT_HI) : bg;
        gfx_fill(s, bx, by, BTN_W, GUI_TITLE_H, fill);
        int cx = bx + BTN_W / 2, cy = by + GUI_TITLE_H / 2;
        if (part == HIT_CLOSE) {
            for (int d = -4; d <= 4; d++) {
                gfx_pixel(s, cx + d, cy + d, 0xFF); gfx_pixel(s, cx + d + 1, cy + d, 0xFF);
                gfx_pixel(s, cx + d, cy - d, 0xFF); gfx_pixel(s, cx + d + 1, cy - d, 0xFF);
            }
        } else if (part == HIT_MAX) {
            if (w->maximized) {
                gfx_frame(s, cx - 4, cy - 2, 7, 7, 0xFF);
                gfx_hline(s, cx - 2, cy - 4, 7, 0xFF); gfx_vline(s, cx + 4, cy - 4, 7, 0xFF);
            } else {
                gfx_frame(s, cx - 4, cy - 4, 9, 9, 0xFF);
                gfx_hline(s, cx - 4, cy - 3, 9, 0xFF);
            }
        } else {
            gfx_fill(s, cx - 4, cy + 3, 9, 2, 0xFF);
        }
    }
    mark(gfx_rect(w->r.x, w->r.y, w->r.w, GUI_TITLE_H + 1));
}

static int hit(const gui_win_t *w, int x, int y) {
    if (!w->visible || w->minimized || !gfx_rect_has(w->r, x, y)) return HIT_NONE;
    int lx = x - w->r.x, ly = y - w->r.y;
    bool resizable = (w->flags & GUI_WIN_RESIZE) && !w->maximized;
    if (resizable) {
        bool right = lx >= w->r.w - 5, bottom = ly >= w->r.h - 5;
        if (right && bottom) return HIT_CORNER;
        if (lx >= w->r.w - 12 && ly >= w->r.h - 12 && (right || bottom)) return HIT_CORNER;
        if (right && ly > GUI_TITLE_H) return HIT_RIGHT;
        if (bottom) return HIT_BOTTOM;
    }
    if (ly <= GUI_TITLE_H) {
        int nb = buttons_of(w);
        int fromright = (w->r.w - 1 - lx) / BTN_W;
        if (lx < w->r.w - 1 && fromright < nb) return button_part(w, fromright);
        return HIT_TITLE;
    }
    return HIT_CLIENT;
}

// ---------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------

static int index_of(const gui_win_t *w) {
    for (int i = 0; i < nwins; i++) if (wins[i] == w) return i;
    return -1;
}

static gui_win_t *top_window(void) {
    for (int i = nwins - 1; i >= 0; i--) if (wins[i]->visible && !wins[i]->minimized) return wins[i];
    return NULL;
}

bool gui_window_active(const gui_win_t *w) { return w && w == top_window(); }

static bool taskbar_stale;

static void send(gui_win_t *w, const gui_event_t *e) {
    if (w && w->event) w->event(w, e);
}

static void send_simple(gui_win_t *w, int type) {
    gui_event_t e = { .type = type };
    send(w, &e);
}

static void mark_window(gui_win_t *w) { mark(w->r); }

// Bring to the top (and so active); a window waiting on a dialog brings the
// dialog up above it
static void raise_window(gui_win_t *w) {
    while (w->modal && index_of(w->modal) >= 0 && w->modal->visible) {
        gui_win_t *d = w->modal;
        int i = index_of(w);                                // the owner just below its dialog
        memmove(&wins[i], &wins[i + 1], sizeof(wins[0]) * (size_t)(nwins - i - 1));
        wins[nwins - 1] = w;
        mark_window(w);
        w = d;
    }
    gui_win_t *was = top_window();
    int i = index_of(w);
    if (i < 0) return;
    memmove(&wins[i], &wins[i + 1], sizeof(wins[0]) * (size_t)(nwins - i - 1));
    wins[nwins - 1] = w;
    if (was != w) {
        if (was) { paint_frame(was); send_simple(was, GUI_EV_BLUR); }
        paint_frame(w);
        send_simple(w, GUI_EV_FOCUS);
        mark_window(w);
    }
    taskbar_stale = true;
}

// After hiding or closing the active one: the next becomes active
static void activate_top(void) {
    gui_win_t *t = top_window();
    if (t) { paint_frame(t); send_simple(t, GUI_EV_FOCUS); }
    taskbar_stale = true;
}

// Give the window a picture for its rectangle (keeps the old one if out of memory)
static bool set_rect(gui_win_t *w, gfx_rect_t r) {
    if (r.w != w->r.w || r.h != w->r.h || !w->surf.px) {
        uint8_t *px = gui_alloc((uint32_t)(r.w * r.h));
        if (!px) return false;
        gui_free(w->surf.px);
        w->surf = (gfx_surf_t){ px, r.w, r.h, r.w };
        w->client = gfx_sub(&w->surf, GUI_BORDER, GUI_BORDER + GUI_TITLE_H,
                            r.w - 2 * GUI_BORDER, r.h - 2 * GUI_BORDER - GUI_TITLE_H);
        gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_WINDOW);
        w->r = r;
        paint_frame(w);
        gui_event_t e = { .type = GUI_EV_RESIZE };
        send(w, &e);
        if (w->paint) w->paint(w);
        return true;
    }
    w->r = r;
    return true;
}

gui_win_t *gui_window_new(const char *title, const uint8_t *icon16, int cw, int ch, uint8_t flags) {
    if (!running || nwins >= GUI_MAX_WIN) return NULL;
    gui_win_t *w = gui_alloc(sizeof *w);
    if (!w) return NULL;
    memset(w, 0, sizeof *w);
    strncpy(w->title, title, sizeof w->title - 1);
    w->icon16 = icon16;
    w->flags = flags;
    w->min_w = 120;
    w->min_h = 40;
    int ow = cw + 2 * GUI_BORDER, oh = ch + 2 * GUI_BORDER + GUI_TITLE_H;
    if (ow > GUI_W) ow = GUI_W;
    if (oh > GUI_DESK_H) oh = GUI_DESK_H;
    // Centered, a step down and right for each window open; clear of the
    // desktop icons on the left if there's room
    int x = (GUI_W - ow) / 2 + (nwins % 5) * 20 - 40, y = (GUI_DESK_H - oh) / 2 + (nwins % 5) * 20 - 40;
    if (x < ICON_CELL_W + 12 && ICON_CELL_W + 12 + ow <= GUI_W) x = ICON_CELL_W + 12;
    if (x + ow > GUI_W) x = GUI_W - ow;
    if (y + oh > GUI_DESK_H) y = GUI_DESK_H - oh;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    gui_win_t *prev = top_window();
    wins[nwins++] = w;
    if (!set_rect(w, gfx_rect(x, y, ow, oh))) { nwins--; gui_free(w); return NULL; }
    w->visible = true;
    if (prev) { paint_frame(prev); send_simple(prev, GUI_EV_BLUR); }
    paint_frame(w);
    mark_window(w);
    taskbar_stale = true;
    return w;
}

void gui_window_resize(gui_win_t *w, int cw, int ch) {
    if (index_of(w) < 0) return;
    int ow = cw + 2 * GUI_BORDER, oh = ch + 2 * GUI_BORDER + GUI_TITLE_H;
    if (ow > GUI_W) ow = GUI_W;
    if (oh > GUI_DESK_H) oh = GUI_DESK_H;
    int x = w->r.x, y = w->r.y;
    if (x + ow > GUI_W) x = GUI_W - ow;
    if (y + oh > GUI_DESK_H) y = GUI_DESK_H - oh;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    mark_window(w);
    w->maximized = false;
    if (set_rect(w, gfx_rect(x, y, ow, oh))) mark_window(w);
}

void gui_window_repaint(gui_win_t *w) {
    if (w->paint) w->paint(w);
    gui_dirty(w, gfx_rect(0, 0, w->client.w, w->client.h));
}

void gui_window_title(gui_win_t *w, const char *title) {
    strncpy(w->title, title, sizeof w->title - 1);
    paint_frame(w);
    taskbar_stale = true;
}

void gui_window_show(gui_win_t *w) {
    if (index_of(w) < 0) return;
    w->visible = true;
    w->minimized = false;
    raise_window(w);
    mark_window(w);
}

static void hide_window(gui_win_t *w, bool minimize) {
    bool was_top = w == top_window();
    if (minimize) w->minimized = true; else w->visible = false;
    if (hover_win == w) hover_win = NULL;
    if (drag_win == w) { drag = DRAG_NONE; drag_win = NULL; }
    mark_window(w);
    if (was_top) { send_simple(w, GUI_EV_BLUR); activate_top(); }
    taskbar_stale = true;
}

void gui_window_close(gui_win_t *w) {
    int i = index_of(w);
    if (i < 0) return;
    if (w->flags & GUI_WIN_HIDE_CLOSE) { hide_window(w, false); return; }
    bool was_top = w == top_window();
    mark_window(w);
    if (pop.open && pop.owner == w) gui_popup_close();
    for (bool more = true; more; ) {                        // its dialogs go with it
        more = false;
        for (int k = 0; k < nwins; k++)
            if (wins[k]->owner == w) { wins[k]->owner = NULL; gui_window_close(wins[k]); more = true; break; }
    }
    i = index_of(w);
    if (w->owner && w->owner->modal == w) { w->owner->modal = NULL; paint_frame(w->owner); }
    if (w->destroy) w->destroy(w);
    memmove(&wins[i], &wins[i + 1], sizeof(wins[0]) * (size_t)(nwins - i - 1));
    nwins--;
    if (hover_win == w) hover_win = NULL;
    if (drag_win == w) { drag = DRAG_NONE; drag_win = NULL; }
    gui_free(w->surf.px);
    gui_free(w);
    if (was_top) activate_top();
    taskbar_stale = true;
}

static void try_close(gui_win_t *w) {
    gui_event_t e = { .type = GUI_EV_CLOSE };
    if (w->event && w->event(w, &e)) return;               // the app said no (or will close it itself)
    gui_window_close(w);
}

static void toggle_maximize(gui_win_t *w) {
    if (!(w->flags & GUI_WIN_MAXIMIZE)) return;
    mark_window(w);
    if (w->maximized) {
        w->maximized = false;
        set_rect(w, w->normal);
    } else {
        w->normal = w->r;
        w->maximized = true;
        if (!set_rect(w, gfx_rect(0, 0, GUI_W, GUI_DESK_H))) w->maximized = false;
    }
    paint_frame(w);
    mark_window(w);
}

// ---------------------------------------------------------------------------
// Desktop, taskbar, start menu
// ---------------------------------------------------------------------------


static gfx_rect_t icon_cell(int i) { return gfx_rect(8, 8 + i * ICON_CELL_H, ICON_CELL_W, ICON_CELL_H - 4); }

static void paint_desktop(void) {
    gfx_fill(&desk, 0, 0, GUI_W, GUI_H, GUI_C_DESKTOP);
    for (int i = 0; i < NAPPS; i++) {
        gfx_rect_t c = icon_cell(i);
        bool sel = i == icon_sel;
        int ix = c.x + (c.w - 32) / 2;
        if (sel) gfx_icon_tint(&desk, ix, c.y + 1, apps[i].icon32, 32, GUI_C_ACCENT);
        else gfx_icon(&desk, ix, c.y + 1, apps[i].icon32, 32);
        int tw = gfx_text_width(&font_ui, apps[i].short_label);
        if (tw > c.w - 4) tw = c.w - 4;
        int tx = c.x + (c.w - tw) / 2, ty = c.y + 33;
        if (sel) gfx_fill(&desk, tx - 2, ty - 1, tw + 4, font_ui.h + 2, GUI_C_ACCENT);
        else gfx_text(&desk, tx + 1, ty + 1, &font_ui, apps[i].short_label, 0x00, GFX_NONE, c.w - 4);    // a shadow
        gfx_text(&desk, tx, ty, &font_ui, apps[i].short_label, 0xFF, GFX_NONE, c.w - 4);
    }
    mark(gfx_rect(0, 0, GUI_W, GUI_DESK_H));
}

#define START_W     70
#define TASK_X0     (START_W + 8)
#define TASK_W_MAX  140
#define CLOCK_W     76

static int task_count(void) {
    int n = 0;
    for (int i = 0; i < nwins; i++) if ((wins[i]->visible || wins[i]->minimized) && !wins[i]->owner) n++;
    return n;
}

static int task_width(void) {
    int n = task_count();
    if (!n) return TASK_W_MAX;
    int room = GUI_W - CLOCK_W - TASK_X0 - 4;
    int w = room / n - 4;
    return w > TASK_W_MAX ? TASK_W_MAX : w;
}

// The windows in the order they were opened (the taskbar doesn't reorder)
static gui_win_t *order[GUI_MAX_WIN];
static int norder;

static void order_sync(void) {
    int k = 0;                                              // drop closed windows
    for (int i = 0; i < norder; i++) if (index_of(order[i]) >= 0) order[k++] = order[i];
    norder = k;
    for (int i = 0; i < nwins; i++) {                       // add new ones
        bool found = false;
        for (int j = 0; j < norder; j++) if (order[j] == wins[i]) found = true;
        if (!found) order[norder++] = wins[i];
    }
}

static void paint_taskbar(void) {
    order_sync();
    gfx_fill(&bar, 0, 0, GUI_W, GUI_TASKBAR_H, GUI_C_TASKBAR);
    gfx_fill(&bar, 3, 3, START_W, GUI_TASKBAR_H - 6, menu_open ? GUI_C_ACCENT_HI : GUI_C_ACCENT);
    gfx_icon(&bar, 9, (GUI_TASKBAR_H - 16) / 2, icon_logo16, 16);
    gfx_text(&bar, 30, (GUI_TASKBAR_H - font_ui_bold.h) / 2, &font_ui_bold, "shred", 0xFF, GFX_NONE, 0);
    int x = TASK_X0, tw = task_width();
    gui_win_t *top = top_window();
    for (int i = 0; i < norder; i++) {
        gui_win_t *w = order[i];
        if ((!w->visible && !w->minimized) || w->owner) continue;      // (dialogs: not on the taskbar)
        bool act = w == top || (top && top->owner == w);
        gfx_fill(&bar, x, 3, tw, GUI_TASKBAR_H - 6, act ? GUI_C_TASK_HI : VIDEO_RGB(36, 73, 85));
        if (act) gfx_fill(&bar, x + 2, GUI_TASKBAR_H - 5, tw - 4, 2, VIDEO_RGB(73, 219, 255));
        int tx = x + 6;
        if (w->icon16) { gfx_icon(&bar, x + 4, (GUI_TASKBAR_H - 16) / 2, w->icon16, 16); tx = x + 24; }
        gfx_text(&bar, tx, (GUI_TASKBAR_H - font_ui.h) / 2, &font_ui, w->title,
                 act ? 0xFF : GUI_C_FACE, GFX_NONE, x + tw - tx - 4);
        x += tw + 4;
    }
    rtc_datetime_t t;
    char clock[16] = "";
    if (rtc_get(&t)) {
        snprintf(clock, sizeof clock, "%d:%02d %s", t.hour % 12 ? t.hour % 12 : 12, t.minute, t.hour < 12 ? "AM" : "PM");
        last_minute = t.minute;
    }
    int cw = gfx_text_width(&font_ui, clock);
    gfx_text(&bar, GUI_W - 10 - cw, (GUI_TASKBAR_H - font_ui.h) / 2, &font_ui, clock, 0xFF, GFX_NONE, 0);
    mark(gfx_rect(0, GUI_DESK_H, GUI_W, GUI_TASKBAR_H));
    taskbar_stale = false;
}

// Which window's taskbar button is at x (NULL: none)
static gui_win_t *task_at(int x) {
    order_sync();
    int bx = TASK_X0, tw = task_width();
    for (int i = 0; i < norder; i++) {
        gui_win_t *w = order[i];
        if ((!w->visible && !w->minimized) || w->owner) continue;
        if (x >= bx && x < bx + tw) return w;
        bx += tw + 4;
    }
    return NULL;
}

static const launcher_t *menu_item(int i) { return i < NAPPS ? &apps[i] : &menu_end; }

static int menu_item_y(int i) { return MENU_HEAD_H + i * MENU_ITEM_H + (i >= NAPPS ? 9 : 0); }

static void paint_menu(void) {
    gfx_fill(&menu, 0, 0, menu.w, menu.h, GUI_C_WINDOW);
    gfx_frame(&menu, 0, 0, menu.w, menu.h, GUI_C_FRAME);
    gfx_fill(&menu, 1, 1, menu.w - 2, MENU_HEAD_H - 2, GUI_C_ACCENT);
    gfx_icon(&menu, 10, (MENU_HEAD_H - 16) / 2, icon_logo16, 16);
    gfx_text(&menu, 34, (MENU_HEAD_H - font_ui_bold.h) / 2, &font_ui_bold, "shred OS " CURRENT_BUILD_VERSION, 0xFF, GFX_NONE, 0);
    for (int i = 0; i < MENU_ITEMS; i++) {
        const launcher_t *it = menu_item(i);
        int y = menu_item_y(i);
        if (i == NAPPS) gfx_hline(&menu, 8, y - 5, menu.w - 16, GUI_C_FACE);
        if (i == menu_hover) gfx_fill(&menu, 2, y, menu.w - 4, MENU_ITEM_H, GUI_C_SELECT);
        gfx_icon(&menu, 12, y + (MENU_ITEM_H - 16) / 2, it->icon16, 16);
        gfx_text(&menu, 38, y + (MENU_ITEM_H - font_ui.h) / 2, &font_ui, it->label, GUI_C_TEXT, GFX_NONE, 0);
    }
    mark(menu_r);
}

static void menu_show(bool open) {
    if (open == menu_open) return;
    if (open) gui_popup_close();
    if (open) {
        int h = menu_item_y(MENU_ITEMS - 1) + MENU_ITEM_H + 4;
        menu_r = gfx_rect(2, GUI_DESK_H - h, MENU_W, h);
        uint8_t *px = gui_alloc((uint32_t)(MENU_W * h));
        if (!px) return;
        menu = (gfx_surf_t){ px, MENU_W, h, MENU_W };
        menu_hover = -1;
        menu_open = true;
        paint_menu();
    } else {
        menu_open = false;
        mark(menu_r);
        gui_free(menu.px);
        menu.px = NULL;
    }
    taskbar_stale = true;
}

static int menu_index_at(int x, int y) {
    if (!menu_open || !gfx_rect_has(menu_r, x, y)) return -1;
    int ly = y - menu_r.y;
    for (int i = 0; i < MENU_ITEMS; i++) {
        int iy = menu_item_y(i);
        if (ly >= iy && ly < iy + MENU_ITEM_H) return i;
    }
    return -1;
}

static void launch(const launcher_t *l) {
    menu_show(false);
    l->open();
}

// ---------------------------------------------------------------------------
// Programs from the SD card
// ---------------------------------------------------------------------------

// Run a program as a console command. Desktop programs (.binx: their own
// windows) start without bringing up the Terminal; console ones (.bin) show it.
void gui_run_program(const char *path) {
    if (app_running()) {
        gui_message("Programs", "A program is already running.\nOnly one can run at a time: close it first.");
        return;
    }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "run \"%s\"", path);
    if (!strcasecmp(gui_path_ext(path), ".binx")) gui_term_type(cmd); else gui_term_command(cmd);
}

static void message_about(void) {
    char text[300];
    snprintf(text, sizeof text,
             "shred OS %s by rehsd\n"
             "RP2350B at 252 MHz, %u MB PSRAM\n"
             "Screen: 640 x 480, 256 colors\n"
             "\n"
             "Fonts: derived from DejaVu Sans (Bitstream Vera\n"
             "license); Spleen (BSD, Frederic Cambus)",
             CURRENT_BUILD_VERSION, (unsigned)(psramctl_size() >> 20));
    gui_message("About shred OS", text);
}

// ---------------------------------------------------------------------------
// Pop-ups, clipboard, typing
// ---------------------------------------------------------------------------

bool gui_popup_open(gui_win_t *owner, gfx_rect_t r, const gui_popup_ops_t *ops, void *ctx) {
    gui_popup_close();
    menu_show(false);
    if (r.x + r.w > GUI_W) r.x = GUI_W - r.w;               // keep it on the screen
    if (r.y + r.h > GUI_DESK_H) r.y = GUI_DESK_H - r.h;
    if (r.x < 0) r.x = 0;
    if (r.y < 0) r.y = 0;
    uint8_t *px = gui_alloc((uint32_t)(r.w * r.h));
    if (!px) return false;
    pop.s = (gfx_surf_t){ px, r.w, r.h, r.w };
    pop.r = r;
    pop.owner = owner;
    pop.ops = ops;
    pop.ctx = ctx;
    pop.open = true;
    gui_popup_redraw();
    return true;
}

void gui_popup_redraw(void) {
    if (!pop.open) return;
    pop.ops->paint(&pop.s, pop.ctx);
    mark(pop.r);
}

void gui_popup_close(void) {
    if (!pop.open) return;
    pop.open = false;
    mark(pop.r);
    gui_free(pop.s.px);
    if (pop.ops->closed) pop.ops->closed(pop.ctx);
}

void gui_clip_set(const char *text, int len) {
    if (!clip) clip = gui_alloc(CLIP_MAX);
    if (!clip) return;
    if (len > CLIP_MAX) len = CLIP_MAX;
    memcpy(clip, text, (size_t)len);
    clip_len = len;
}

const char *gui_clip_get(int *len) {
    *len = clip_len;
    return clip_len ? clip : NULL;
}

char gui_key_char(uint8_t key, uint8_t mods) { return keyboard_char(key, mods); }

void gui_client_to_screen(const gui_win_t *w, int cx, int cy, int *sx, int *sy) {
    int ox = (int)(w->client.px - w->surf.px) % w->surf.stride;
    int oy = (int)(w->client.px - w->surf.px) / w->surf.stride;
    *sx = w->r.x + ox + cx;
    *sy = w->r.y + oy + cy;
}

void gui_mouse_pos(int *x, int *y) { *x = mx; *y = my; }

uint32_t gui_pool_used(void) { return pool_used; }
uint32_t gui_pool_size(void) { return pool_total; }

static absolute_time_t busy_at;

bool gui_busy(void) {
    if (!time_reached(busy_at)) return false;
    busy_at = make_timeout_time_ms(15);
    shred_mouse_t ev;
    while (mouse_event(&ev)) {                              // just the pointer (clicks meanwhile are dropped)
        if (ev.x != mx || ev.y != my) {
            mark(cursor_rect());
            mx = ev.x;
            my = ev.y;
            mark(cursor_rect());
        }
        mbuttons = ev.buttons;
    }
    flush();
    player_task();
    uint8_t key, mods;
    bool esc = false;
    while (keyboard_gui_key(&key, &mods)) if (key == HID_KEY_ESCAPE) esc = true;   // (other keys meanwhile are dropped)
    return esc;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

static gui_win_t *window_at(int x, int y, int *part) {
    for (int i = nwins - 1; i >= 0; i--) {
        int p = hit(wins[i], x, y);
        if (p != HIT_NONE) { if (part) *part = p; return wins[i]; }
    }
    if (part) *part = HIT_NONE;
    return NULL;
}

static void client_event(gui_win_t *w, int type, uint8_t button, bool dbl, int wheel) {
    int ox = (int)(w->client.px - w->surf.px) % w->surf.stride;
    int oy = (int)(w->client.px - w->surf.px) / w->surf.stride;
    gui_event_t e = { .type = type, .x = mx - w->r.x - ox, .y = my - w->r.y - oy,
                      .button = button, .buttons = mbuttons, .dbl = dbl, .wheel = wheel };
    send(w, &e);
}

static void set_hover(gui_win_t *w, int part) {
    if (part != HIT_CLOSE && part != HIT_MAX && part != HIT_MIN) { w = NULL; part = HIT_NONE; }
    if (w == hover_win && part == hover_part) return;
    gui_win_t *old = hover_win;
    hover_win = w;
    hover_part = part;
    if (old && index_of(old) >= 0) paint_frame(old);
    if (w) paint_frame(w);
}

static void mouse_moved(void) {
    if (drag == DRAG_MOVE && drag_win) {
        gfx_rect_t r = drag_win->r;
        int nx = mx - drag_dx, ny = my - drag_dy;
        if (ny < 0) ny = 0;
        if (ny > GUI_DESK_H - GUI_TITLE_H) ny = GUI_DESK_H - GUI_TITLE_H;
        if (nx < 60 - r.w) nx = 60 - r.w;                       // keep some of the title bar on the screen
        if (nx > GUI_W - 60) nx = GUI_W - 60;
        if (nx != r.x || ny != r.y) {
            mark(r);
            drag_win->r.x = nx;
            drag_win->r.y = ny;
            mark(drag_win->r);
        }
        return;
    }
    if (drag == DRAG_RESIZE && drag_win) {
        gfx_rect_t old = resize_rect;
        int minw = drag_win->min_w + 2 * GUI_BORDER, minh = drag_win->min_h + 2 * GUI_BORDER + GUI_TITLE_H;
        if (drag_part != HIT_BOTTOM) { resize_rect.w = mx - resize_rect.x + drag_dx; if (resize_rect.w < minw) resize_rect.w = minw; }
        if (drag_part != HIT_RIGHT)  { resize_rect.h = my - resize_rect.y + drag_dy; if (resize_rect.h < minh) resize_rect.h = minh; }
        if (resize_rect.x + resize_rect.w > GUI_W) resize_rect.w = GUI_W - resize_rect.x;
        if (resize_rect.y + resize_rect.h > GUI_DESK_H) resize_rect.h = GUI_DESK_H - resize_rect.y;
        gfx_rect_t edges[4] = {
            { old.x, old.y, old.w, 2 }, { old.x, old.y + old.h - 2, old.w, 2 },
            { old.x, old.y, 2, old.h }, { old.x + old.w - 2, old.y, 2, old.h } };
        for (int i = 0; i < 4; i++) mark(edges[i]);
        gfx_rect_t n = resize_rect;
        gfx_rect_t nedges[4] = {
            { n.x, n.y, n.w, 2 }, { n.x, n.y + n.h - 2, n.w, 2 },
            { n.x, n.y, 2, n.h }, { n.x + n.w - 2, n.y, 2, n.h } };
        for (int i = 0; i < 4; i++) mark(nedges[i]);
        return;
    }
    if (drag == DRAG_CLIENT && drag_win) { client_event(drag_win, GUI_EV_MOUSE_MOVE, 0, false, 0); return; }
    if (pop.open) {
        gui_event_t e = { .type = GUI_EV_MOUSE_MOVE, .x = mx - pop.r.x, .y = my - pop.r.y, .buttons = mbuttons };
        pop.ops->event(&e, pop.ctx);                        // (outside too: it un-highlights)
        set_hover(NULL, HIT_NONE);
        return;
    }
    if (menu_open) {
        int i = menu_index_at(mx, my);
        if (i != menu_hover) { menu_hover = i; paint_menu(); }
    }
    int part;
    gui_win_t *w = window_at(mx, my, &part);
    set_hover(w, part);
    if (w && part == HIT_CLIENT && drag == DRAG_NONE) client_event(w, GUI_EV_MOUSE_MOVE, 0, false, 0);
}

static void press(uint8_t button) {
    bool dbl = absolute_time_diff_us(last_click_at, get_absolute_time()) < DBL_CLICK_MS * 1000 &&
               abs(mx - last_click_x) < 5 && abs(my - last_click_y) < 5;
    last_click_at = dbl ? nil_time : get_absolute_time();
    last_click_x = mx;
    last_click_y = my;

    if (pop.open) {
        if (gfx_rect_has(pop.r, mx, my)) {
            gui_event_t e = { .type = GUI_EV_MOUSE_DOWN, .x = mx - pop.r.x, .y = my - pop.r.y, .button = button, .buttons = mbuttons };
            pop.ops->event(&e, pop.ctx);
            return;
        }
        gui_popup_close();
        return;                                             // a click outside just closes it
    }
    if (menu_open) {
        int i = menu_index_at(mx, my);
        if (i >= 0) { if (button == SHRED_MOUSE_LEFT) launch(menu_item(i)); return; }
        bool on_start = my >= GUI_DESK_H && mx < START_W + 3;
        menu_show(false);
        if (on_start) return;
        if (!gfx_rect_has(gfx_rect(0, GUI_DESK_H, GUI_W, GUI_TASKBAR_H), mx, my) &&
            !window_at(mx, my, NULL)) return;                   // a click on the desktop just closes it
    }

    if (my >= GUI_DESK_H) {                                     // taskbar
        if (button != SHRED_MOUSE_LEFT) return;
        if (mx < START_W + 3) { menu_show(true); return; }
        gui_win_t *w = task_at(mx);
        if (!w) return;
        if (w->minimized || !w->visible) gui_window_show(w);
        else if (w == top_window()) hide_window(w, true);
        else gui_window_show(w);
        return;
    }

    int part;
    gui_win_t *w = window_at(mx, my, &part);
    if (!w) {                                                   // desktop
        int sel = -1;
        for (int i = 0; i < NAPPS; i++) if (gfx_rect_has(icon_cell(i), mx, my)) sel = i;
        if (sel != icon_sel) { icon_sel = sel; paint_desktop(); }
        if (sel >= 0 && dbl && button == SHRED_MOUSE_LEFT) apps[sel].open();
        return;
    }
    if (icon_sel >= 0) { icon_sel = -1; paint_desktop(); }
    if (w->modal) { raise_window(w); return; }              // it's waiting on a dialog
    if (w != top_window()) raise_window(w);
    if (button != SHRED_MOUSE_LEFT) {
        if (part == HIT_CLIENT) { drag = DRAG_CLIENT; drag_win = w; client_event(w, GUI_EV_MOUSE_DOWN, button, dbl, 0); }
        return;
    }
    switch (part) {
        case HIT_TITLE:
            if (dbl) { toggle_maximize(w); return; }
            if (w->maximized) return;
            drag = DRAG_MOVE; drag_win = w; drag_dx = mx - w->r.x; drag_dy = my - w->r.y;
            return;
        case HIT_CLOSE: case HIT_MAX: case HIT_MIN:
            drag = DRAG_BUTTON; drag_win = w; drag_part = part;
            return;
        case HIT_RIGHT: case HIT_BOTTOM: case HIT_CORNER:
            drag = DRAG_RESIZE; drag_win = w; drag_part = part;
            resize_rect = w->r;
            drag_dx = w->r.x + w->r.w - mx;
            drag_dy = w->r.y + w->r.h - my;
            return;
        case HIT_CLIENT:
            drag = DRAG_CLIENT; drag_win = w;
            client_event(w, GUI_EV_MOUSE_DOWN, button, dbl, 0);
            return;
    }
}

static void release(uint8_t button) {
    if (pop.open && drag == DRAG_NONE && gfx_rect_has(pop.r, mx, my)) {
        gui_event_t e = { .type = GUI_EV_MOUSE_UP, .x = mx - pop.r.x, .y = my - pop.r.y, .button = button };
        pop.ops->event(&e, pop.ctx);
        return;
    }
    gui_win_t *w = drag_win;
    int d = drag;
    drag = DRAG_NONE;
    drag_win = NULL;
    if (!w || index_of(w) < 0) return;
    if (d == DRAG_BUTTON && button == SHRED_MOUSE_LEFT) {
        int part;
        if (window_at(mx, my, &part) != w || part != drag_part) return;     // let go elsewhere: nothing
        if (part == HIT_CLOSE) try_close(w);
        else if (part == HIT_MAX) toggle_maximize(w);
        else hide_window(w, true);
    } else if (d == DRAG_RESIZE) {
        mark(resize_rect);
        mark(w->r);
        set_rect(w, resize_rect);
        mark(w->r);
    } else if (d == DRAG_CLIENT) {
        client_event(w, GUI_EV_MOUSE_UP, button, false, 0);
        if (mbuttons) { drag = DRAG_CLIENT; drag_win = w; }      // another button still down
    }
}

static void handle_mouse(void) {
    shred_mouse_t ev;
    while (mouse_event(&ev)) {
        if (ev.x != mx || ev.y != my) {
            mark(cursor_rect());
            mx = ev.x;
            my = ev.y;
            mark(cursor_rect());
            mouse_moved();
        }
        mbuttons = ev.buttons;
        for (uint8_t b = 1; b && b <= SHRED_MOUSE_FORWARD; b <<= 1) {
            if (ev.pressed & b) press(b);
            if (ev.released & b) release(b);
        }
        if (ev.wheel) {
            int part;
            gui_win_t *w = window_at(mx, my, &part);
            if (w && part == HIT_CLIENT) client_event(w, GUI_EV_WHEEL, 0, false, ev.wheel);
        }
    }
}

static void cycle_windows(void) {
    // Alt+Tab: the window at the bottom comes to the top (so pressing it
    // again and again goes through them all)
    for (int i = 0; i < nwins; i++) {
        gui_win_t *w = wins[i];
        if (w->visible || w->minimized) {
            if (w == top_window() && nwins > 1) continue;
            gui_window_show(w);
            return;
        }
    }
}

static void handle_keys(void) {
    uint8_t key, mods;
    while (keyboard_gui_key(&key, &mods)) {
        bool alt = mods & (KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT);
        bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
        if (key == HID_KEY_GUI_LEFT || (ctrl && key == HID_KEY_ESCAPE)) { gui_popup_close(); menu_show(!menu_open); continue; }
        if (alt && key == HID_KEY_TAB) { menu_show(false); cycle_windows(); continue; }
        if (alt && key == HID_KEY_F4) { gui_win_t *t = top_window(); if (t) try_close(t); continue; }
        if (pop.open) {                                         // a menu has the keys
            gui_event_t e = { .type = GUI_EV_KEY, .key = key, .mods = mods };
            pop.ops->event(&e, pop.ctx);
            continue;
        }
        if (menu_open) {                                        // the start menu has the keys
            if (key == HID_KEY_ESCAPE) menu_show(false);
            else if (key == HID_KEY_ARROW_DOWN) { menu_hover = (menu_hover + 1) % MENU_ITEMS; paint_menu(); }
            else if (key == HID_KEY_ARROW_UP) { menu_hover = (menu_hover + MENU_ITEMS - 1) % MENU_ITEMS; paint_menu(); }
            else if ((key == HID_KEY_ENTER || key == HID_KEY_KEYPAD_ENTER) && menu_hover >= 0) launch(menu_item(menu_hover));
            continue;
        }
        gui_win_t *t = top_window();
        if (t) {
            gui_event_t e = { .type = GUI_EV_KEY, .key = key, .mods = mods };
            send(t, &e);
        }
    }
}

// ---------------------------------------------------------------------------
// Start, stop, task
// ---------------------------------------------------------------------------

bool gui_running(void) { return running; }

static void take_input(void) {
    keyboard_set_gui(true);
    mouse_range(GUI_W, GUI_H);
    mouse_move_to(mx, my);
    shred_mouse_t ev;
    while (mouse_event(&ev)) {}
    mbuttons = 0;
    drag = DRAG_NONE;
    drag_win = NULL;
}

static bool gui_start(void) {
    if (running) { printf("shredx is already running ('shredx off' ends it)\n"); return false; }
    if (!video_running() || !video_fb() || VIDEO_WIDTH != GUI_W || VIDEO_HEIGHT != GUI_H) {
        printf(ANSI_RED "shredx: needs the 640x480 HDMI picture" ANSI_RESET "\n");
        return false;
    }
    if (psramctl_size() < 0x00500000u + POOL_SIZE) {
        printf(ANSI_RED "shredx: needs the 8 MB PSRAM" ANSI_RESET "\n");
        return false;
    }
    if (vterm_paused()) { printf(ANSI_RED "shredx: the screen is in use" ANSI_RESET "\n"); return false; }
    pool_init();
    screen = (gfx_surf_t){ video_fb(), GUI_W, GUI_H, GUI_W };
    uint8_t *d = gui_alloc(GUI_W * GUI_H), *b = gui_alloc(GUI_W * GUI_TASKBAR_H);
    if (!d || !b) { printf(ANSI_RED "shredx: out of memory" ANSI_RESET "\n"); return false; }
    desk = (gfx_surf_t){ d, GUI_W, GUI_H, GUI_W };
    bar = (gfx_surf_t){ b, GUI_W, GUI_TASKBAR_H, GUI_W };
    nwins = norder = 0;
    menu_open = false;
    pop.open = false;
    clip = NULL;
    clip_len = 0;
    icon_sel = -1;
    hover_win = NULL;
    running = true;
    suspended = false;
    paint_desktop();
    take_input();
    gui_term_prepare();                                     // the console draws into it, hidden until opened
    paint_taskbar();
    mark_all();
    tick_at = clock_at = get_absolute_time();
    return true;
}

static void gui_stop(void) {
    if (!running) return;
    gui_popup_close();
    menu_show(false);
    gui_term_stop();                                        // the console goes back to the screen
    while (nwins) {
        gui_win_t *w = wins[nwins - 1];
        w->flags &= (uint8_t)~GUI_WIN_HIDE_CLOSE;
        gui_window_close(w);
    }
    running = false;
    keyboard_set_gui(false);
    mouse_program_start();                                  // the pointer back to its defaults
    vterm_set_target(NULL, 0, NULL);                        // redraws the console on the screen
}

// shredx runs on a stack of its own: core 0's is only 2 KB, too little for
// decoding pictures and the like. 'shredx' and 'shredx off' are carried out
// here too (they only ask), so that's the only stack it ever uses.
#define GUI_STACK   (16 * 1024)
static uint8_t *gui_stack;
static bool in_gui, start_req, stop_req;

// 'shutdown': close every window as its close button would (on the GUI's
// own stack, from gui_task). A window that says no (unsaved changes: it asks)
// stays, and its title is kept for the message.
static volatile int close_all;              // 0 idle, 1 asked, 2 all closed, 3 one said no
static char close_refused[48];

static void close_all_windows(void) {
    close_refused[0] = '\0';
    for (bool again = true; again; ) {
        again = false;
        for (int i = nwins - 1; i >= 0; i--) {
            gui_win_t *w = wins[i];
            if ((w->flags & GUI_WIN_HIDE_CLOSE) || w->owner) continue;    // the Terminal; dialogs go with their window
            gui_event_t e = { .type = GUI_EV_CLOSE };
            if (w->event && w->event(w, &e)) {
                if (index_of(w) >= 0) {                                 // still there: it said no (or asks first)
                    if (!close_refused[0]) strncpy(close_refused, w->title, sizeof close_refused - 1);
                    continue;
                }
            } else gui_window_close(w);
            again = true;                                               // the list changed: start over
            break;
        }
    }
    close_all = close_refused[0] ? 3 : 2;
}

// From a command (not on the GUI's stack): ask, then wait while 'idle' runs
// the background (gui_task does it). NULL if they all closed, else the title
// of a window that wouldn't.
const char *gui_close_all(void (*idle)(void)) {
    if (!running) return NULL;
    close_all = 1;
    absolute_time_t limit = make_timeout_time_ms(3000);
    while (close_all == 1 && !time_reached(limit)) idle();
    if (close_all == 1) { close_all = 0; return "(shredx didn't answer)"; }
    bool ok = close_all == 2;
    close_all = 0;
    return ok ? NULL : close_refused;
}

static void task_body(void *arg);

void gui_task(void) {
    if ((!running && !start_req) || in_gui) return;
    if (!gui_stack) {
        gui_stack = malloc(GUI_STACK);
        if (!gui_stack) {
            if (start_req) printf(ANSI_RED "shredx: not enough memory to start" ANSI_RESET "\n");
            start_req = false;
            return;
        }
    }
    in_gui = true;
#ifndef GUI_HOST
    app_call_on_stack(task_body, NULL, gui_stack + GUI_STACK, gui_stack);
#else
    task_body(NULL);
#endif
    in_gui = false;
    if (!running) { free(gui_stack); gui_stack = NULL; }
}

static void task_body(void *arg) {
    (void)arg;
    if (start_req) { start_req = false; gui_start(); }
    if (stop_req) { stop_req = false; gui_stop(); }
    if (close_all == 1 && running) close_all_windows();
    if (!running) return;
    // A program or demo has the screen: stand aside until it's done
    if (vterm_paused()) {
        if (!suspended) { suspended = true; keyboard_set_gui(false); drag = DRAG_NONE; gui_popup_close(); menu_show(false); }
        return;
    }
    if (suspended) {
        suspended = false;
        take_input();
        mark_all();
    }
    handle_mouse();
    if (!running) return;
    handle_keys();
    if (!running) return;
    gui_term_task();
    if (time_reached(tick_at)) {
        tick_at = make_timeout_time_ms(TICK_MS);
        for (int i = 0; i < nwins; i++) if (wins[i]->ticks) send_simple(wins[i], GUI_EV_TICK);
    }
    if (time_reached(clock_at)) {
        clock_at = make_timeout_time_ms(1000);
        rtc_datetime_t t;
        if (rtc_get(&t) && t.minute != last_minute) taskbar_stale = true;
    }
    if (taskbar_stale) paint_taskbar();
    flush();
}

bool gui_handle(const char *line) {
    if (strcmp(line, "shredx") == 0) {                      // started from the idle loop, on its own stack
        if (running) printf("shredx is already running ('shredx off' ends it)\n");
        else start_req = true;
        return true;
    }
    if (strcmp(line, "shredx off") == 0) {
        if (!running) printf("shredx isn't running\n");
        else stop_req = true;
        return true;
    }
    if (strncmp(line, "shredx ", 7) == 0) {
        printf("Usage: shredx        the desktop on the HDMI screen (mouse and keyboard)\n");
        printf("       shredx off    back to the text console\n");
        return true;
    }
    return false;
}
