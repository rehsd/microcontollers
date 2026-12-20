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
#include "remote.h"
#include "screenshot.h"
#include "video.h"
#include "vterm.h"
#include "mouse.h"
#include "keyboard.h"
#include "psramctl.h"
#include "rtc.h"
#include "console.h"
#include "login.h"
#include "pwstore.h"
#include "player.h"
#include "app.h"
#include "ppool.h"
#include "ff.h"
#include "doomboot.h"
#include "nesboot.h"

#define GUI_MAX_WIN     16
#define ICON_CELL_W     84          // desktop icons: a column on the left
#define ICON_CELL_H     49          // (nine of them fit in the 452 rows above the taskbar)
#define ICON_ROWS       9           // then a second column
#define BAND_ROWS       8           // (internal RAM: 5 KB)
#define DIRTY_MAX       24
#define COMPOSE_MS      12          // at most this often (about 80 per second)
#define DBL_CLICK_MS    450
#define TICK_MS         50

// ---------------------------------------------------------------------------
// PSRAM for window pictures and apps: shredx's part of the PSRAM pool
// (ppool.c), which programs from the SD card share. Everything shredx took is
// given back when it stops; programs keep theirs.
// ---------------------------------------------------------------------------

// What shredx's PSRAM is for (System monitor's PSRAM map): the window whose
// code is running, or that was just opened
static const char *alloc_for;
void *gui_alloc(uint32_t bytes) {
    void *p = ppool_alloc(bytes, PP_GUI);
    ppool_label(p, alloc_for ? alloc_for : "shredx");
    return p;
}
void gui_free(void *p) { ppool_free(p); }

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
static int sub_of = -1, sub_hover = -1;         // the start menu's open group (a submenu to the right)
static gfx_surf_t sub;
static gfx_rect_t sub_r;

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

// The lock screen: the HDMI console locked (login.c: the idle lock, or 'lock'
// typed in the Terminal). It covers the whole screen and takes the keys until
// the console password is typed.
static bool lock_view;
static char lock_pw[PWSTORE_PASSWORD_MAX + 1];
static int  lock_len;
static char lock_msg[64];
static char lock_notice[100];                   // a console_alert() that came while locked (remote control)
static absolute_time_t lock_wait_until, lock_paint_at;

// Clipboard
#define CLIP_MAX (64 * 1024)
static char *clip;
static int clip_len;
static uint32_t clip_ver;                   // goes up with each copy (remote control: has it changed?)

static void message_about(void);
static int desk_count(void);
static void gui_stop(void);
static void take_input_reset(void);

typedef struct { const char *label, *short_label; const uint8_t *icon32, *icon16; void (*open)(void); } launcher_t;
static void exit_gui(void) { gui_stop(); }
static void open_files(void) { gui_files_open(NULL); }
static void open_notepad(void) { gui_notepad_open(NULL); }
static void open_wordpad(void) { gui_wordpad_open(NULL); }
static void open_paint(void) { gui_paint_open(NULL); }
static void open_viewer(void) { gui_viewer_open(NULL); }
static void open_media(void) { gui_media_open(NULL); }
static void open_help(void) { gui_help_open(NULL); }
static void open_hexedit(void) { gui_hexedit_open(NULL); }
static const launcher_t apps[] = {
    { "Files",          "Files",    icon_folder32,   icon_folder16,   open_files },
    { "Notepad",        "Notepad",  icon_notepad32,  icon_notepad16,  open_notepad },
    { "WordPad",        "WordPad",  icon_wordpad32,  icon_wordpad16,  open_wordpad },
    { "Paint",          "Paint",    icon_paint32,    icon_paint16,    open_paint },
    { "Image viewer",   "Pictures", icon_image32,    icon_image16,    open_viewer },
    { "System monitor", "System",   icon_sysmon32,   icon_sysmon16,   gui_sysmon_open },
    { "Hardware",       "Hardware", icon_hardware32, icon_hardware16, gui_hwinfo_open },
    { "Firmware Update", "Firmware", icon_settings32, icon_settings16, gui_fwupdate_open },
    { "Task Manager",   "Tasks",    icon_taskmgr32,  icon_taskmgr16,  gui_taskmgr_open },
    { "Terminal",       "Terminal", icon_terminal32, icon_terminal16, gui_term_open },
    { "Programs",       "Programs", icon_programs32, icon_programs16, gui_programs_open },
    { "Media Player",   "Media",    icon_media32,    icon_media16,    open_media },
    { "Calculator",     "Calculator", icon_calc32,   icon_calc16,     gui_calc_open },
    { "Hex editor",     "Hex editor", icon_hexedit32, icon_hexedit16, open_hexedit },
    { "AI",             "AI",       icon_ai32,       icon_ai16,       gui_ai_open },
    { "Settings",       "Settings", icon_settings32, icon_settings16, gui_settings_open },
    { "Help",           "Help",     icon_help32,     icon_help16,     open_help },
    { "About shred OS", "About",    icon_about32,    icon_about16,    message_about },
};
#define NAPPS ((int)(sizeof apps / sizeof apps[0]))

// The start menu: the main apps, two groups that open to the right
// (Accessories, System), Help and About, a line, then leaving the GUI. The
// desktop's icons stay one for each app.
#define MENU_ITEM_H 28
#define MENU_W      200
#define SUB_W       170
#define MENU_HEAD_H 34
static const launcher_t menu_end = { "Exit to text console", "Exit", icon_power32, icon_power16, exit_gui };

#define APP(label) (&apps[app_index(label)])
static int app_index(const char *label) {
    for (int i = 0; i < NAPPS; i++) if (!strcmp(apps[i].label, label)) return i;
    return 0;
}
typedef struct { const char *label; const uint8_t *icon16; const char *const *apps; } menu_entry_t;   // apps: a group's, NULL-ended
static const char *const accessories[] = { "AI", "Notepad", "WordPad", "Paint", "Calculator", "Hex editor", "Image viewer", "Media Player", NULL };
static const char *const system_apps[] = { "Settings", "Task Manager", "System monitor", "Hardware", "Firmware Update", NULL };
static const char *const one_files[] = { "Files", NULL }, *const one_programs[] = { "Programs", NULL },
                         *const one_term[] = { "Terminal", NULL }, *const one_help[] = { "Help", NULL },
                         *const one_about[] = { "About shred OS", NULL };
static const menu_entry_t menu_entries[] = {
    { NULL, NULL, one_files }, { "Programs", NULL, NULL }, { NULL, NULL, one_term },
    { "Accessories", NULL, accessories }, { "System", NULL, system_apps },
    { NULL, NULL, one_help }, { NULL, NULL, one_about },
    { NULL, NULL, NULL },                                   // Exit (after a line)
};
#define MENU_ITEMS  ((int)(sizeof menu_entries / sizeof menu_entries[0]))
static bool is_group(int i) { return menu_entries[i].label != NULL; }
// The Programs group: "All programs" (the window), Doom and NES if they're
// installed, then each desktop program in \shredx; read each time it opens
#define PROGS_MENU_MAX 64
enum { PM_ALL, PM_DOOM, PM_NES, PM_FILE };
static char __uninitialized_psram("gui") prog_menu[PROGS_MENU_MAX][40];     // (PSRAM: internal RAM is scarce)
static uint8_t __uninitialized_psram("gui") prog_kind[PROGS_MENU_MAX];
static int nprog_menu;
static bool is_programs(int i) { return is_group(i) && !menu_entries[i].apps; }
static int group_len(int i) {
    if (is_programs(i)) return nprog_menu;
    int n = 0;
    while (menu_entries[i].apps[n]) n++;
    return n;
}

static void programs_menu_load(void) {
    static gui_dir_t d;
    nprog_menu = 0;
    snprintf(prog_menu[nprog_menu], sizeof prog_menu[0], "All programs");
    prog_kind[nprog_menu++] = PM_ALL;
    if (doom_installed()) { snprintf(prog_menu[nprog_menu], sizeof prog_menu[0], "Doom"); prog_kind[nprog_menu++] = PM_DOOM; }
    if (nes_installed()) { snprintf(prog_menu[nprog_menu], sizeof prog_menu[0], "NES"); prog_kind[nprog_menu++] = PM_NES; }
    if (gui_dir_load(&d, "/shredx", "*.binx", GUI_SORT_NAME, false)) {
        for (int i = 0; i < d.n && nprog_menu < PROGS_MENU_MAX; i++) {
            if (d.e[i].attr & AM_DIR) continue;
            const char *nm = gui_dir_name(&d, i);
            if (strlen(nm) >= sizeof prog_menu[0]) continue;
            snprintf(prog_menu[nprog_menu], sizeof prog_menu[0], "%s", nm);
            prog_kind[nprog_menu++] = PM_FILE;
        }
        gui_dir_free(&d);
    }
}

// A group's k-th item: its name and icon
static void group_item(int i, int k, char *label, int n, const uint8_t **icon) {
    if (!is_programs(i)) {
        const launcher_t *it = APP(menu_entries[i].apps[k]);
        snprintf(label, (size_t)n, "%s", it->label);
        *icon = it->icon16;
        return;
    }
    switch (prog_kind[k]) {
        case PM_ALL:  snprintf(label, (size_t)n, "All programs"); *icon = icon_programs16; break;
        case PM_DOOM: snprintf(label, (size_t)n, "Doom"); *icon = icon_doom16; break;
        case PM_NES:  snprintf(label, (size_t)n, "NES emulator"); *icon = icon_nes16; break;
        default: {
            gui_programs_label(prog_menu[k], label, n);
            char path[64];
            snprintf(path, sizeof path, "/shredx/%s", prog_menu[k]);
            *icon = gui_program_icon(path, 16);
            if (!*icon) *icon = icon_app16;
            break;
        }
    }
}

static void group_open_item(int i, int k) {
    if (!is_programs(i)) { APP(menu_entries[i].apps[k])->open(); return; }
    if (k < 0 || k >= nprog_menu) return;
    if (prog_kind[k] == PM_ALL) gui_programs_open();
    else if (prog_kind[k] == PM_DOOM || prog_kind[k] == PM_NES) gui_programs_flash(prog_kind[k] == PM_DOOM);
    else {
        char path[64];
        snprintf(path, sizeof path, "/shredx/%s", prog_menu[k]);
        gui_run_program(path);
    }
}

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

// The pointer's shape: the arrow, or over a window's edge a two-way arrow
// (left-right, up-down, corner). Covers either.
enum { PTR_ARROW, PTR_LR, PTR_UD, PTR_CORNER };
static int ptr_shape;
static gfx_rect_t cursor_rect(void) { return gfx_rect(mx - 8, my - 8, 21, 28); }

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

// The two-way arrows, 15 x 15 around the pointer's spot: made once, white
// with a black edge (as the arrow)
#define PTR_N 15
static char ptr_shapes[3][PTR_N][PTR_N];
static bool ptr_made;

static void make_ptrs(void) {
    ptr_made = true;
    for (int s = 0; s < 3; s++) {
        bool white[PTR_N][PTR_N] = { { false } };
        for (int a = 0; a < PTR_N; a++)
            for (int b = 0; b < PTR_N; b++) {
                int x = a, y = b;                           // shape 0: left-right; 1: the same turned; 2: corner
                if (s == 1) { x = b; y = a; }
                bool on;
                if (s < 2) on = (y == 7 && x >= 2 && x <= 12) || (x <= 5 && abs(y - 7) <= x - 1 && x >= 1) ||
                                (x >= 9 && abs(y - 7) <= 13 - x && x <= 13);
                else on = (x == y && x >= 2 && x <= 12) || (x >= 1 && y >= 1 && x + y <= 7) || (x <= 13 && y <= 13 && x + y >= 21);
                white[b][a] = on;
            }
        for (int y = 0; y < PTR_N; y++)
            for (int x = 0; x < PTR_N; x++) {
                char c = ' ';
                if (white[y][x]) c = '2';
                else for (int dy = -1; dy <= 1 && c == ' '; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int yy = y + dy, xx = x + dx;
                        if (yy >= 0 && yy < PTR_N && xx >= 0 && xx < PTR_N && white[yy][xx]) { c = '1'; break; }
                    }
                ptr_shapes[s][y][x] = c;
            }
    }
}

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
        if (menu_open && sub_of >= 0 && sub.px) put(&b, r.x, y0, &sub, sub_r.x, sub_r.y);
        put(&b, r.x, y0, &bar, 0, GUI_DESK_H);
        if (drag == DRAG_RESIZE) outline(&b, r.x, y0, resize_rect);
        int pw = ptr_shape ? PTR_N : 12, ph = ptr_shape ? PTR_N : 19;
        int pox = ptr_shape ? mx - PTR_N / 2 : mx, poy = ptr_shape ? my - PTR_N / 2 : my;
        if (ptr_shape && !ptr_made) make_ptrs();
        for (int py = 0; py < ph; py++) {                       // the pointer, on top
            int yy = poy + py - y0;
            if (yy < 0 || yy >= bh) continue;
            for (int px = 0; px < pw; px++) {
                char c = ptr_shape ? ptr_shapes[ptr_shape - 1][py][px] : arrow[py][px];
                int xx = pox + px - r.x;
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
        bool right = lx >= w->r.w - 6, bottom = ly >= w->r.h - 6;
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
    if (!w || !w->event) return;
    const char *was = alloc_for;
    alloc_for = w->kind;
    w->event(w, e);
    alloc_for = was;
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
        const char *was = alloc_for;
        alloc_for = w->kind;
        uint8_t *px = gui_alloc((uint32_t)(r.w * r.h));
        alloc_for = was;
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

// ---------------------------------------------------------------------------
// Where app windows were last: each kind (by the app's name: the title after
// its last " - ", so "*notes.txt - Notepad" is Notepad) opens where it was
// closed, moved or resized. Only windows with a minimize button (apps, not
// dialogs). Kept in \CONFIG\WINDOWS.CFG, a line each: X Y NAME, or for a
// window that can be resized X Y WIDTH HEIGHT NAME (its whole size, frame
// and all). NAME is from the
// window's first title ("Untitled - Notepad": Notepad), so a title that
// changes later ("Files: Documents") is still the same kind. A move is
// written a few seconds after it, so a power-off doesn't lose it.
// ---------------------------------------------------------------------------

#define POS_FILE    "/CONFIG/WINDOWS.CFG"
#define POS_MAX     24
typedef struct { char key[40]; int16_t x, y, w, h; } wpos_t;     // (w, h: 0 if not kept)
static wpos_t __uninitialized_psram("gui") wpos[POS_MAX];      // (nwpos of them filled in)
static int nwpos;
static bool wpos_loaded, wpos_dirty;
static absolute_time_t wpos_save_at;           // (a move: written then)
#define POS_SAVE_DELAY_MS 3000

static void pos_key(const char *title, char *key, size_t n) {
    const char *last = NULL;
    for (const char *d = strstr(title, " - "); d; d = strstr(d + 3, " - ")) last = d;
    snprintf(key, n, "%s", last ? last + 3 : title);
}

static void pos_load(void) {
    if (wpos_loaded) return;
    wpos_loaded = true;
    nwpos = 0;
    FIL f;
    if (f_open(&f, POS_FILE, FA_READ) != FR_OK) return;
    static char __uninitialized_psram("gui") text[POS_MAX * 56 + 1];
    UINT got = 0;
    f_read(&f, text, sizeof text - 1, &got);
    f_close(&f);
    text[got] = '\0';
    for (char *line = text, *next; line && *line && nwpos < POS_MAX; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        int x, y, ww = 0, hh = 0, at = 0;
        if (sscanf(line, "%d %d %d %d %n", &x, &y, &ww, &hh, &at) == 4 && at) {}       // X Y W H NAME
        else { ww = hh = 0; at = 0; if (sscanf(line, "%d %d %n", &x, &y, &at) < 2 || !at) continue; }
        char *k = line + at;
        k[strcspn(k, "\r")] = '\0';
        if (!k[0]) continue;
        snprintf(wpos[nwpos].key, sizeof wpos[0].key, "%s", k);
        wpos[nwpos].x = (int16_t)x;
        wpos[nwpos].y = (int16_t)y;
        wpos[nwpos].w = (int16_t)ww;
        wpos[nwpos].h = (int16_t)hh;
        nwpos++;
    }
}

static void pos_save(void) {
    if (!wpos_dirty) return;
    wpos_dirty = false;
    f_mkdir("/CONFIG");
    FIL f;
    if (f_open(&f, POS_FILE, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return;
    for (int i = 0; i < nwpos; i++) {
        char line[64];
        UINT put;
        int n = wpos[i].w ? snprintf(line, sizeof line, "%d %d %d %d %s\r\n", wpos[i].x, wpos[i].y, wpos[i].w, wpos[i].h, wpos[i].key)
                          : snprintf(line, sizeof line, "%d %d %s\r\n", wpos[i].x, wpos[i].y, wpos[i].key);
        f_write(&f, line, (UINT)n, &put);
    }
    f_close(&f);
}

#define POS_KEPT(flags) (((flags) & (GUI_WIN_MINIMIZE | GUI_WIN_PLACE)) != 0)

static void pos_remember(gui_win_t *w) {
    if (!POS_KEPT(w->flags) || w->owner) return;
    pos_load();
    const char *key = w->kind;
    gfx_rect_t r = w->maximized ? w->normal : w->r;
    int i;
    for (i = 0; i < nwpos && strcmp(wpos[i].key, key) != 0; i++) {}
    if (i == nwpos) {
        if (nwpos == POS_MAX) { memmove(&wpos[0], &wpos[1], sizeof wpos[0] * (POS_MAX - 1)); i = POS_MAX - 1; }   // (the oldest goes)
        else nwpos++;
        snprintf(wpos[i].key, sizeof wpos[0].key, "%s", key);
        wpos[i].x = INT16_MIN;                              // (new: always written)
    }
    int16_t ww = (w->flags & GUI_WIN_RESIZE) ? (int16_t)r.w : 0, hh = (w->flags & GUI_WIN_RESIZE) ? (int16_t)r.h : 0;
    if (wpos[i].x == r.x && wpos[i].y == r.y && wpos[i].w == ww && wpos[i].h == hh) return;
    wpos[i].x = (int16_t)r.x;
    wpos[i].y = (int16_t)r.y;
    wpos[i].w = ww;
    wpos[i].h = hh;
    wpos_dirty = true;
}

// Where a new window of this kind goes, if one was closed before
static bool pos_recall(const char *title, int *x, int *y, int *ww, int *hh) {
    pos_load();
    char key[40];
    pos_key(title, key, sizeof key);
    for (int i = 0; i < nwpos; i++) {
        if (strcmp(wpos[i].key, key) != 0) continue;
        *x = wpos[i].x;
        *y = wpos[i].y;
        *ww = wpos[i].w;
        *hh = wpos[i].h;
        return true;
    }
    return false;
}

// One of these already open just there: a step down and right (as far as the screen allows)
static void pos_clear_of_same(const char *title, int *x, int *y, int ow, int oh) {
    char key[40];
    pos_key(title, key, sizeof key);
    for (int k = 0; k < nwins; k++) {
        if (strcmp(wins[k]->kind, key) != 0 || wins[k]->r.x != *x || wins[k]->r.y != *y) continue;
        static const int8_t step[4][2] = { { 20, 20 }, { 20, -20 }, { -20, -20 }, { -20, 20 } };   // the first way there's room
        int s;
        for (s = 0; s < 4; s++) {
            int nx = *x + step[s][0], ny = *y + step[s][1];
            if (nx >= 0 && ny >= 0 && nx + ow <= GUI_W && ny + oh <= GUI_DESK_H) { *x = nx; *y = ny; break; }
        }
        if (s == 4) return;                         // (no room any way: where it is)
        k = -1;                                     // (and check again from the start)
    }
}

gui_win_t *gui_window_new(const char *title, const uint8_t *icon16, int cw, int ch, uint8_t flags) {
    if (!running || nwins >= GUI_MAX_WIN) return NULL;
    gui_win_t *w = gui_alloc(sizeof *w);
    if (!w) return NULL;
    memset(w, 0, sizeof *w);
    strncpy(w->title, title, sizeof w->title - 1);
    pos_key(title, w->kind, sizeof w->kind);
    ppool_label(w, w->kind);
    alloc_for = w->kind;                                    // (what its opener allocates next is the window's)
    w->icon16 = icon16;
    w->flags = flags;
    w->min_w = 120;
    w->min_h = 40;
    int ow = cw + 2 * GUI_BORDER, oh = ch + 2 * GUI_BORDER + GUI_TITLE_H;
    if (ow > GUI_W + 2 * GUI_BORDER) ow = GUI_W + 2 * GUI_BORDER;    // (an inside as wide as the screen stays whole:
    if (oh > GUI_DESK_H) oh = GUI_DESK_H;                           //  QBasic's 640; its side borders go just off the screen)
    // Centered, a step down and right for each window open; clear of the
    // desktop icons on the left if there's room
    int x = (GUI_W - ow) / 2 + (nwins % 5) * 20 - 40, y = (GUI_DESK_H - oh) / 2 + (nwins % 5) * 20 - 40;
    int icon_cols = (desk_count() + ICON_ROWS - 1) / ICON_ROWS, clear = 8 + icon_cols * ICON_CELL_W + 4;
    if (icon_cols && x < clear && clear + ow <= GUI_W) x = clear;
    int want_w = 0, want_h = 0;
    if (POS_KEPT(flags)) pos_recall(title, &x, &y, &want_w, &want_h);    // where this app's window was last
    // Kept on the screen at the size it will have: a resizable window gets its
    // last size once the app has set up (task_body), so a small window that
    // was near the right edge isn't pushed left for its first, bigger size
    bool resized = (flags & GUI_WIN_RESIZE) && want_w > 0 && want_h > 0;
    int fit_w = resized ? (want_w < GUI_W ? want_w : GUI_W) : ow, fit_h = resized ? (want_h < GUI_DESK_H ? want_h : GUI_DESK_H) : oh;
    if (x + fit_w > GUI_W) x = GUI_W - fit_w;
    if (y + fit_h > GUI_DESK_H) y = GUI_DESK_H - fit_h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (POS_KEPT(flags)) pos_clear_of_same(title, &x, &y, ow, oh);
    if (ow > GUI_W) x = -GUI_BORDER;
    gui_win_t *prev = top_window();
    wins[nwins++] = w;
    if (!set_rect(w, gfx_rect(x, y, ow, oh))) { nwins--; gui_free(w); return NULL; }
    w->visible = true;
    if ((flags & GUI_WIN_RESIZE) && want_w > 0 && want_h > 0 && (want_w != ow || want_h != oh)) {
        w->want_w = (int16_t)want_w;                        // (its last size: once the app has set it up)
        w->want_h = (int16_t)want_h;
    }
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
    const char *was = alloc_for;
    alloc_for = w->kind;
    if (w->paint) w->paint(w);
    alloc_for = was;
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

static bool sw_open;                        // the Alt+Tab switcher is up (see sw_start)

static void hide_window(gui_win_t *w, bool minimize) {
    if (sw_open && !minimize) gui_popup_close();            // (the switcher lists it)
    bool was_top = w == top_window();
    if (minimize) w->minimized = true; else w->visible = false;
    if (hover_win == w) hover_win = NULL;
    if (drag_win == w) { drag = DRAG_NONE; drag_win = NULL; }
    mark_window(w);
    if (was_top) { send_simple(w, GUI_EV_BLUR); activate_top(); }
    taskbar_stale = true;
}

void gui_window_close(gui_win_t *w) {
    if (sw_open) gui_popup_close();                         // (the switcher lists it)
    if (alloc_for == w->kind) alloc_for = NULL;
    int i = index_of(w);
    if (i < 0) return;
    pos_remember(w);
    if (w->flags & GUI_WIN_HIDE_CLOSE) { hide_window(w, false); pos_save(); return; }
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
    if (running) pos_save();
}

static void try_close(gui_win_t *w);

// Task Manager: the windows, and closing one as its close button would
int gui_window_count(void) { return nwins; }
gui_win_t *gui_window_at(int i) { return i >= 0 && i < nwins ? wins[i] : NULL; }
void gui_window_try_close(gui_win_t *w) { if (index_of(w) >= 0) try_close(w); }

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
        if (!set_rect(w, gfx_rect(0, 0, GUI_W, GUI_DESK_H))) {     // (its bigger picture needs PSRAM: programs may have it)
            w->maximized = false;
            char t[200];
            snprintf(t, sizeof t, "There isn't enough free PSRAM for a full-screen picture of the window (%lu KB is needed; "
                     "the most in one piece is %lu KB). Closing a program frees some: System monitor's Map shows what has it.",
                     (unsigned long)((uint32_t)GUI_W * GUI_DESK_H / 1024), (unsigned long)(ppool_largest_free() / 1024));
            gui_message("Can't maximize", t);
        }
    }
    paint_frame(w);
    mark_window(w);
}

// ---------------------------------------------------------------------------
// Desktop, taskbar, start menu
// ---------------------------------------------------------------------------


static gfx_rect_t icon_cell(int i) {
    return gfx_rect(8 + i / ICON_ROWS * ICON_CELL_W, 8 + i % ICON_ROWS * ICON_CELL_H, ICON_CELL_W, ICON_CELL_H - 4);
}

// ---- The desktop's icons: the apps' (unless they're turned off), then your
// shortcuts, kept in \CONFIG\DESKTOP.CFG:
//     icons off
//     shortcut LABEL|TARGET          (a file, a folder, @doom / @nes, or @cmd:COMMAND,
//                                     which runs COMMAND in the Terminal)
#define DESK_FILE       "/CONFIG/DESKTOP.CFG"
#define SHORTCUTS_MAX   40
typedef struct { char label[24]; char target[128]; } shortcut_t;
static shortcut_t *shortcuts;                       // (PSRAM: SHORTCUTS_MAX of them)
static int nshort;
static bool sys_icons = true;

static int desk_apps(void) { return sys_icons ? NAPPS : 0; }
static int desk_count(void) { return desk_apps() + nshort; }

static void desk_save(void) {
    f_mkdir("/CONFIG");
    FIL f;
    if (f_open(&f, DESK_FILE, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return;
    char line[180];
    UINT put;
    snprintf(line, sizeof line, "# shredx desktop (the Files and Programs menus' Add to desktop write it)\r\nicons %s\r\n", sys_icons ? "on" : "off");
    f_write(&f, line, (UINT)strlen(line), &put);
    for (int i = 0; i < nshort; i++) {
        snprintf(line, sizeof line, "shortcut %s|%s\r\n", shortcuts[i].label, shortcuts[i].target);
        f_write(&f, line, (UINT)strlen(line), &put);
    }
    f_close(&f);
}

static void desk_load(void) {
    if (!shortcuts) shortcuts = gui_alloc(sizeof(shortcut_t) * SHORTCUTS_MAX);
    nshort = 0;
    sys_icons = true;
    FIL f;
    if (!shortcuts || f_open(&f, DESK_FILE, FA_READ) != FR_OK) return;
    static char __uninitialized_psram("gui") text[8192];                     // (PSRAM: internal RAM is scarce)
    UINT got = 0;
    f_read(&f, text, sizeof text - 1, &got);
    f_close(&f);
    text[got] = '\0';
    for (char *line = text, *next; line && *line; line = next) {
        next = strpbrk(line, "\r\n");
        if (next) { *next++ = '\0'; while (*next == '\r' || *next == '\n') next++; }
        if (!strcasecmp(line, "icons off")) sys_icons = false;
        else if (!strncasecmp(line, "shortcut ", 9) && nshort < SHORTCUTS_MAX) {
            char *bar = strchr(line + 9, '|');
            if (!bar || !bar[1]) continue;
            *bar = '\0';
            snprintf(shortcuts[nshort].label, sizeof shortcuts[nshort].label, "%s", line + 9);
            snprintf(shortcuts[nshort].target, sizeof shortcuts[nshort].target, "%s", bar + 1);
            nshort++;
        }
    }
}

static const uint8_t *shortcut_icon(const shortcut_t *sc) {
    const char *t = sc->target;
    if (!strcasecmp(t, "@doom")) return icon_doom32;
    if (!strcasecmp(t, "@nes")) return icon_nes32;
    if (!strncasecmp(t, "@cmd:", 5)) return icon_terminal32;
    FILINFO fi;
    if (f_stat(t, &fi) == FR_OK && (fi.fattrib & AM_DIR)) return icon_folder32;
    const char *x = gui_path_ext(t);
    if (!strcasecmp(x, ".binx") || !strcasecmp(x, ".bin")) { const uint8_t *own = gui_program_icon(t, 32); return own ? own : icon_app32; }
    if (!strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".bmp") || !strcasecmp(x, ".gif")) return icon_image32;
    if (!strcasecmp(x, ".mp3") || !strcasecmp(x, ".wav")) return icon_media32;
    return icon_notepad32;
}

// A desktop item's icon and label
static void desk_item(int i, const uint8_t **icon, const char **label) {
    if (i < desk_apps()) { *icon = apps[i].icon32; *label = apps[i].short_label; return; }
    const shortcut_t *sc = &shortcuts[i - desk_apps()];
    *icon = shortcut_icon(sc);
    *label = sc->label;
}

static void paint_desktop(void) {
    gfx_fill(&desk, 0, 0, GUI_W, GUI_H, GUI_C_DESKTOP);
    for (int i = 0; i < desk_count(); i++) {
        gfx_rect_t c = icon_cell(i);
        if (c.x + c.w > GUI_W) break;
        const uint8_t *icon;
        const char *label;
        desk_item(i, &icon, &label);
        bool sel = i == icon_sel;
        int ix = c.x + (c.w - 32) / 2;
        if (sel) gfx_icon_tint(&desk, ix, c.y + 1, icon, 32, GUI_C_ACCENT);
        else gfx_icon(&desk, ix, c.y + 1, icon, 32);
        if (i >= desk_apps()) {                             // a shortcut: the little arrow
            gfx_fill(&desk, ix, c.y + 22, 10, 10, 0xFF);
            gfx_frame(&desk, ix, c.y + 22, 10, 10, 0x00);
            for (int k = 0; k < 5; k++) gfx_fill(&desk, ix + 3 + k, c.y + 28 - k, 1, 1, 0x00);
            gfx_hline(&desk, ix + 5, c.y + 24, 4, 0x00);
            gfx_vline(&desk, ix + 8, c.y + 24, 4, 0x00);
        }
        int tw = gfx_text_width(&font_ui, label);
        if (tw > c.w - 4) tw = c.w - 4;
        int tx = c.x + (c.w - tw) / 2, ty = c.y + 33;
        if (sel) gfx_fill(&desk, tx - 2, ty - 1, tw + 4, font_ui.h + 2, GUI_C_ACCENT);
        else gfx_text(&desk, tx + 1, ty + 1, &font_ui, label, 0x00, GFX_NONE, c.w - 4);    // a shadow
        gfx_text(&desk, tx, ty, &font_ui, label, 0xFF, GFX_NONE, c.w - 4);
    }
    mark(gfx_rect(0, 0, GUI_W, GUI_DESK_H));
}

// Open a shortcut's target: a file, a folder, @doom / @nes, @cmd:COMMAND
static void open_target(const char *target, bool from_desktop) {
    if (!strcasecmp(target, "@doom")) { gui_programs_flash(true); return; }
    if (!strcasecmp(target, "@nes")) { gui_programs_flash(false); return; }
    if (!strncasecmp(target, "@cmd:", 5)) { gui_term_command(target + 5); return; }    // (in the Terminal, which shows)
    FILINFO fi;
    if (f_stat(target, &fi) != FR_OK) {
        char msg[200];
        snprintf(msg, sizeof msg, "%s isn't there any more.%s", target, from_desktop ? "\nRight-click the shortcut to remove it." : "");
        gui_message(from_desktop ? "Desktop" : "Search", msg);
        return;
    }
    if (fi.fattrib & AM_DIR) gui_files_open(target);
    else gui_open_file(target);
}

static void desk_open(int i) {
    if (i < 0 || i >= desk_count()) return;
    if (i < desk_apps()) { apps[i].open(); return; }
    open_target(shortcuts[i - desk_apps()].target, true);
}

// From Files and Programs: a new shortcut (label: as shown; target: a path, or @doom / @nes)
void gui_desktop_add(const char *label, const char *target) {
    if (!shortcuts) desk_load();
    if (!shortcuts) return;
    for (int i = 0; i < nshort; i++)
        if (!strcasecmp(shortcuts[i].target, target)) { gui_message("Desktop", "It's on the desktop already."); return; }
    int room = (GUI_W - 8) / ICON_CELL_W * ICON_ROWS;
    if (nshort >= SHORTCUTS_MAX || desk_count() >= room) { gui_message("Desktop", "The desktop is full: remove a shortcut first."); return; }
    if (strlen(target) >= sizeof shortcuts[0].target) { gui_message("Desktop", "That path is too long for a shortcut."); return; }
    snprintf(shortcuts[nshort].label, sizeof shortcuts[nshort].label, "%s", label);
    for (char *c = shortcuts[nshort].label; *c; c++) if (*c == '|') *c = '_';
    snprintf(shortcuts[nshort].target, sizeof shortcuts[nshort].target, "%s", target);
    nshort++;
    desk_save();
    paint_desktop();
}

// Right-click on the desktop: a shortcut's menu, or the desktop's
static int menu_for = -1;                           // the shortcut it's for (index into shortcuts)
static void desk_renamed(const char *text, void *ctx) {
    (void)ctx;
    if (!text || !text[0] || menu_for < 0 || menu_for >= nshort) return;
    snprintf(shortcuts[menu_for].label, sizeof shortcuts[menu_for].label, "%s", text);
    for (char *c = shortcuts[menu_for].label; *c; c++) if (*c == '|') *c = '_';
    desk_save();
    paint_desktop();
}

// Desktop > New command shortcut: the command, then its name
static char new_cmd[121];
static void cmd_named(const char *text, void *ctx) {
    (void)ctx;
    if (!text || !text[0] || !new_cmd[0]) return;
    char target[128];
    snprintf(target, sizeof target, "@cmd:%s", new_cmd);
    gui_desktop_add(text, target);
}
static void cmd_typed(const char *text, void *ctx) {
    (void)ctx;
    if (!text) return;
    while (*text == ' ') text++;
    if (!*text) return;
    if (strlen(text) >= sizeof new_cmd) { gui_message("Desktop", "That command is too long for a shortcut (120 characters at most)."); return; }
    snprintf(new_cmd, sizeof new_cmd, "%s", text);
    char name[24];
    snprintf(name, sizeof name, "%s", text);
    name[0] = (char)toupper((unsigned char)name[0]);
    gui_input(NULL, "New command shortcut", "The shortcut's name:", name, cmd_named, NULL);
}

static void desk_menu_chosen(int item, void *ctx) {
    int on = (int)(intptr_t)ctx;                    // the desktop item right-clicked, or -1
    if (item < 0) return;
    if (on < 0 || on < desk_apps()) {               // the desktop's menu (or an app's icon)
        if (on >= 0 && item == 0) { desk_open(on); return; }
        if (on < 0 && item == 0) {
            new_cmd[0] = '\0';
            gui_input(NULL, "New command shortcut", "The command it runs in the Terminal (such as: security report):", "", cmd_typed, NULL);
            return;
        }
        if (item == 2) {                            // (both menus: the third item)
            sys_icons = !sys_icons;
            icon_sel = -1;
            desk_save();
            paint_desktop();
        }
        return;
    }
    menu_for = on - desk_apps();
    if (item == 0) desk_open(on);
    else if (item == 1) gui_input(NULL, "Rename shortcut", "The shortcut's name:", shortcuts[menu_for].label, desk_renamed, NULL);
    else if (item == 2) {
        memmove(&shortcuts[menu_for], &shortcuts[menu_for + 1], sizeof(shortcut_t) * (size_t)(nshort - menu_for - 1));
        nshort--;
        icon_sel = -1;
        desk_save();
        paint_desktop();
    }
}

static void desk_menu(int on, int x, int y) {
    static const char *items[4];
    int n;
    if (on >= desk_apps()) {
        items[0] = "Open";
        items[1] = "Rename...";
        items[2] = "Remove from desktop";
        n = 3;
    } else {
        int k = 0;
        if (on >= 0) { items[k++] = "Open"; items[k++] = "-"; }
        else { items[k++] = "New command shortcut..."; items[k++] = "-"; }
        items[k++] = sys_icons ? "Hide the apps' icons" : "Show the apps' icons";
        n = k;
    }
    gui_menu(NULL, x, y, items, n, desk_menu_chosen, (void *)(intptr_t)on);
}

#define START_W     70
#define TASK_X0     (START_W + 8)
#define TASK_W_MAX  140
#define CLOCK_W     76
#define SPEAKER_W   26                  // the volume, left of the clock
#define TRAY_W      (CLOCK_W + SPEAKER_W)
#define SPEAKER_X   (GUI_W - TRAY_W + 4)
#define REMOTE_W    62                  // "REMOTE", left of the volume, while the web page has control
static bool remote_shown;

static int tray_room(void) { return TRAY_W + (remote_shown ? REMOTE_W : 0); }

static int task_count(void) {
    int n = 0;
    for (int i = 0; i < nwins; i++) if ((wins[i]->visible || wins[i]->minimized) && !wins[i]->owner) n++;
    return n;
}

static int task_width(void) {
    int n = task_count();
    if (!n) return TASK_W_MAX;
    int room = GUI_W - tray_room() - TASK_X0 - 4;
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
    remote_shown = remote_active();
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
    gui_tray_speaker(&bar, SPEAKER_X, (GUI_TASKBAR_H - 16) / 2, 0xFF);
    if (remote_shown) {                                     // someone is using the screen from the web page
        int rx = GUI_W - TRAY_W - REMOTE_W + 2, rh = GUI_TASKBAR_H - 10;
        gfx_fill(&bar, rx, 5, REMOTE_W - 6, rh, VIDEO_RGB(219, 0, 0));
        int tw = gfx_text_width(&font_ui_bold, "REMOTE");
        gfx_text(&bar, rx + (REMOTE_W - 6 - tw) / 2, 5 + (rh - font_ui_bold.h) / 2, &font_ui_bold, "REMOTE", 0xFF, GFX_NONE, 0);
    }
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

// A main entry's app (NULL for a group); Exit for the last
static const launcher_t *menu_item(int i) {
    if (i == MENU_ITEMS - 1) return &menu_end;
    return is_group(i) ? NULL : APP(menu_entries[i].apps[0]);
}

static int menu_item_y(int i) { return MENU_HEAD_H + i * MENU_ITEM_H + (i == MENU_ITEMS - 1 ? 9 : 0); }


static void folder_icon(gfx_surf_t *s, int x, int y) { gfx_icon(s, x, y, icon_folder16, 16); }

static void arrow_right(gfx_surf_t *s, int x, int y, uint8_t c) {
    for (int i = 0; i < 4; i++) gfx_vline(s, x + i, y - 3 + i, 7 - 2 * i, c);
}

// A group too long for the screen scrolls: the rows shown (sub_rows from
// sub_top), with a strip above and below them that a click (or the wheel,
// or the arrow keys) moves them by
#define SUB_SCROLL_H 14
static int sub_top, sub_rows;
static bool sub_scrolls(void) { return sub_of >= 0 && sub_rows < group_len(sub_of); }
static int sub_rows_y(void) { return 2 + (sub_scrolls() ? SUB_SCROLL_H : 0); }

static void arrow_up_down(gfx_surf_t *s, int cx, int cy, bool up, uint8_t c) {
    for (int i = 0; i < 4; i++) gfx_hline(s, cx - i, up ? cy - 2 + i : cy + 2 - i, 2 * i + 1, c);
}

static void paint_sub(void) {
    if (sub_of < 0 || !sub.px) return;
    gfx_fill(&sub, 0, 0, sub.w, sub.h, GUI_C_WINDOW);
    gfx_frame(&sub, 0, 0, sub.w, sub.h, GUI_C_FRAME);
    int n = group_len(sub_of), y0 = sub_rows_y();
    for (int r = 0; r < sub_rows && sub_top + r < n; r++) {
        int k = sub_top + r;
        char lab[48];
        const uint8_t *icon;
        group_item(sub_of, k, lab, sizeof lab, &icon);
        int y = y0 + r * MENU_ITEM_H;
        if (k == sub_hover) gfx_fill(&sub, 2, y, sub.w - 4, MENU_ITEM_H, GUI_C_SELECT);
        gfx_icon(&sub, 10, y + (MENU_ITEM_H - 16) / 2, icon, 16);
        gfx_text(&sub, 34, y + (MENU_ITEM_H - font_ui.h) / 2, &font_ui, lab, GUI_C_TEXT, GFX_NONE, sub.w - 40);
    }
    if (sub_scrolls()) {
        gfx_fill(&sub, 1, 1, sub.w - 2, SUB_SCROLL_H, GUI_C_FACE);
        gfx_fill(&sub, 1, sub.h - 1 - SUB_SCROLL_H, sub.w - 2, SUB_SCROLL_H, GUI_C_FACE);
        arrow_up_down(&sub, sub.w / 2, 1 + SUB_SCROLL_H / 2, true, sub_top > 0 ? GUI_C_TEXT : GUI_C_TEXT_DIM);
        arrow_up_down(&sub, sub.w / 2, sub.h - 1 - SUB_SCROLL_H / 2, false, sub_top + sub_rows < n ? GUI_C_TEXT : GUI_C_TEXT_DIM);
    }
    mark(sub_r);
}

static bool sub_scroll(int d) {                         // true: it moved
    if (!sub_scrolls()) return false;
    int n = group_len(sub_of), t = sub_top + d;
    if (t > n - sub_rows) t = n - sub_rows;
    if (t < 0) t = 0;
    if (t == sub_top) return false;
    sub_top = t;
    paint_sub();
    return true;
}

static void sub_close(void) {
    if (sub_of < 0) return;
    mark(sub_r);
    gui_free(sub.px);
    sub.px = NULL;
    sub_of = sub_hover = -1;
    sub_top = 0;
}

static void paint_menu(void);

static void sub_open(int i, bool keyboard) {
    if (sub_of == i) return;
    sub_close();
    if (i < 0 || !is_group(i)) return;
    if (is_programs(i)) { gui_program_icons_forget(); programs_menu_load(); }
    int n = group_len(i), fit = (GUI_DESK_H - 4) / MENU_ITEM_H;
    sub_rows = n;
    if (n > fit) sub_rows = (GUI_DESK_H - 4 - 2 * SUB_SCROLL_H) / MENU_ITEM_H;   // (too many: it scrolls)
    sub_top = 0;
    int h = sub_rows * MENU_ITEM_H + 4 + (n > fit ? 2 * SUB_SCROLL_H : 0);
    int y = menu_r.y + menu_item_y(i) - 2;
    if (y + h > GUI_DESK_H) y = GUI_DESK_H - h;
    if (y < 0) y = 0;
    sub_r = gfx_rect(menu_r.x + menu_r.w - 2, y, SUB_W, h);
    uint8_t *px = gui_alloc((uint32_t)(SUB_W * h));
    if (!px) return;
    sub = (gfx_surf_t){ px, SUB_W, h, SUB_W };
    sub_of = i;
    sub_hover = keyboard ? 0 : -1;
    paint_sub();
}

static bool searching(void);
static void paint_search(void);

static void paint_menu(void) {
    gfx_fill(&menu, 0, 0, menu.w, menu.h, GUI_C_WINDOW);
    gfx_frame(&menu, 0, 0, menu.w, menu.h, GUI_C_FRAME);
    gfx_fill(&menu, 1, 1, menu.w - 2, MENU_HEAD_H - 2, GUI_C_ACCENT);
    gfx_icon(&menu, 10, (MENU_HEAD_H - 16) / 2, icon_logo16, 16);
    gfx_text(&menu, 34, (MENU_HEAD_H - font_ui_bold.h) / 2, &font_ui_bold, "shred OS " CURRENT_BUILD_VERSION, 0xFF, GFX_NONE, 0);
    if (searching()) { paint_search(); mark(menu_r); return; }
    for (int i = 0; i < MENU_ITEMS; i++) {
        int y = menu_item_y(i);
        if (i == MENU_ITEMS - 1) gfx_hline(&menu, 8, y - 5, menu.w - 16, GUI_C_FACE);
        if (i == menu_hover || i == sub_of) gfx_fill(&menu, 2, y, menu.w - 4, MENU_ITEM_H, GUI_C_SELECT);
        int ty = y + (MENU_ITEM_H - font_ui.h) / 2;
        if (is_group(i)) {
            folder_icon(&menu, 12, y + (MENU_ITEM_H - 16) / 2);
            gfx_text(&menu, 38, ty, &font_ui, menu_entries[i].label, GUI_C_TEXT, GFX_NONE, 0);
            arrow_right(&menu, menu.w - 16, y + MENU_ITEM_H / 2, GUI_C_TEXT);
        } else {
            const launcher_t *it = menu_item(i);
            gfx_icon(&menu, 12, y + (MENU_ITEM_H - 16) / 2, it->icon16, 16);
            gfx_text(&menu, 38, ty, &font_ui, it->label, GUI_C_TEXT, GFX_NONE, 0);
        }
    }
    mark(menu_r);
}

// ---------------------------------------------------------------------------
// Searching from the start menu: typing while it's open finds programs (by
// name and by what they're for) and, a moment later, files and folders on
// the SD card by name. Enter opens the first (or the one picked).
// ---------------------------------------------------------------------------

#define SEARCH_W        300
#define SEARCH_MAX      7                           // (the rows the menu has room for)
#define SEARCH_BOX_H    30
#define SEARCH_WAIT_MS  300                         // after the last key, the card is searched
#define SEARCH_BUDGET_US 250000                     // ... for this long at most
static char sq[32];
static int sq_n;
// A result: an app (app >= 0); a file or folder found on the card; or (named)
// a program, Doom / NES or a desktop shortcut, opened by its target
typedef struct { int app; bool folder, named; char label[24]; char path[160]; } sres_t;
static sres_t *sres;                                // (SEARCH_MAX of them, while searching)
static int nsres, sres_sel, sres_apps;
static absolute_time_t search_due;
static bool search_pending, search_cut;

// What each program is for, so "music" finds the Media Player
static const char *app_words(const char *label) {
    static const struct { const char *label, *words; } w[] = {
        { "Files", "folders explorer copy move delete zip disk card" },
        { "Notepad", "text editor write notes edit" },
        { "WordPad", "word processor document rtf letter formatting write" },
        { "Paint", "draw picture drawing" },
        { "Image viewer", "photos pictures png jpeg bmp gif" },
        { "System monitor", "cpu memory temperature voltage performance load psram map ram" },
        { "Hardware", "board pins devices usb psram" },
        { "Firmware Update", "firmware update upgrade flash install uf2 version rollback bootloader" },
        { "Task Manager", "processes running programs kill end" },
        { "Terminal", "console command prompt shell dos" },
        { "Programs", "apps run games bin" },
        { "Media Player", "music mp3 wav audio sound songs radio" },
        { "Calculator", "math numbers sums" },
        { "Hex editor", "binary bytes" },
        { "AI", "groq chat ask question assistant" },
        { "Settings", "network time date clock password display mouse keyboard options" },
        { "Help", "how keys shortcuts manual" },
        { "About shred OS", "version" },
    };
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) if (!strcmp(w[i].label, label)) return w[i].words;
    return "";
}

static bool has_text(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) if (!strncasecmp(p, needle, n)) return true;
    return false;
}

// The programs in \shredx (read when a search starts), for finding by name
#define SEARCH_PROGS 32
static char (*sprog)[24];
static int nsprog;

static void search_progs_load(void) {
    nsprog = 0;
    gui_program_icons_forget();                     // (icons copied in meanwhile: read again)
    if (!sprog) sprog = gui_alloc(SEARCH_PROGS * 24);
    if (!sprog) return;
    DIR d;
    static FILINFO __uninitialized_psram("gui") fi;
    if (f_findfirst(&d, &fi, "/shredx", "*.binx") != FR_OK) return;
    while (fi.fname[0] && nsprog < SEARCH_PROGS) {
        if (!(fi.fattrib & AM_DIR) && strlen(fi.fname) < 24) strcpy(sprog[nsprog++], fi.fname);
        if (f_findnext(&d, &fi) != FR_OK) break;
    }
    f_closedir(&d);
}

static void add_named(const char *label, const char *target) {
    if (nsres >= SEARCH_MAX) return;
    for (int k = 0; k < nsres; k++) if (sres[k].named && !strcasecmp(sres[k].path, target)) return;    // (once)
    sres[nsres].app = -1;
    sres[nsres].named = true;
    sres[nsres].folder = false;
    snprintf(sres[nsres].label, sizeof sres[nsres].label, "%s", label);
    snprintf(sres[nsres].path, sizeof sres[nsres].path, "%s", target);
    nsres++;
}

static void search_apps(void) {
    nsres = 0;
    for (int pass = 0; pass < 2; pass++) {                  // names first, then what they're for
        for (int i = 0; i < NAPPS && nsres < SEARCH_MAX; i++) {
            bool name = has_text(apps[i].label, sq), word = has_text(app_words(apps[i].label), sq);
            if (pass == 0 ? !name : (name || !word)) continue;
            sres[nsres].app = i;
            sres[nsres].named = false;
            sres[nsres].path[0] = '\0';
            nsres++;
        }
        if (pass) continue;
        // ... then by name: Doom, NES, the programs in \shredx, the desktop's shortcuts
        if (has_text("Doom", sq) && doom_installed()) add_named("Doom", "@doom");
        if ((has_text("NES", sq) || has_text("Nintendo games emulator", sq)) && nes_installed()) add_named("NES", "@nes");
        for (int i = 0; i < nsprog; i++) {             // by the name Programs shows ("Visual Basic") or the file's ("vb")
            char stem[24], lab[40], target[40];
            snprintf(stem, sizeof stem, "%s", sprog[i]);
            char *dot = strrchr(stem, '.');
            if (dot) *dot = '\0';
            gui_programs_label(sprog[i], lab, sizeof lab);
            if (!has_text(lab, sq) && !has_text(stem, sq)) continue;
            snprintf(target, sizeof target, "/shredx/%s", sprog[i]);
            add_named(lab, target);
        }
        for (int i = 0; i < nshort; i++)
            if (has_text(shortcuts[i].label, sq) || (!strncasecmp(shortcuts[i].target, "@cmd:", 5) && has_text(shortcuts[i].target + 5, sq)))
                add_named(shortcuts[i].label, shortcuts[i].target);
    }
    sres_apps = nsres;
}

// The card's files and folders whose names have it in them (depth first, a while at most)
static void search_walk(char *path, int depth, uint64_t until) {
    if (depth > 8 || nsres >= SEARCH_MAX) return;
    DIR d;
    if (f_opendir(&d, path[0] ? path : "/") != FR_OK) return;
    static FILINFO __uninitialized_psram("gui") fi;  // (one for all the levels: the GUI's stack is 16 KB)
    size_t pl = strlen(path);
    while (nsres < SEARCH_MAX && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (time_us_64() > until) { search_cut = true; break; }
        if ((fi.fattrib & AM_SYS) && (fi.fattrib & AM_HID)) continue;
        if (pl + 1 + strlen(fi.fname) >= sizeof sres[0].path) continue;
        snprintf(path + pl, 160 - pl, "/%s", fi.fname);
        bool dup = false;                           // (a program or shortcut already listed)
        for (int k = 0; k < nsres && !dup; k++) dup = sres[k].named && !strcasecmp(sres[k].path, path);
        if (!dup && has_text(fi.fname, sq)) {
            snprintf(sres[nsres].path, sizeof sres[nsres].path, "%s", path);
            sres[nsres].app = -1;
            sres[nsres].named = false;
            sres[nsres].folder = fi.fattrib & AM_DIR;
            nsres++;
        }
        if ((fi.fattrib & AM_DIR) && nsres < SEARCH_MAX) search_walk(path, depth + 1, until);
        path[pl] = '\0';
    }
    f_closedir(&d);
}

static void search_files(void) {
    nsres = sres_apps;
    search_cut = false;
    if (sq_n < 2) return;                                   // (one letter would match most of the card)
    static char __uninitialized_psram("gui") path[160];
    path[0] = '\0';
    search_walk(path, 0, time_us_64() + SEARCH_BUDGET_US);
}

static bool searching(void) { return sq_n > 0; }

static void menu_resize(int w);
static void menu_show(bool open);
static void search_set(void) {
    if (!sres) {                                    // a new search: the programs in \shredx as they are now
        sres = gui_alloc(sizeof(sres_t) * SEARCH_MAX);
        search_progs_load();
    }
    if (!sres) { sq_n = 0; sq[0] = '\0'; return; }
    search_apps();
    sres_sel = 0;
    search_pending = sq_n >= 2;
    search_due = make_timeout_time_ms(SEARCH_WAIT_MS);
    menu_resize(searching() ? SEARCH_W : MENU_W);
}

static void search_clear(void) {
    sq_n = 0;
    sq[0] = '\0';
    nsres = sres_apps = 0;
    search_pending = false;
    gui_free(sres);
    sres = NULL;
    gui_free(sprog);
    sprog = NULL;
    nsprog = 0;
}

static void search_open(int i) {
    if (i < 0 || i >= nsres) return;
    sres_t r = sres[i];
    char path[164];
    snprintf(path, sizeof path, "%s", r.path[0] ? r.path : "/");
    menu_show(false);
    if (r.app >= 0) { apps[r.app].open(); return; }
    if (r.named) { open_target(r.path, false); return; }
    if (r.folder) gui_files_open(path);
    else gui_open_file(path);
}

static const uint8_t *file_icon16(const char *path, bool folder) {
    if (folder) return icon_folder16;
    const char *x = gui_path_ext(path);
    if (!strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".bmp") || !strcasecmp(x, ".gif")) return icon_image16;
    if (!strcasecmp(x, ".mp3") || !strcasecmp(x, ".wav")) return icon_media16;
    if (!strcasecmp(x, ".binx")) { const uint8_t *own = gui_program_icon(path, 16); return own ? own : icon_app16; }  // (its NAME.icn, if it has one)
    if (!strcasecmp(x, ".bin")) return icon_programs16;
    return icon_notepad16;
}

static int search_row_y(int i) { return MENU_HEAD_H + SEARCH_BOX_H + 6 + i * MENU_ITEM_H; }

static void paint_search(void) {
    int y = MENU_HEAD_H + 4;
    gfx_fill(&menu, 8, y, menu.w - 16, SEARCH_BOX_H - 6, 0xFF);
    gfx_frame(&menu, 8, y, menu.w - 16, SEARCH_BOX_H - 6, GUI_C_ACCENT);
    int tx = 14, ty = y + (SEARCH_BOX_H - 6 - font_ui.h) / 2;
    tx += gfx_text(&menu, tx, ty, &font_ui, sq, GUI_C_TEXT, GFX_NONE, menu.w - 40);
    gfx_vline(&menu, tx + 1, ty, font_ui.h, GUI_C_TEXT);
    for (int i = 0; i < nsres; i++) {
        int ry = search_row_y(i);
        if (ry + MENU_ITEM_H > menu.h - 22) break;
        if (i == sres_sel) gfx_fill(&menu, 2, ry, menu.w - 4, MENU_ITEM_H, GUI_C_SELECT);
        int cy = ry + (MENU_ITEM_H - font_ui.h) / 2;
        if (sres[i].app >= 0) {
            gfx_icon(&menu, 12, ry + (MENU_ITEM_H - 16) / 2, apps[sres[i].app].icon16, 16);
            gfx_text(&menu, 38, cy, &font_ui, apps[sres[i].app].label, GUI_C_TEXT, GFX_NONE, menu.w - 46);
        } else if (sres[i].named) {
            const char *t = sres[i].path;
            const uint8_t *ic = t[0] != '@' ? file_icon16(t, false) : !strncasecmp(t, "@cmd:", 5) ? icon_terminal16 :
                                !strcasecmp(t, "@doom") ? icon_doom16 : !strcasecmp(t, "@nes") ? icon_nes16 : icon_programs16;
            const char *kind = !strcasecmp(t, "@doom") || !strcasecmp(t, "@nes") ? "restarts the board" :
                               !strncasecmp(t, "@cmd:", 5) ? "command shortcut" : !strncasecmp(t, "/shredx/", 8) ? "program" : "shortcut";
            gfx_icon(&menu, 12, ry + (MENU_ITEM_H - 16) / 2, ic, 16);
            int w = gfx_text(&menu, 38, cy, &font_ui, sres[i].label, GUI_C_TEXT, GFX_NONE, menu.w - 46);
            if (38 + w + 12 < menu.w - 12) gfx_text(&menu, 38 + w + 8, cy, &font_ui, kind, GUI_C_TEXT_DIM, GFX_NONE, menu.w - 46 - w - 8);
        } else {
            const char *name = strrchr(sres[i].path, '/');
            name = name ? name + 1 : sres[i].path;
            gfx_icon(&menu, 12, ry + (MENU_ITEM_H - 16) / 2, file_icon16(sres[i].path, sres[i].folder), 16);
            int w = gfx_text(&menu, 38, cy, &font_ui, name, GUI_C_TEXT, GFX_NONE, menu.w - 46);
            char where[164];                                // the folder it's in, dimmed
            snprintf(where, sizeof where, "%.*s", (int)(name - sres[i].path - 1), sres[i].path);
            for (char *c = where; *c; c++) if (*c == '/') *c = '\\';
            if (38 + w + 12 < menu.w - 12)
                gfx_text(&menu, 38 + w + 8, cy, &font_ui, where[0] ? where : "\\", GUI_C_TEXT_DIM, GFX_NONE, menu.w - 46 - w - 8);
        }
    }
    const char *note = search_pending ? "Searching the card..." : nsres == 0 ? "Nothing found" :
                       search_cut ? "Enter opens; (the card wasn't all searched)" : "Enter opens the one picked";
    gfx_text(&menu, 12, menu.h - 20, &font_ui, note, GUI_C_TEXT_DIM, GFX_NONE, menu.w - 20);
}

static int search_index_at(int x, int y) {
    if (!menu_open || !searching() || !gfx_rect_has(menu_r, x, y)) return -1;
    int ly = y - menu_r.y;
    for (int i = 0; i < nsres; i++) if (ly >= search_row_y(i) && ly < search_row_y(i) + MENU_ITEM_H) return i;
    return -1;
}

// Keys while the start menu is open: true if they were the search's
static bool search_key(uint8_t key, uint8_t mods) {
    char c = gui_key_char(key, mods);
    if (c >= 32 && c < 127 && !(mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL | KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT))) {
        if (!searching() && c == ' ') return false;
        if (sq_n < (int)sizeof sq - 1) { sq[sq_n++] = c; sq[sq_n] = '\0'; }
        search_set();
        return true;
    }
    if (!searching()) return false;
    if (key == HID_KEY_BACKSPACE) {
        if (sq_n) sq[--sq_n] = '\0';
        if (!sq_n) { search_clear(); menu_resize(MENU_W); }
        else search_set();
        return true;
    }
    if (key == HID_KEY_ESCAPE) { search_clear(); menu_resize(MENU_W); return true; }
    if (key == HID_KEY_ARROW_DOWN || key == HID_KEY_ARROW_UP) {
        if (nsres) { sres_sel = (sres_sel + (key == HID_KEY_ARROW_DOWN ? 1 : nsres - 1)) % nsres; paint_menu(); }
        return true;
    }
    if (key == HID_KEY_ENTER || key == HID_KEY_KEYPAD_ENTER) {
        if (search_pending) { search_pending = false; search_files(); }    // (Enter before the card was looked at)
        search_open(sres_sel < nsres ? sres_sel : 0);
        return true;
    }
    return true;
}

// From the GUI's loop: the card searched once typing pauses
static void search_task(void) {
    if (!menu_open || !search_pending || !time_reached(search_due)) return;
    search_pending = false;
    search_files();
    if (sres_sel >= nsres) sres_sel = 0;
    paint_menu();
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
        sub_close();
        search_clear();
        menu_open = false;
        mark(menu_r);
        gui_free(menu.px);
        menu.px = NULL;
    }
    taskbar_stale = true;
}

// The menu wider while searching (room for files' folders), as it was after
static void menu_resize(int w) {
    if (!menu_open) return;
    if (w != menu_r.w) {
        uint8_t *px = gui_alloc((uint32_t)(w * menu_r.h));
        if (px) {
            sub_close();
            mark(menu_r);
            gui_free(menu.px);
            menu = (gfx_surf_t){ px, w, menu_r.h, w };
            menu_r.w = w;
        }
    }
    paint_menu();
}

static int sub_index_at(int x, int y) {
    if (sub_of < 0 || !gfx_rect_has(sub_r, x, y)) return -1;
    int ly = y - sub_r.y - sub_rows_y();
    if (ly < 0) return -1;
    int r = ly / MENU_ITEM_H;
    if (r >= sub_rows) return -1;
    int k = sub_top + r;
    return k < group_len(sub_of) ? k : -1;
}

// A click on a scrolling group's strips: -1 up, 1 down, 0 neither
static int sub_strip_at(int x, int y) {
    if (!sub_scrolls() || !gfx_rect_has(sub_r, x, y)) return 0;
    int ly = y - sub_r.y;
    if (ly < 1 + SUB_SCROLL_H) return -1;
    if (ly >= sub_r.h - 1 - SUB_SCROLL_H) return 1;
    return 0;
}

// The wheel over the start menu's open group (true: it was over it)
static bool menu_wheel(int x, int y, int wheel) {
    if (!menu_open || sub_of < 0 || !gfx_rect_has(sub_r, x, y)) return false;
    sub_scroll(-wheel);
    return true;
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
    if (l) l->open();
}

// The pointer over the menu: what's under it lights up; a group opens
static void menu_hover_at(int x, int y) {
    if (searching()) {
        int i = search_index_at(x, y);
        if (i >= 0 && i != sres_sel) { sres_sel = i; paint_menu(); }
        return;
    }
    int k = sub_index_at(x, y);
    if (k >= 0 || (sub_of >= 0 && gfx_rect_has(sub_r, x, y))) {
        if (k != sub_hover) { sub_hover = k; paint_sub(); }
        if (menu_hover != sub_of) { menu_hover = sub_of; paint_menu(); }
        return;
    }
    int i = menu_index_at(x, y);
    if (i < 0) {                                            // off the menu: a group stays open
        if (menu_hover >= 0 && menu_hover != sub_of) { menu_hover = sub_of; paint_menu(); }
        return;
    }
    if (i != menu_hover) {
        menu_hover = i;
        if (is_group(i)) sub_open(i, false);
        else sub_close();
        paint_menu();
    }
}

// A click on the menu (true: it was on it)
static bool menu_click(int x, int y) {
    if (searching()) {
        if (!gfx_rect_has(menu_r, x, y)) return false;
        int i = search_index_at(x, y);
        if (i >= 0) search_open(i);
        return true;
    }
    int k = sub_index_at(x, y);
    if (k >= 0) { int g = sub_of; menu_show(false); group_open_item(g, k); return true; }
    int strip = sub_strip_at(x, y);
    if (strip) { sub_scroll(strip * (sub_rows - 1 > 0 ? sub_rows - 1 : 1)); return true; }
    if (sub_of >= 0 && gfx_rect_has(sub_r, x, y)) return true;
    int i = menu_index_at(x, y);
    if (i < 0) return false;
    if (is_group(i)) { sub_open(i, false); paint_menu(); }
    else launch(menu_item(i));
    return true;
}

static void menu_key(uint8_t key) {
    bool in_sub = sub_of >= 0 && sub_hover >= 0;
    if (key == HID_KEY_ESCAPE || (key == HID_KEY_ARROW_LEFT && sub_of >= 0)) {
        if (sub_of >= 0) { menu_hover = sub_of; sub_close(); paint_menu(); }
        else menu_show(false);
    } else if (key == HID_KEY_ARROW_DOWN || key == HID_KEY_ARROW_UP) {
        int d = key == HID_KEY_ARROW_DOWN ? 1 : -1;
        if (in_sub) {
            int n = group_len(sub_of);
            sub_hover = (sub_hover + d + n) % n;
            if (sub_hover < sub_top) sub_top = sub_hover;               // (kept in view)
            if (sub_hover >= sub_top + sub_rows) sub_top = sub_hover - sub_rows + 1;
            paint_sub();
        }
        else { sub_close(); menu_hover = (menu_hover + d + MENU_ITEMS) % MENU_ITEMS; if (menu_hover < 0) menu_hover = 0; paint_menu(); }
    } else if (key == HID_KEY_ARROW_RIGHT || key == HID_KEY_ENTER || key == HID_KEY_KEYPAD_ENTER) {
        if (in_sub) { if (key != HID_KEY_ARROW_RIGHT) { int g = sub_of, k = sub_hover; menu_show(false); group_open_item(g, k); } }
        else if (menu_hover >= 0 && is_group(menu_hover)) { sub_open(menu_hover, true); paint_sub(); paint_menu(); }
        else if (menu_hover >= 0 && key != HID_KEY_ARROW_RIGHT) launch(menu_item(menu_hover));
    }
}

// ---------------------------------------------------------------------------
// Programs from the SD card
// ---------------------------------------------------------------------------

// Run a program from the SD card. Desktop programs (.binx: their own windows)
// start on their own, alongside any others; console ones (.bin) run in the
// Terminal, which shows.
void gui_run_program(const char *path) {
    if (!strcasecmp(gui_path_ext(path), ".binx")) {
        char cmd[300];
        snprintf(cmd, sizeof cmd, "\"%s\"", path);
        const char *why = app_launch(cmd);
        if (why) {
            char msg[300];
            snprintf(msg, sizeof msg, "The program couldn't start:\n%s", why);
            gui_message("Programs", msg);
        }
        return;
    }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "run \"%s\"", path);
    gui_term_command(cmd);
}

// The outside libraries and fonts in shred OS and its program kit (shredx programs):
// About's Libraries button writes them to \Reports\libraries.txt and opens
// it in Notepad
#define LIBRARIES_PATH "/Reports/libraries.txt"
static const char libraries_text[] =
"Outside libraries and fonts in shred OS and the shredx programs\r\n"
"===============================================================\r\n"
"\r\n"
"shred OS (the firmware)\r\n"
"-----------------------\r\n"
"Raspberry Pi Pico SDK 2.3.1          BSD 3-Clause, Raspberry Pi Ltd\r\n"
"  HDMI (HSTX) output based on pico-examples' dvi_out_hstx_encoder\r\n"
"  (BSD 3-Clause, Raspberry Pi Ltd)\r\n"
"newlib (C library)                   BSD-style licenses, Red Hat and others\r\n"
"TinyUSB 0.18.0                       MIT, Ha Thach (tinyusb.org)\r\n"
"Pico-PIO-USB 0.7.3                   MIT, sekigon-gonnoc\r\n"
"Mbed TLS 3.6.6 (HTTPS, SSH)          Apache 2.0, the Mbed TLS Contributors\r\n"
"FatFs R0.16 (patch 2)                FatFs license (BSD-style), ChaN\r\n"
"zlib 1.2.11 (ZIP, PNG)               zlib license, Jean-loup Gailly and\r\n"
"                                     Mark Adler\r\n"
"PNGdec (PNG pictures)                Apache 2.0, BitBank Software (Larry Bank)\r\n"
"TJpgDec R0.03 (JPEG pictures)        BSD-style, ChaN\r\n"
"stb_image 2.34 (progressive JPEGs)   Public domain (or MIT), Sean Barrett\r\n"
"minimp3 (MP3 audio)                  CC0 (public domain), lieff\r\n"
"\r\n"
"Fonts\r\n"
"-----\r\n"
"DejaVu Sans (rendered to bitmaps)    Bitstream Vera license, the DejaVu\r\n"
"                                     fonts team and Bitstream\r\n"
"Spleen                               BSD 2-Clause, Frederic Cambus\r\n"
"\r\n"
"shredx programs (the program kit)\r\n"
"---------------------------------\r\n"
"newlib (C library), from the Arm GNU Toolchain\r\n"
"QuickJS 2026-06-04 (Browser's        MIT, Fabrice Bellard and\r\n"
"  JavaScript)                        Charlie Gordon\r\n"
"Spleen (QBasic's font)               BSD 2-Clause, Frederic Cambus\r\n"
"MojoZork (Zork's Z-Machine)          zlib license, Ryan C. Gordon\r\n"
"Zork I story file                    MIT, Microsoft\r\n"
"Anarch                               CC0 (public domain), drummyfish\r\n"
"Licar                                CC0 (public domain), drummyfish\r\n"
"Flite's cmu_us_kal16 voice (Talk)    BSD-style, Carnegie Mellon University\r\n"
"CMU Pronouncing Dictionary (Speak,   BSD 2-Clause, Carnegie Mellon\r\n"
"  Talk)                              University\r\n"
"\r\n"
"Each library's full license is with its source: in the firmware's source\r\n"
"folder (and lib\\), and in the program kit's third_party\\ and quickjs\\.\r\n";

static void about_done(int button, void *ctx) {
    (void)ctx;
    if (button != 1) return;
    f_mkdir("/Reports");                            // (already there: fine)
    FIL f;
    UINT put = 0;
    bool ok = f_open(&f, LIBRARIES_PATH, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK;
    if (ok) {
        ok = f_write(&f, libraries_text, sizeof libraries_text - 1, &put) == FR_OK && put == sizeof libraries_text - 1;
        if (f_close(&f) != FR_OK) ok = false;
    }
    if (!ok) { gui_message("About shred OS", "The list of libraries couldn't be written\nto \\Reports\\libraries.txt."); return; }
    gui_notepad_open(LIBRARIES_PATH);
}

static void message_about(void) {
    char text[300];
    snprintf(text, sizeof text,
             "shred OS %s by rehsd\n"
             "RP2350B at 252 MHz, %u MB PSRAM\n"
             "Screen: 640 x 480, 256 colors\n"
             "\n"
             "Libraries: the outside libraries and fonts in\n"
             "shred OS and the shredx programs, in Notepad",
             CURRENT_BUILD_VERSION, (unsigned)(psramctl_size() >> 20));
    static const char *const buttons[] = { "OK", "Libraries" };
    gui_ask_placed(NULL, "About shred OS", text, buttons, 2, about_done, NULL);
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
    clip_ver++;
}

uint32_t gui_clip_version(void) { return clip_ver; }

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

uint32_t gui_pool_used(void) { return ppool_used(); }
uint32_t gui_pool_size(void) { return ppool_size(); }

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

static void set_ptr(int part) {
    int s = part == HIT_RIGHT ? PTR_LR : part == HIT_BOTTOM ? PTR_UD : part == HIT_CORNER ? PTR_CORNER : PTR_ARROW;
    if (s == ptr_shape) return;
    mark(cursor_rect());
    ptr_shape = s;
    mark(cursor_rect());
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
    if (menu_open) menu_hover_at(mx, my);
    int part;
    gui_win_t *w = window_at(mx, my, &part);
    set_hover(w, part);
    set_ptr(drag == DRAG_RESIZE ? drag_part : (w ? part : HIT_NONE));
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
        if (button == SHRED_MOUSE_LEFT && menu_click(mx, my)) return;
        if (gfx_rect_has(menu_r, mx, my) || (sub_of >= 0 && gfx_rect_has(sub_r, mx, my))) return;
        bool on_start = my >= GUI_DESK_H && mx < START_W + 3;
        menu_show(false);
        if (on_start) return;
        if (!gfx_rect_has(gfx_rect(0, GUI_DESK_H, GUI_W, GUI_TASKBAR_H), mx, my) &&
            !window_at(mx, my, NULL)) return;                   // a click on the desktop just closes it
    }

    if (my >= GUI_DESK_H) {                                     // taskbar
        if (button != SHRED_MOUSE_LEFT) return;
        if (mx < START_W + 3) { menu_show(true); return; }
        if (mx >= GUI_W - CLOCK_W) { gui_tray_clock_click(); return; }
        if (mx >= GUI_W - TRAY_W) { gui_tray_volume_click(SPEAKER_X); return; }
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
        for (int i = 0; i < desk_count(); i++) if (gfx_rect_has(icon_cell(i), mx, my)) sel = i;
        if (sel != icon_sel) { icon_sel = sel; paint_desktop(); }
        if (button == SHRED_MOUSE_RIGHT) { desk_menu(sel, mx, my); return; }
        if (sel >= 0 && dbl && button == SHRED_MOUSE_LEFT) desk_open(sel);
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
    if (d == DRAG_MOVE) {                           // (written a little later, in task_body)
        pos_remember(w);
        if (wpos_dirty) wpos_save_at = make_timeout_time_ms(POS_SAVE_DELAY_MS);
    }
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
        pos_remember(w);
        if (wpos_dirty) wpos_save_at = make_timeout_time_ms(POS_SAVE_DELAY_MS);
    } else if (d == DRAG_CLIENT) {
        client_event(w, GUI_EV_MOUSE_UP, button, false, 0);
        if (mbuttons) { drag = DRAG_CLIENT; drag_win = w; }      // another button still down
    }
}

static void handle_mouse(void) {
    shred_mouse_t ev;
    while (mouse_event(&ev)) {
        console_touch(CONSOLE_LOCAL);                       // using the desktop counts against the idle lock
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
        if (ev.wheel && pop.open && gfx_rect_has(pop.r, mx, my)) {     // a pop-up under the pointer
            gui_event_t e = { .type = GUI_EV_WHEEL, .x = mx - pop.r.x, .y = my - pop.r.y, .wheel = ev.wheel };
            pop.ops->event(&e, pop.ctx);
        } else if (ev.wheel && my >= GUI_DESK_H && mx >= GUI_W - TRAY_W && mx < GUI_W - CLOCK_W) {
            gui_tray_wheel(ev.wheel);                       // over the speaker: the volume
        } else if (ev.wheel && menu_wheel(mx, my, ev.wheel)) {
            // (the start menu's open group scrolled)
        } else if (ev.wheel) {
            int part;
            gui_win_t *w = window_at(mx, my, &part);
            if (w && part == HIT_CLIENT) client_event(w, GUI_EV_WHEEL, 0, false, ev.wheel);
        }
    }
}

// ---------------------------------------------------------------------------
// Alt+Tab: the window switcher. While Alt is held, a panel shows each window
// (a picture of it, its icon and title), most recently used first, with the
// one before the front window picked. Tab moves on, Shift+Tab back (the
// arrows too); letting go of Alt switches to the one picked. Esc (or a click
// outside) leaves things as they were; a click on one switches to it. A quick
// Alt+Tab, let go at once, swaps the two front windows, as on Windows.
// ---------------------------------------------------------------------------

#define SW_THUMB_W  128                     // a window's picture fits in this
#define SW_THUMB_H  88
#define SW_TITLE_H  22                      // the icon and title above it
#define SW_TILE_W   (SW_THUMB_W + 16)
#define SW_TILE_H   (SW_TITLE_H + SW_THUMB_H + 8)
#define SW_GAP      6
#define SW_PAD      10
#define SW_COLS     4
#define SW_ROWS     3                       // (more windows than fit: the rows scroll)
#define SW_BG       GUI_C_TASKBAR
#define SW_HI       VIDEO_RGB(73, 219, 255)
#define SW_ALT      (KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT)

typedef struct {
    gui_win_t *w[GUI_MAX_WIN];              // front to back
    uint8_t tw[GUI_MAX_WIN], th[GUI_MAX_WIN];   // each picture's size (0: none)
    uint8_t *thumbs;                        // the pictures, SW_THUMB_W x SW_THUMB_H apart (PSRAM pool)
    int n, sel, cols, rows, top;            // top: the first row shown
    int tile_h;                             // SW_TILE_H, or SW_TITLE_H + 6 without pictures
    bool pictures;
} switcher_t;
static switcher_t __uninitialized_psram("gui") sw;     // (set up each time it opens)

// A picture of the window, shrunk to fit (each pixel the average of four)
static void sw_thumb(int i) {
    const gfx_surf_t *src = &sw.w[i]->surf;
    sw.tw[i] = sw.th[i] = 0;
    if (!src->px || src->w < 2 || src->h < 2) return;
    int tw = SW_THUMB_W, th = src->h * SW_THUMB_W / src->w;
    if (th > SW_THUMB_H) { th = SW_THUMB_H; tw = src->w * SW_THUMB_H / src->h; }
    if (tw > src->w) tw = src->w;
    if (th > src->h) th = src->h;
    if (tw < 1 || th < 1) return;
    uint8_t *out = sw.thumbs + (size_t)i * SW_THUMB_W * SW_THUMB_H;
    for (int y = 0; y < th; y++) {
        int y0 = y * src->h / th, y1 = (2 * y + 1) * src->h / (2 * th);
        const uint8_t *r0 = src->px + (size_t)y0 * src->stride, *r1 = src->px + (size_t)y1 * src->stride;
        for (int x = 0; x < tw; x++) {
            int x0 = x * src->w / tw, x1 = (2 * x + 1) * src->w / (2 * tw);
            uint8_t p[4] = { r0[x0], r0[x1], r1[x0], r1[x1] };
            int r = 0, g = 0, b = 0;
            for (int k = 0; k < 4; k++) { r += p[k] >> 5; g += (p[k] >> 2) & 7; b += p[k] & 3; }
            out[y * tw + x] = (uint8_t)(((r + 2) / 4) << 5 | ((g + 2) / 4) << 2 | (b + 2) / 4);
        }
    }
    sw.tw[i] = (uint8_t)tw;
    sw.th[i] = (uint8_t)th;
}

static gfx_rect_t sw_tile(int i) {          // (in the panel; i must be in a row shown)
    int r = i / sw.cols - sw.top, c = i % sw.cols;
    return gfx_rect(SW_PAD + c * (SW_TILE_W + SW_GAP), SW_PAD + r * (sw.tile_h + SW_GAP), SW_TILE_W, sw.tile_h);
}

static void sw_paint(gfx_surf_t *s, void *ctx) {
    (void)ctx;
    gfx_fill(s, 0, 0, s->w, s->h, SW_BG);
    gfx_frame(s, 0, 0, s->w, s->h, GUI_C_TASK_HI);
    int first = sw.top * sw.cols, last = (sw.top + sw.rows) * sw.cols;
    if (last > sw.n) last = sw.n;
    for (int i = first; i < last; i++) {
        gui_win_t *w = sw.w[i];
        gfx_rect_t t = sw_tile(i);
        if (i == sw.sel) {
            gfx_fill(s, t.x, t.y, t.w, t.h, GUI_C_TASK_HI);
            gfx_frame(s, t.x, t.y, t.w, t.h, SW_HI);
            gfx_frame(s, t.x + 1, t.y + 1, t.w - 2, t.h - 2, SW_HI);
        }
        int tx = t.x + 6;
        if (w->icon16) { gfx_icon(s, t.x + 6, t.y + (SW_TITLE_H - 16) / 2 + 1, w->icon16, 16); tx = t.x + 26; }
        gfx_text(s, tx, t.y + (SW_TITLE_H - font_ui.h) / 2 + 1, &font_ui, w->title, 0xFF, GFX_NONE, t.x + t.w - 6 - tx);
        int bx = t.x + (t.w - SW_THUMB_W) / 2, by = t.y + SW_TITLE_H;
        if (!sw.pictures) continue;
        if (sw.tw[i]) {
            gfx_surf_t th = { sw.thumbs + (size_t)i * SW_THUMB_W * SW_THUMB_H, sw.tw[i], sw.th[i], sw.tw[i] };
            int px = bx + (SW_THUMB_W - sw.tw[i]) / 2, py = by + (SW_THUMB_H - sw.th[i]) / 2;
            gfx_blit(s, px, py, &th, 0, 0, th.w, th.h);
            if (w->minimized) gfx_frame(s, px, py, th.w, th.h, GUI_C_TEXT_DIM);
        } else {
            gfx_fill(s, bx, by, SW_THUMB_W, SW_THUMB_H, GUI_C_FACE);
            if (w->icon16) gfx_icon(s, bx + (SW_THUMB_W - 16) / 2, by + (SW_THUMB_H - 16) / 2, w->icon16, 16);
        }
    }
    if (sw.top > 0)                                         // more above / below: a small mark
        gfx_fill(s, s->w / 2 - 12, 3, 24, 3, SW_HI);
    if ((sw.top + sw.rows) * sw.cols < sw.n)
        gfx_fill(s, s->w / 2 - 12, s->h - 6, 24, 3, SW_HI);
}

static void sw_select(int i) {
    if (sw.n <= 0) return;
    i = ((i % sw.n) + sw.n) % sw.n;                         // (round the ends)
    sw.sel = i;
    int row = i / sw.cols;
    if (row < sw.top) sw.top = row;
    if (row >= sw.top + sw.rows) sw.top = row - sw.rows + 1;
    gui_popup_redraw();
}

static int sw_hit(int x, int y) {
    int first = sw.top * sw.cols, last = (sw.top + sw.rows) * sw.cols;
    if (last > sw.n) last = sw.n;
    for (int i = first; i < last; i++) if (gfx_rect_has(sw_tile(i), x, y)) return i;
    return -1;
}

static void sw_finish(bool go) {
    if (!sw_open) return;
    gui_win_t *w = go && sw.sel >= 0 && sw.sel < sw.n ? sw.w[sw.sel] : NULL;
    gui_popup_close();                                      // (sw_closed: the pictures go)
    if (w && index_of(w) >= 0 && (w->visible || w->minimized)) gui_window_show(w);
}

static void sw_event(const gui_event_t *e, void *ctx) {
    (void)ctx;
    if (e->type == GUI_EV_MOUSE_MOVE) {
        int i = sw_hit(e->x, e->y);
        if (i >= 0 && i != sw.sel) sw_select(i);
    } else if (e->type == GUI_EV_MOUSE_DOWN) {
        int i = sw_hit(e->x, e->y);
        if (i >= 0) { sw.sel = i; sw_finish(true); }
    } else if (e->type == GUI_EV_WHEEL) {
        sw_select(sw.sel + (e->wheel > 0 ? -1 : 1));
    }
}

static void sw_closed(void *ctx) {
    (void)ctx;
    sw_open = false;
    gui_free(sw.thumbs);
    sw.thumbs = NULL;
}

static const gui_popup_ops_t sw_ops = { sw_paint, sw_event, sw_closed };

static void sw_start(bool back) {
    sw.n = 0;
    for (int i = nwins - 1; i >= 0 && sw.n < GUI_MAX_WIN; i--) {     // front to back: the most recently used first
        gui_win_t *w = wins[i];
        if ((w->visible || w->minimized) && !w->owner) sw.w[sw.n++] = w;
    }
    if (sw.n == 0) return;
    sw.cols = sw.n < SW_COLS ? sw.n : SW_COLS;
    int rows = (sw.n + sw.cols - 1) / sw.cols;
    sw.rows = rows < SW_ROWS ? rows : SW_ROWS;
    sw.top = 0;
    sw.sel = sw.n > 1 ? (back ? sw.n - 1 : 1) : 0;
    while (sw.sel / sw.cols >= sw.top + sw.rows) sw.top++;
    int pw = 2 * SW_PAD + sw.cols * SW_TILE_W + (sw.cols - 1) * SW_GAP;
    // With pictures of the windows if there's room for them in shredx's
    // memory; else just their icons and titles (a much smaller panel); else,
    // as a last resort, the next window simply comes to the front
    for (int pass = 0; pass < 2; pass++) {
        sw.pictures = pass == 0;
        sw.tile_h = sw.pictures ? SW_TILE_H : SW_TITLE_H + 6;
        int ph = 2 * SW_PAD + sw.rows * sw.tile_h + (sw.rows - 1) * SW_GAP;
        gfx_rect_t r = gfx_rect((GUI_W - pw) / 2, (GUI_DESK_H - ph) / 2, pw, ph);
        sw.thumbs = sw.pictures ? gui_alloc((uint32_t)sw.n * SW_THUMB_W * SW_THUMB_H) : NULL;
        if (sw.pictures && !sw.thumbs) continue;
        for (int i = 0; i < sw.n; i++) { if (sw.thumbs) sw_thumb(i); else sw.tw[i] = sw.th[i] = 0; }
        if (gui_popup_open(NULL, r, &sw_ops, NULL)) { sw_open = true; return; }
        gui_free(sw.thumbs);
        sw.thumbs = NULL;
    }
    if (sw.n > 1) gui_window_show(sw.w[back ? sw.n - 1 : 1]);
}

// Keys while the switcher is up: true if it took the key
static bool sw_key(uint8_t key, uint8_t mods) {
    if (!sw_open) return false;
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    switch (key) {
        case HID_KEY_TAB:          sw_select(sw.sel + (shift ? -1 : 1)); break;
        case HID_KEY_ARROW_RIGHT:  sw_select(sw.sel + 1); break;
        case HID_KEY_ARROW_LEFT:   sw_select(sw.sel - 1); break;
        case HID_KEY_ARROW_DOWN:   if (sw.sel + sw.cols < sw.n) sw_select(sw.sel + sw.cols); break;
        case HID_KEY_ARROW_UP:     if (sw.sel - sw.cols >= 0) sw_select(sw.sel - sw.cols); break;
        case HID_KEY_ENTER: case HID_KEY_SPACE: sw_finish(true); break;
        case HID_KEY_ESCAPE:       sw_finish(false); break;
        default: break;                                     // (anything else waits for Alt to go)
    }
    return true;
}

// From the GUI's loop: Alt let go switches to the one picked
static void sw_task(void) {
    if (sw_open && !(keyboard_modifiers() & SW_ALT)) sw_finish(true);
}

static void handle_keys(void) {
    uint8_t key, mods;
    while (keyboard_gui_key(&key, &mods)) {
        console_touch(CONSOLE_LOCAL);
        bool alt = mods & (KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT);
        bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
        if (key == HID_KEY_GUI_LEFT || (ctrl && key == HID_KEY_ESCAPE)) { gui_popup_close(); menu_show(!menu_open); continue; }
        if (sw_key(key, mods)) continue;                        // the Alt+Tab switcher is up
        if (alt && key == HID_KEY_TAB) {
            bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
            menu_show(false);
            sw_start(shift);
            continue;
        }
        if (alt && key == HID_KEY_F4) { gui_win_t *t = top_window(); if (t) try_close(t); continue; }
        if (key == HID_KEY_F1 && !mods) {                       // Help, at the page for the window in front
            gui_win_t *t = top_window();
            while (t && t->owner) t = t->owner;
            gui_popup_close();
            menu_show(false);
            gui_help_open(t ? t->kind : NULL);
            continue;
        }
        if (key == HID_KEY_PRINT_SCREEN) {                      // the screen (Alt: the active window) to a PNG
            gui_win_t *t = alt ? top_window() : NULL;
            char saved[128], msg[180];
            const char *err = t ? screenshot_save_area(t->r.x, t->r.y, t->r.w, t->r.h, saved, sizeof saved)
                                : screenshot_save(NULL, saved, sizeof saved);
            if (err) snprintf(msg, sizeof msg, "Not saved: %s", err);
            else snprintf(msg, sizeof msg, "Saved as %s", saved);
            gui_message("Screenshot", msg);
            continue;
        }
        if (pop.open) {                                         // a menu has the keys
            gui_event_t e = { .type = GUI_EV_KEY, .key = key, .mods = mods };
            pop.ops->event(&e, pop.ctx);
            continue;
        }
        if (menu_open) {                                        // the start menu has the keys (typing searches)
            if (!search_key(key, mods)) menu_key(key);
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
// Lock screen
// ---------------------------------------------------------------------------

#define LOCK_BG     VIDEO_RGB(36, 36, 85)
#define LOCK_BOX_W  300

static void lock_paint(void) {
    gfx_fill(&screen, 0, 0, GUI_W, GUI_H, LOCK_BG);
    char t[64];
    snprintf(t, sizeof t, "shred OS %s", CURRENT_BUILD_VERSION);
    int y = 150;
    gfx_text(&screen, (GUI_W - gfx_text_width(&font_ui_bold, t)) / 2, y, &font_ui_bold, t, 0xFF, -1, GUI_W);
    rtc_datetime_t now;
    if (rtc_get(&now)) {
        snprintf(t, sizeof t, "%d:%02d %s", now.hour % 12 ? now.hour % 12 : 12, now.minute, now.hour < 12 ? "AM" : "PM");
        gfx_text(&screen, (GUI_W - gfx_text_width(&font_ui, t)) / 2, y + 22, &font_ui, t, GUI_C_SELECT, -1, GUI_W);
    }
    const char *l1 = "Locked. Type the console password and press Enter.";
    gfx_text(&screen, (GUI_W - gfx_text_width(&font_ui, l1)) / 2, y + 58, &font_ui, l1, 0xFF, -1, GUI_W);
    int bx = (GUI_W - LOCK_BOX_W) / 2, by = y + 84;
    gfx_fill(&screen, bx, by, LOCK_BOX_W, 24, GUI_C_WINDOW);
    gfx_frame(&screen, bx, by, LOCK_BOX_W, 24, GUI_C_ACCENT);
    int x = bx + 8;
    for (int i = 0; i < lock_len && x < bx + LOCK_BOX_W - 12; i++, x += 9)      // dots, one per character
        gfx_fill(&screen, x, by + 9, 6, 6, GUI_C_TEXT);
    gfx_vline(&screen, x, by + 5, 14, GUI_C_TEXT);                              // the cursor
    if (!time_reached(lock_wait_until)) {
        int sec = (int)((absolute_time_diff_us(get_absolute_time(), lock_wait_until) + 999999) / 1000000);
        snprintf(lock_msg, sizeof lock_msg, "Too many wrong passwords: try again in %d s.", sec);
    } else if (strncmp(lock_msg, "Too many", 8) == 0) lock_msg[0] = '\0';
    if (lock_msg[0])
        gfx_text(&screen, (GUI_W - gfx_text_width(&font_ui, lock_msg)) / 2, by + 36, &font_ui, lock_msg,
                 VIDEO_RGB(255, 219, 85), -1, GUI_W);
    uint8_t rip[4];
    if (remote_holder(rip) && !lock_notice[0]) {                                // (a lock that came later)
        snprintf(lock_notice, sizeof lock_notice, "Remote control: this screen is in use from %u.%u.%u.%u",
                 rip[0], rip[1], rip[2], rip[3]);
    }
    if (lock_notice[0])
        gfx_text(&screen, (GUI_W - gfx_text_width(&font_ui, lock_notice)) / 2, by + 62, &font_ui, lock_notice,
                 VIDEO_RGB(255, 182, 85), -1, GUI_W);
    lock_paint_at = make_timeout_time_ms(1000);                                 // the clock, the countdown
}

static void lock_clear(void) {
    memset(lock_pw, 0, sizeof lock_pw);
    lock_len = 0;
}

static void lock_begin(void) {
    lock_view = true;
    lock_clear();
    lock_msg[0] = '\0';
    lock_notice[0] = '\0';                             // (only what happens while it's locked)
    lock_wait_until = get_absolute_time();
    gui_popup_close();
    menu_show(false);
    drag = DRAG_NONE;
    drag_win = NULL;
    lock_paint();
}

// console_alert(): shown on the lock screen if shredx's is up (plain text,
// one line: colors and line ends dropped). The newest replaces the last.
void gui_lock_notice(const char *text) {
    if (!running || !lock_view) return;
    int k = 0;
    for (const char *p = text; *p && k < (int)sizeof lock_notice - 1; p++) {
        if (*p == '\x1b') { while (*p && *p != 'm') p++; if (!*p) break; continue; }
        if (*p == '\r' || *p == '\n') continue;
        lock_notice[k++] = *p;
    }
    lock_notice[k] = '\0';
    lock_paint_at = get_absolute_time();                // (painted on the next turn)
}

static void lock_end(void) {
    lock_view = false;
    lock_clear();
    take_input_reset();
    mark_all();                                         // the desktop back
}

static void lock_keys(void) {
    uint8_t key, mods;
    shred_mouse_t ev;
    while (mouse_event(&ev)) {}                         // the pointer does nothing here
    while (keyboard_gui_key(&key, &mods)) {
        char c = keyboard_char(key, mods);
        bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
        if (key == HID_KEY_ENTER || key == HID_KEY_KEYPAD_ENTER) {
            if (!lock_len) continue;
            lock_pw[lock_len] = '\0';
            int wait_s = 0, r = login_try(CONSOLE_LOCAL, lock_pw, &wait_s);
            lock_clear();
            if (r == LOGIN_OK) { console_unlock(CONSOLE_LOCAL); lock_end(); return; }
            if (r == LOGIN_WAIT) lock_wait_until = make_timeout_time_ms((uint32_t)wait_s * 1000u);
            else snprintf(lock_msg, sizeof lock_msg, "Wrong password.");
        } else if (key == HID_KEY_BACKSPACE) {
            if (lock_len) lock_pw[--lock_len] = '\0';
        } else if (key == HID_KEY_ESCAPE || (ctrl && (key == HID_KEY_U || key == HID_KEY_C))) {
            lock_clear();
        } else if (c >= 0x20 && c < 0x7F && !ctrl && lock_len < PWSTORE_PASSWORD_MAX) {
            lock_pw[lock_len++] = c;
            lock_msg[0] = '\0';
        } else continue;
        lock_paint();
    }
}

// ---------------------------------------------------------------------------
// Start, stop, task
// ---------------------------------------------------------------------------

bool gui_running(void) { return running; }
void gui_taskbar_redraw(void) { taskbar_stale = true; }

static void take_input_reset(void) {
    shred_mouse_t ev;
    while (mouse_event(&ev)) {}
    mbuttons = 0;
    drag = DRAG_NONE;
    drag_win = NULL;
}

static void take_input(void) {
    keyboard_set_gui(true);
    mouse_range(GUI_W, GUI_H);
    mouse_move_to(mx, my);
    take_input_reset();
}

static bool gui_start(void) {
    if (running) { printf("shredx is already running ('shredx off' ends it)\n"); return false; }
    if (!video_running() || !video_fb() || VIDEO_WIDTH != GUI_W || VIDEO_HEIGHT != GUI_H) {
        printf(ANSI_RED "shredx: needs the 640x480 HDMI picture" ANSI_RESET "\n");
        return false;
    }
    if (psramctl_size() < 8u * 1024 * 1024) {
        printf(ANSI_RED "shredx: needs the 8 MB PSRAM" ANSI_RESET "\n");
        return false;
    }
    if (vterm_paused()) { printf(ANSI_RED "shredx: the screen is in use" ANSI_RESET "\n"); return false; }
    ppool_free_owner(PP_GUI);       // (anything left from before)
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
    clip_ver++;
    icon_sel = -1;
    hover_win = NULL;
    running = true;
    suspended = false;
    lock_view = false;
    shortcuts = NULL;                                       // (the PSRAM above went back to the pool)
    desk_load();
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
    pos_save();
    running = false;
    ppool_free_owner(PP_GUI);                               // its PSRAM back to the pool (programs keep theirs)
    keyboard_set_gui(false);
    mouse_program_start();                                  // the pointer back to its defaults
    vterm_set_target(NULL, 0, NULL);                        // redraws the console on the screen
}

// shredx runs on a stack of its own: core 0's is only 4 KB, too little for
// decoding pictures and the like. 'shredx' and 'shredx off' are carried out
// here too (they only ask), so that's the only stack it ever uses.
#define GUI_STACK   (16 * 1024)
static uint8_t *gui_stack;
static bool in_gui, start_req, stop_req;

bool gui_inside(void) { return in_gui; }      // shredx's own code is running (app.c: no program switches then)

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
    alloc_for = NULL;
    if (start_req) { start_req = false; gui_start(); }
    if (stop_req) { stop_req = false; gui_stop(); }
    if (close_all == 1 && running) close_all_windows();
    if (!running) return;
    if (wpos_dirty && time_reached(wpos_save_at)) pos_save();   // a window moved a while ago
    for (int i = 0; i < nwins; i++) {                       // a remembered size, once the app has set its window up
        gui_win_t *w = wins[i];
        if (!w->want_w || !w->paint) continue;
        int nw = w->want_w, nh = w->want_h;
        w->want_w = w->want_h = 0;
        int minw = w->min_w + 2 * GUI_BORDER, minh = w->min_h + 2 * GUI_BORDER + GUI_TITLE_H;
        if (nw < minw) nw = minw;
        if (nh < minh) nh = minh;
        if (nw > GUI_W) nw = GUI_W;
        if (nh > GUI_DESK_H) nh = GUI_DESK_H;
        gfx_rect_t r = gfx_rect(w->r.x, w->r.y, nw, nh);
        if (r.x + r.w > GUI_W) r.x = GUI_W - r.w;
        if (r.y + r.h > GUI_DESK_H) r.y = GUI_DESK_H - r.h;
        mark(w->r);
        set_rect(w, r);
        mark(w->r);
    }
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
    bool locked = console_is_locked(CONSOLE_LOCAL);
    if (locked && !lock_view) lock_begin();
    else if (!locked && lock_view) lock_end();     // (unlocked some other way)
    if (lock_view) {                                // only the password; the windows keep running unseen
        lock_keys();
        if (lock_view) {
            if (time_reached(tick_at)) {
                tick_at = make_timeout_time_ms(TICK_MS);
                for (int i = 0; i < nwins; i++) if (wins[i]->ticks) send_simple(wins[i], GUI_EV_TICK);
            }
            if (time_reached(lock_paint_at)) lock_paint();
            ndirty = 0;                             // nothing of the desktop is drawn
            return;
        }
    }
    handle_mouse();
    if (!running) return;
    handle_keys();
    if (!running) return;
    sw_task();
    gui_term_task();
    search_task();
    if (time_reached(tick_at)) {
        tick_at = make_timeout_time_ms(TICK_MS);
        for (int i = 0; i < nwins; i++) if (wins[i]->ticks) send_simple(wins[i], GUI_EV_TICK);
    }
    if (time_reached(clock_at)) {
        clock_at = make_timeout_time_ms(1000);
        rtc_datetime_t t;
        if (rtc_get(&t) && t.minute != last_minute) taskbar_stale = true;
        if (remote_active() != remote_shown) taskbar_stale = true;
        static uint8_t remote_ip[4];                        // who has control: a note when that changes
        uint8_t ip[4];
        if (remote_holder(ip)) {
            if (memcmp(ip, remote_ip, 4) != 0) {
                memcpy(remote_ip, ip, 4);
                char text[200];
                snprintf(text, sizeof text, "%u.%u.%u.%u has taken control of this screen's\n"
                         "keyboard and mouse from the web page.\n\n"
                         "'web remote end' at the prompt cuts it off.", ip[0], ip[1], ip[2], ip[3]);
                gui_message("Remote control", text);
            }
        } else memset(remote_ip, 0, sizeof remote_ip);
        gui_tray_tick();
        gui_settings_trial_task();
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
