// shredx widgets. See gui_widgets.h.

#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "gui_widgets.h"
#include "keyboard.h"

#define ROW_H       18
#define HEAD_H      20
#define C_LINE      VIDEO_RGB(146, 146, 170)

static bool ctrl_of(uint8_t m) { return m & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL); }
static bool shift_of(uint8_t m) { return m & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT); }

void gw_form_init(gw_form_t *f, gui_win_t *win) {
    memset(f, 0, sizeof *f);
    f->win = win;
    f->bg = GUI_C_FACE;
}

gw_t *gw_add(gw_form_t *f, int type, int x, int y, int w, int h, const char *text) {
    if (f->n >= GW_MAX) return NULL;
    gw_t *g = gui_alloc(sizeof *g);
    if (!g) return NULL;
    memset(g, 0, sizeof *g);
    g->type = type;
    g->r = gfx_rect(x, y, w, h);
    g->form = f;
    g->visible = g->enabled = true;
    g->menu_open = -1;
    if (text) gw_set_text(g, text);
    f->g[f->n++] = g;
    if (!f->focus && (type == GW_TEXT || type == GW_LIST)) f->focus = g;
    return g;
}

static bool focusable(const gw_t *g) {
    return g->visible && g->enabled && (g->type == GW_TEXT || g->type == GW_LIST || g->type == GW_BUTTON);
}

// ---------------------------------------------------------------------------
// Scroll bar
// ---------------------------------------------------------------------------

static void thumb_of(int h, int total, int shown, int top, int *ty, int *th) {
    int track = h - 2 * GW_SCROLL_W;
    if (total <= shown || track <= 8) { *ty = GW_SCROLL_W; *th = track; return; }
    *th = track * shown / total;
    if (*th < 12) *th = 12;
    int range = total - shown;
    *ty = GW_SCROLL_W + (track - *th) * top / range;
}

static void arrow(gfx_surf_t *s, int cx, int cy, bool up, uint8_t c) {
    for (int i = 0; i < 4; i++) gfx_hline(s, cx - i, up ? cy - 2 + i : cy + 1 - i, 2 * i + 1, c);
}

void gw_vscroll_paint(gfx_surf_t *s, int x, int y, int h, int total, int shown, int top) {
    gfx_fill(s, x, y, GW_SCROLL_W, h, GUI_C_FACE);
    gfx_vline(s, x, y, h, C_LINE);
    uint8_t ac = total > shown ? GUI_C_TEXT : C_LINE;
    arrow(s, x + GW_SCROLL_W / 2, y + GW_SCROLL_W / 2, true, ac);
    arrow(s, x + GW_SCROLL_W / 2, y + h - GW_SCROLL_W / 2 - 1, false, ac);
    if (total <= shown) return;
    int ty, th;
    thumb_of(h, total, shown, top, &ty, &th);
    gfx_fill(s, x + 3, y + ty, GW_SCROLL_W - 5, th, VIDEO_RGB(109, 109, 170));
}

int gw_vscroll_hit(int y, int h, int total, int shown, int top, int *thumb_off) {
    if (y < GW_SCROLL_W) return -1;
    if (y >= h - GW_SCROLL_W) return 1;
    int ty, th;
    thumb_of(h, total, shown, top, &ty, &th);
    if (y < ty) return -2;
    if (y >= ty + th) return 2;
    *thumb_off = y - ty;
    return 0;
}

int gw_vscroll_drag(int y, int h, int total, int shown, int thumb_off) {
    int ty, th;
    thumb_of(h, total, shown, 0, &ty, &th);
    int track = h - 2 * GW_SCROLL_W - th;
    if (track <= 0 || total <= shown) return 0;
    int pos = y - thumb_off - GW_SCROLL_W;
    int top = (pos * (total - shown) + track / 2) / track;
    if (top < 0) top = 0;
    if (top > total - shown) top = total - shown;
    return top;
}

static void arrow_lr(gfx_surf_t *s, int cx, int cy, bool left, uint8_t c) {
    for (int i = 0; i < 4; i++) gfx_vline(s, left ? cx - 2 + i : cx + 1 - i, cy - i, 2 * i + 1, c);
}

void gw_hscroll_paint(gfx_surf_t *s, int x, int y, int w, int total, int shown, int left) {
    gfx_fill(s, x, y, w, GW_SCROLL_W, GUI_C_FACE);
    gfx_hline(s, x, y, w, C_LINE);
    uint8_t ac = total > shown ? GUI_C_TEXT : C_LINE;
    arrow_lr(s, x + GW_SCROLL_W / 2, y + GW_SCROLL_W / 2, true, ac);
    arrow_lr(s, x + w - GW_SCROLL_W / 2 - 1, y + GW_SCROLL_W / 2, false, ac);
    if (total <= shown) return;
    int tx, tw;
    thumb_of(w, total, shown, left, &tx, &tw);
    gfx_fill(s, x + tx, y + 3, tw, GW_SCROLL_W - 5, VIDEO_RGB(109, 109, 170));
}

int gw_hscroll_hit(int x, int w, int total, int shown, int left, int *thumb_off) {
    return gw_vscroll_hit(x, w, total, shown, left, thumb_off);
}

int gw_hscroll_drag(int x, int w, int total, int shown, int thumb_off) {
    return gw_vscroll_drag(x, w, total, shown, thumb_off);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------

static gfx_surf_t area(gw_t *g) { return gfx_sub(&g->form->win->client, g->r.x, g->r.y, g->r.w, g->r.h); }

static void paint_check(gw_t *g) {
    gfx_surf_t s = area(g);
    bool hot = g->form->hot == g, focus = g->form->focus == g;
    gfx_fill(&s, 0, 0, s.w, s.h, g->form->bg);
    int b = 13, y = (s.h - b) / 2;
    gfx_fill(&s, 0, y, b, b, g->enabled ? 0xFF : GUI_C_FACE);
    gfx_frame(&s, 0, y, b, b, hot && g->enabled ? GUI_C_ACCENT : C_LINE);
    if (g->checked) {                                       // a tick
        uint8_t c = g->enabled ? GUI_C_ACCENT : C_LINE;
        for (int i = 0; i < 3; i++) { gfx_vline(&s, 3 + i, y + 5 + i, 3, c); }
        for (int i = 0; i < 5; i++) { gfx_vline(&s, 6 + i, y + 6 - i, 3, c); }
    }
    uint8_t fg = g->enabled ? GUI_C_TEXT : GUI_C_TEXT_DIM;
    gfx_text(&s, b + 6, (s.h - font_ui.h) / 2, &font_ui, g->text, fg, GFX_NONE, s.w - b - 6);
    if (focus) gfx_hline(&s, b + 6, (s.h + font_ui.h) / 2, gfx_text_width(&font_ui, g->text), GUI_C_ACCENT);
}

static void paint_button(gw_t *g) {
    if (g->checkbox) { paint_check(g); return; }
    gfx_surf_t s = area(g);
    bool hot = g->form->hot == g, down = g->form->capture == g && hot, focus = g->form->focus == g;
    uint8_t face = g->primary ? (down ? GUI_C_ACCENT : hot ? GUI_C_ACCENT_HI : GUI_C_ACCENT)
                              : (down ? GUI_C_SELECT : hot ? VIDEO_RGB(182, 219, 255) : (g->flat ? g->form->bg : 0xFF));
    gfx_fill(&s, 0, 0, s.w, s.h, face);
    if (!g->flat || hot) gfx_frame(&s, 0, 0, s.w, s.h, g->primary ? GUI_C_ACCENT : C_LINE);
    if (focus && !g->primary) gfx_frame(&s, 1, 1, s.w - 2, s.h - 2, GUI_C_ACCENT);
    uint8_t fg = !g->enabled ? C_LINE : g->primary ? 0xFF : GUI_C_TEXT;
    int tw = gfx_text_width(&font_ui, g->text) + (g->icon16 ? (g->text[0] ? 20 : 16) : 0);
    int x = (s.w - tw) / 2;
    if (g->icon16) { gfx_icon(&s, x, (s.h - 16) / 2, g->icon16, 16); x += 20; }
    gfx_text(&s, x, (s.h - font_ui.h) / 2, &font_ui, g->text, fg, GFX_NONE, s.w - 4);
}

static void paint_label(gw_t *g) {
    gfx_surf_t s = area(g);
    gfx_fill(&s, 0, 0, s.w, s.h, g->form->bg);
    gfx_text(&s, 0, (s.h - font_ui.h) / 2, &font_ui, g->text, g->enabled ? GUI_C_TEXT : GUI_C_TEXT_DIM, GFX_NONE, s.w);
}

static int text_x(gw_t *g, int pos) {                       // pixels from the start to position pos
    int x = 0;
    for (int i = 0; i < pos && i < g->len; i++) x += gfx_char_width(&font_ui, g->password ? '*' : g->text[i]);
    return x;
}

static void paint_text(gw_t *g) {
    gfx_surf_t s = area(g);
    bool focus = g->form->focus == g;
    gfx_fill(&s, 0, 0, s.w, s.h, g->enabled ? 0xFF : GUI_C_FACE);        // greyed when it can't be used
    gfx_frame(&s, 0, 0, s.w, s.h, focus ? GUI_C_ACCENT : C_LINE);
    gfx_surf_t in = gfx_sub(&s, 4, 2, s.w - 8, s.h - 4);
    int cx = text_x(g, g->cur);                             // keep the cursor in view
    if (cx - g->scroll > in.w - 2) g->scroll = cx - in.w + 2;
    if (cx < g->scroll) g->scroll = cx;
    if (text_x(g, g->len) <= in.w - 2 || g->scroll < 0) g->scroll = 0;     // it all fits
    int a = g->anchor < g->cur ? g->anchor : g->cur, b = g->anchor < g->cur ? g->cur : g->anchor;
    int ty = (in.h - font_ui.h) / 2;
    if (focus && a != b) gfx_fill(&in, text_x(g, a) - g->scroll, ty, text_x(g, b) - text_x(g, a), font_ui.h, GUI_C_SELECT);
    int x = -g->scroll;
    for (int i = 0; i < g->len; i++) {
        char c = g->password ? '*' : g->text[i];
        char one[2] = { c, 0 };
        x += gfx_text(&in, x, ty, &font_ui, one, g->enabled ? GUI_C_TEXT : GUI_C_TEXT_DIM, GFX_NONE, 0);
    }
    if (focus) gfx_vline(&in, cx - g->scroll, ty, font_ui.h, GUI_C_TEXT);
}

int gw_list_visible_rows(gw_t *g) {
    int head = g->ncols > 1 ? HEAD_H : 0;
    return (g->r.h - 2 - head) / ROW_H;
}

static void paint_list(gw_t *g) {
    gfx_surf_t s = area(g);
    bool focus = g->form->focus == g;
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    gfx_frame(&s, 0, 0, s.w, s.h, C_LINE);
    int head = g->ncols > 1 ? HEAD_H : 0;
    int vis = gw_list_visible_rows(g);
    bool bar = g->rows > vis;
    int inner_w = s.w - 2 - (bar ? GW_SCROLL_W : 0);
    gfx_surf_t in = gfx_sub(&s, 1, 1, inner_w, s.h - 2);
    // Column x positions
    int cx[5], x = 0;
    for (int c = 0; c < g->ncols; c++) {
        cx[c] = x;
        x += (c == g->ncols - 1) ? 0 : g->cols[c].width;
    }
    cx[g->ncols] = inner_w;
    int last_w = inner_w - cx[g->ncols - 1];
    if (head) {
        gfx_fill(&in, 0, 0, in.w, head, GUI_C_FACE);
        gfx_hline(&in, 0, head - 1, in.w, C_LINE);
        for (int c = 0; c < g->ncols; c++) {
            int w = c == g->ncols - 1 ? last_w : g->cols[c].width;
            if (c) gfx_vline(&in, cx[c] - 1, 2, head - 4, C_LINE);
            const char *t = g->cols[c].title;
            int tx = g->cols[c].right ? cx[c] + w - 6 - gfx_text_width(&font_ui, t) : cx[c] + 6;
            gfx_text(&in, tx, (head - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT_DIM, GFX_NONE, w - 8);
        }
    }
    for (int i = 0; i < vis && g->top + i < g->rows; i++) {
        int row = g->top + i, y = head + i * ROW_H;
        bool sel = g->sel && g->sel[row];
        if (sel) gfx_fill(&in, 0, y, in.w, ROW_H, focus ? GUI_C_SELECT : VIDEO_RGB(219, 219, 255));
        if (focus && row == g->focus_row) gfx_frame(&in, 0, y, in.w, ROW_H, GUI_C_ACCENT);
        for (int c = 0; c < g->ncols; c++) {
            const uint8_t *icon = NULL;
            const char *t = g->cell(g, row, c, &icon);
            int w = c == g->ncols - 1 ? last_w : g->cols[c].width;
            int tx = cx[c] + 6;
            if (icon) { gfx_icon(&in, tx - 2, y + (ROW_H - 16) / 2, icon, 16); tx += 18; }
            if (!t) continue;
            if (g->cols[c].right) tx = cx[c] + w - 6 - gfx_text_width(&font_ui, t);
            gfx_text(&in, tx, y + (ROW_H - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT, GFX_NONE, cx[c] + w - tx - 6);
        }
    }
    if (bar) {
        gfx_surf_t sb = gfx_sub(&s, s.w - 1 - GW_SCROLL_W, 1 + head, GW_SCROLL_W, s.h - 2 - head);
        gw_vscroll_paint(&sb, 0, 0, sb.h, g->rows, vis, g->top);
    }
}

static int menubar_x(gw_t *g, int i) {
    int x = 4;
    for (int k = 0; k < i; k++) x += gfx_text_width(&font_ui, g->menus[k]) + 16;
    return x;
}

// Open menu i of a menu bar under its title; from the keyboard, the first
// item is highlighted and Left / Right move along the bar
static gw_t *kbd_bar;
static int kbd_index;

static void bar_side(int dir);

static void bar_open(gw_t *g, int i, bool by_key) {
    g->menu_open = i;
    gw_redraw(g);
    int sx, sy;
    gui_client_to_screen(g->form->win, g->r.x + menubar_x(g, i), g->r.y + g->r.h, &sx, &sy);
    if (g->on_menubar) g->on_menubar(g, i, sx, sy);
    if (by_key) { kbd_bar = g; kbd_index = i; gui_menu_keyboard(bar_side); }
}

static void bar_side(int dir) {
    gw_t *g = kbd_bar;
    if (!g || g->nmenus < 1) return;
    bar_open(g, (kbd_index + dir + g->nmenus) % g->nmenus, true);
}

// Alt + a menu's first letter opens it (Alt+F: File)
bool gw_menubar_key(gw_form_t *f, uint8_t key, uint8_t mods) {
    if (!(mods & 0x44) || key < HID_KEY_A || key > HID_KEY_Z) return false;
    char c = (char)('a' + key - HID_KEY_A);
    for (int k = 0; k < f->n; k++) {
        gw_t *g = f->g[k];
        if (g->type != GW_MENUBAR || !g->visible) continue;
        for (int i = 0; i < g->nmenus; i++)
            if (tolower((unsigned char)g->menus[i][0]) == c) { bar_open(g, i, true); return true; }
    }
    return false;
}

static void paint_menubar(gw_t *g) {
    gfx_surf_t s = area(g);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    gfx_hline(&s, 0, s.h - 1, s.w, GUI_C_FACE);
    for (int i = 0; i < g->nmenus; i++) {
        int x = menubar_x(g, i), w = gfx_text_width(&font_ui, g->menus[i]) + 16;
        if (i == g->menu_open) gfx_fill(&s, x, 1, w, s.h - 3, GUI_C_SELECT);
        int ty = (s.h - font_ui.h) / 2;
        gfx_text(&s, x + 8, ty, &font_ui, g->menus[i], GUI_C_TEXT, GFX_NONE, 0);
        // The first letter underlined: Alt + it opens the menu
        gfx_hline(&s, x + 8, ty + font_ui.baseline + 1, gfx_char_width(&font_ui, g->menus[i][0]) - 1, GUI_C_TEXT);
    }
}

static void paint_one(gw_t *g) {
    if (!g->visible) return;
    switch (g->type) {
        case GW_BUTTON:  paint_button(g); break;
        case GW_LABEL:   paint_label(g); break;
        case GW_TEXT:    paint_text(g); break;
        case GW_LIST:    paint_list(g); break;
        case GW_MENUBAR: paint_menubar(g); break;
    }
}

void gw_form_paint(gw_form_t *f) {
    for (int i = 0; i < f->n; i++) paint_one(f->g[i]);
}

void gw_redraw(gw_t *g) {
    if (!g || !g->visible) return;
    paint_one(g);
    gui_dirty(g->form->win, g->r);
}

void gw_focus(gw_t *g) {
    gw_form_t *f = g->form;
    if (f->focus == g) return;
    gw_t *old = f->focus;
    f->focus = g;
    if (g->type == GW_TEXT) { g->anchor = 0; g->cur = g->len; }     // all selected, as when tabbing in
    gw_redraw(old);
    gw_redraw(g);
}

void gw_set_text(gw_t *g, const char *text) {
    strncpy(g->text, text, GW_TEXT_MAX - 1);
    g->text[GW_TEXT_MAX - 1] = '\0';
    g->len = (int)strlen(g->text);
    g->cur = g->anchor = g->len;
    g->scroll = 0;
}

// ---------------------------------------------------------------------------
// Text box editing
// ---------------------------------------------------------------------------

static void text_delete_sel(gw_t *g) {
    int a = g->anchor < g->cur ? g->anchor : g->cur, b = g->anchor < g->cur ? g->cur : g->anchor;
    if (a == b) return;
    memmove(g->text + a, g->text + b, (size_t)(g->len - b + 1));
    g->len -= b - a;
    g->cur = g->anchor = a;
}

static void text_insert(gw_t *g, const char *t, int n) {
    text_delete_sel(g);
    if (g->len + n > GW_TEXT_MAX - 1) n = GW_TEXT_MAX - 1 - g->len;
    if (n <= 0) return;
    memmove(g->text + g->cur + n, g->text + g->cur, (size_t)(g->len - g->cur + 1));
    memcpy(g->text + g->cur, t, (size_t)n);
    g->len += n;
    g->cur += n;
    g->anchor = g->cur;
}

static int text_pos_at(gw_t *g, int x) {                    // the position nearest pixel x (in the box)
    x += g->scroll - 4;
    int px = 0;
    for (int i = 0; i < g->len; i++) {
        int w = gfx_char_width(&font_ui, g->password ? '*' : g->text[i]);
        if (x < px + w / 2) return i;
        px += w;
    }
    return g->len;
}

static bool text_key(gw_t *g, uint8_t key, uint8_t mods) {
    bool shift = shift_of(mods), ctrl = ctrl_of(mods), changed = false;
    int a = g->anchor < g->cur ? g->anchor : g->cur, b = g->anchor < g->cur ? g->cur : g->anchor;
    switch (key) {
        case HID_KEY_ARROW_LEFT:  if (g->cur > 0) g->cur--; if (!shift) g->anchor = g->cur; break;
        case HID_KEY_ARROW_RIGHT: if (g->cur < g->len) g->cur++; if (!shift) g->anchor = g->cur; break;
        case HID_KEY_HOME:        g->cur = 0; if (!shift) g->anchor = 0; break;
        case HID_KEY_END:         g->cur = g->len; if (!shift) g->anchor = g->len; break;
        case HID_KEY_BACKSPACE:
            if (a == b && g->cur > 0) g->anchor = g->cur - 1;
            text_delete_sel(g); changed = true; break;
        case HID_KEY_DELETE:
            if (a == b && g->cur < g->len) g->anchor = g->cur + 1;
            text_delete_sel(g); changed = true; break;
        default:
            if (ctrl && key == HID_KEY_A) { g->anchor = 0; g->cur = g->len; break; }
            if (ctrl && (key == HID_KEY_C || key == HID_KEY_X)) {
                if (a != b && !g->password) gui_clip_set(g->text + a, b - a);
                if (key == HID_KEY_X) { text_delete_sel(g); changed = true; }
                break;
            }
            if (ctrl && key == HID_KEY_V) {
                int n;
                const char *c = gui_clip_get(&n);
                if (!c) break;
                char line[GW_TEXT_MAX];
                int k = 0;
                for (int i = 0; i < n && k < GW_TEXT_MAX - 1; i++) if (c[i] >= 32 && c[i] < 127) line[k++] = c[i];
                text_insert(g, line, k);
                changed = true;
                break;
            }
            {
                char ch = gui_key_char(key, mods);
                if (!ch) return false;
                text_insert(g, &ch, 1);
                changed = true;
            }
    }
    gw_redraw(g);
    if (changed && g->on_change) g->on_change(g);
    return true;
}

// ---------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------

bool gw_list_setup(gw_t *g, int rows_max) {
    g->sel = gui_alloc((uint32_t)rows_max);
    if (!g->sel) return false;
    g->rows_max = rows_max;
    memset(g->sel, 0, (size_t)rows_max);
    return true;
}

void gw_list_set_rows(gw_t *g, int rows) {
    if (rows > g->rows_max) rows = g->rows_max;
    g->rows = rows;
    if (g->sel) memset(g->sel, 0, (size_t)g->rows_max);
    if (g->focus_row >= rows) g->focus_row = rows ? rows - 1 : 0;
    int vis = gw_list_visible_rows(g);
    if (g->top > rows - vis) g->top = rows - vis;
    if (g->top < 0) g->top = 0;
}

int gw_list_count_selected(gw_t *g) {
    int n = 0;
    for (int i = 0; i < g->rows; i++) n += g->sel[i] ? 1 : 0;
    return n;
}

int gw_list_selected(gw_t *g) {
    if (g->focus_row < g->rows && g->sel[g->focus_row]) return g->focus_row;
    for (int i = 0; i < g->rows; i++) if (g->sel[i]) return i;
    return -1;
}

void gw_list_show(gw_t *g, int row) {
    int vis = gw_list_visible_rows(g);
    if (row < g->top) g->top = row;
    if (row >= g->top + vis) g->top = row - vis + 1;
    if (g->top < 0) g->top = 0;
}

void gw_list_select(gw_t *g, int row, bool only) {
    if (only) memset(g->sel, 0, (size_t)g->rows_max);
    if (row >= 0 && row < g->rows) { g->sel[row] = 1; g->focus_row = row; gw_list_show(g, row); }
}

static void list_changed(gw_t *g) {
    gw_redraw(g);
    if (g->on_change) g->on_change(g);
}

static void list_scroll(gw_t *g, int by) {
    int vis = gw_list_visible_rows(g);
    g->top += by;
    if (g->top > g->rows - vis) g->top = g->rows - vis;
    if (g->top < 0) g->top = 0;
    gw_redraw(g);
}

static int list_anchor;

static void list_click_row(gw_t *g, int row, uint8_t mods) {
    if (g->multi && ctrl_of(mods)) {
        g->sel[row] ^= 1;
        g->focus_row = row;
        list_anchor = row;
    } else if (g->multi && shift_of(mods)) {
        memset(g->sel, 0, (size_t)g->rows_max);
        int a = list_anchor < row ? list_anchor : row, b = list_anchor < row ? row : list_anchor;
        for (int i = a; i <= b && i < g->rows; i++) g->sel[i] = 1;
        g->focus_row = row;
    } else {
        gw_list_select(g, row, true);
        list_anchor = row;
    }
}

static bool list_key(gw_t *g, uint8_t key, uint8_t mods) {
    int vis = gw_list_visible_rows(g), row = g->focus_row;
    switch (key) {
        case HID_KEY_ARROW_UP:   row--; break;
        case HID_KEY_ARROW_DOWN: row++; break;
        case HID_KEY_PAGE_UP:    row -= vis - 1; break;
        case HID_KEY_PAGE_DOWN:  row += vis - 1; break;
        case HID_KEY_HOME:       row = 0; break;
        case HID_KEY_END:        row = g->rows - 1; break;
        case HID_KEY_ENTER: case HID_KEY_KEYPAD_ENTER:
            if (g->on_click && gw_list_selected(g) >= 0) g->on_click(g);
            return true;
        default:
            if (ctrl_of(mods) && key == HID_KEY_A && g->multi) {
                for (int i = 0; i < g->rows; i++) g->sel[i] = 1;
                list_changed(g);
                return true;
            }
            {
                char ch = gui_key_char(key, mods);                 // jump to the next name starting with it
                if (!ch || !g->rows) return false;
                for (int k = 1; k <= g->rows; k++) {
                    int r = (g->focus_row + k) % g->rows;
                    const uint8_t *icon;
                    const char *t = g->cell(g, r, 0, &icon);
                    if (t && tolower((unsigned char)t[0]) == tolower((unsigned char)ch)) { row = r; break; }
                }
                if (row == g->focus_row) return true;
            }
    }
    if (!g->rows) return true;
    if (row < 0) row = 0;
    if (row >= g->rows) row = g->rows - 1;
    if (g->multi && shift_of(mods)) {
        memset(g->sel, 0, (size_t)g->rows_max);
        int a = list_anchor < row ? list_anchor : row, b = list_anchor < row ? row : list_anchor;
        for (int i = a; i <= b; i++) g->sel[i] = 1;
        g->focus_row = row;
        gw_list_show(g, row);
    } else {
        gw_list_select(g, row, true);
        list_anchor = row;
    }
    list_changed(g);
    return true;
}

static void list_mouse(gw_t *g, const gui_event_t *e, int lx, int ly) {
    int head = g->ncols > 1 ? HEAD_H : 0, vis = gw_list_visible_rows(g);
    bool bar = g->rows > vis;
    int bar_x = g->r.w - 1 - GW_SCROLL_W, bar_h = g->r.h - 2 - head;
    if (e->type == GUI_EV_MOUSE_MOVE) {
        if (g->thumb_drag) {
            int top = gw_vscroll_drag(ly - 1 - head, bar_h, g->rows, vis, g->thumb_off);
            if (top != g->top) { g->top = top; gw_redraw(g); }
        }
        return;
    }
    if (e->type == GUI_EV_MOUSE_UP) { g->thumb_drag = false; return; }
    if (e->type != GUI_EV_MOUSE_DOWN) return;
    if (bar && lx >= bar_x && ly > head) {                  // scroll bar
        int off = 0, h = gw_vscroll_hit(ly - 1 - head, bar_h, g->rows, vis, g->top, &off);
        if (h == 0) { g->thumb_drag = true; g->thumb_off = off; }
        else list_scroll(g, h == -1 ? -1 : h == 1 ? 1 : h == -2 ? -(vis - 1) : vis - 1);
        return;
    }
    if (head && ly < head + 1) {                            // column titles
        if (!g->on_header || e->button != SHRED_MOUSE_LEFT) return;
        int x = 1;
        for (int c = 0; c < g->ncols; c++) {
            int w = c == g->ncols - 1 ? g->r.w : g->cols[c].width;
            if (lx >= x && lx < x + w) { g->on_header(g, c); return; }
            x += w;
        }
        return;
    }
    int i = (ly - 1 - head) / ROW_H, row = g->top + i;
    uint8_t mods = keyboard_modifiers();
    if (row >= g->rows || i >= vis) {                       // empty space
        if (e->button == SHRED_MOUSE_LEFT && !ctrl_of(mods)) { memset(g->sel, 0, (size_t)g->rows_max); list_changed(g); }
        if (e->button == SHRED_MOUSE_RIGHT && g->on_menu) { int sx, sy; gui_mouse_pos(&sx, &sy); g->on_menu(g, -1, sx, sy); }
        return;
    }
    if (e->button == SHRED_MOUSE_RIGHT) {
        if (!g->sel[row]) gw_list_select(g, row, true);
        list_changed(g);
        if (g->on_menu) { int sx, sy; gui_mouse_pos(&sx, &sy); g->on_menu(g, row, sx, sy); }
        return;
    }
    if (e->button != SHRED_MOUSE_LEFT) return;
    list_click_row(g, row, mods);
    list_changed(g);
    if (e->dbl && g->on_click) g->on_click(g);
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

static gw_t *at(gw_form_t *f, int x, int y) {
    for (int i = f->n - 1; i >= 0; i--) {
        gw_t *g = f->g[i];
        if (g->visible && g->enabled && gfx_rect_has(g->r, x, y)) return g;
    }
    return NULL;
}

static void set_hot(gw_form_t *f, gw_t *g) {
    if (g && g->type != GW_BUTTON) g = NULL;
    if (f->hot == g) return;
    gw_t *old = f->hot;
    f->hot = g;
    gw_redraw(old);
    gw_redraw(g);
}

bool gw_form_event(gw_form_t *f, const gui_event_t *e) {
    switch (e->type) {
        case GUI_EV_MOUSE_MOVE: {
            gw_t *g = f->capture ? f->capture : NULL;
            set_hot(f, at(f, e->x, e->y));
            if (g && g->type == GW_LIST) list_mouse(g, e, e->x - g->r.x, e->y - g->r.y);
            if (g && g->type == GW_TEXT && (e->buttons & SHRED_MOUSE_LEFT)) {
                g->cur = text_pos_at(g, e->x - g->r.x);
                gw_redraw(g);
            }
            return g != NULL;
        }
        case GUI_EV_MOUSE_DOWN: {
            gw_t *g = at(f, e->x, e->y);
            if (!g) return false;
            f->capture = g;
            if (focusable(g) && g->type != GW_BUTTON) gw_focus(g);
            if (g->type == GW_BUTTON) gw_redraw(g);
            else if (g->type == GW_LIST) list_mouse(g, e, e->x - g->r.x, e->y - g->r.y);
            else if (g->type == GW_TEXT) {
                g->cur = text_pos_at(g, e->x - g->r.x);
                if (!shift_of(keyboard_modifiers())) g->anchor = g->cur;
                if (e->dbl) { g->anchor = 0; g->cur = g->len; }
                gw_redraw(g);
            } else if (g->type == GW_MENUBAR && e->button == SHRED_MOUSE_LEFT) {
                for (int i = 0; i < g->nmenus; i++) {
                    int x = menubar_x(g, i), w = gfx_text_width(&font_ui, g->menus[i]) + 16;
                    if (e->x - g->r.x >= x && e->x - g->r.x < x + w) {
                        g->menu_open = i;
                        gw_redraw(g);
                        int sx, sy;
                        gui_client_to_screen(f->win, g->r.x + x, g->r.y + g->r.h, &sx, &sy);
                        if (g->on_menubar) g->on_menubar(g, i, sx, sy);
                        f->capture = NULL;
                        break;
                    }
                }
            }
            return true;
        }
        case GUI_EV_MOUSE_UP: {
            gw_t *g = f->capture;
            f->capture = NULL;
            if (!g) return false;
            if (g->type == GW_BUTTON) {
                gw_redraw(g);
                if (gfx_rect_has(g->r, e->x, e->y) && e->button == SHRED_MOUSE_LEFT) {
                    if (g->checkbox) { g->checked = !g->checked; gw_redraw(g); }
                    if (g->on_click) g->on_click(g);
                }
            } else if (g->type == GW_LIST) list_mouse(g, e, e->x - g->r.x, e->y - g->r.y);
            return true;
        }
        case GUI_EV_WHEEL: {
            gw_t *g = at(f, e->x, e->y);
            if (g && g->type == GW_LIST) { list_scroll(g, -e->wheel * 3); return true; }
            return false;
        }
        case GUI_EV_KEY: {
            if (gw_menubar_key(f, e->key, e->mods)) return true;        // Alt+F: the File menu
            if (e->key == HID_KEY_TAB && !ctrl_of(e->mods)) {           // Tab: the next widget
                int start = -1;
                for (int i = 0; i < f->n; i++) if (f->g[i] == f->focus) start = i;
                for (int k = 1; k <= f->n; k++) {
                    int i = shift_of(e->mods) ? (start - k + 2 * f->n) % f->n : (start + k) % f->n;
                    if (focusable(f->g[i])) { gw_focus(f->g[i]); break; }
                }
                return true;
            }
            gw_t *g = f->focus;
            if (g && g->visible && g->enabled) {
                if (g->type == GW_TEXT && text_key(g, e->key, e->mods)) return true;
                if (g->type == GW_LIST && list_key(g, e->key, e->mods)) return true;
                if (g->type == GW_BUTTON && g->checkbox && e->key == HID_KEY_SPACE) {
                    g->checked = !g->checked;
                    gw_redraw(g);
                    if (g->on_click) g->on_click(g);
                    return true;
                }
                if (g->type == GW_BUTTON && !g->checkbox && (e->key == HID_KEY_SPACE || e->key == HID_KEY_ENTER)) {
                    if (g->on_click) g->on_click(g);
                    return true;
                }
            }
            if (e->key == HID_KEY_ENTER || e->key == HID_KEY_KEYPAD_ENTER) {   // Enter: the primary button
                for (int i = 0; i < f->n; i++) {
                    gw_t *b = f->g[i];
                    if (b->type == GW_BUTTON && b->primary && b->visible && b->enabled && b->on_click) { b->on_click(b); return true; }
                }
            }
            return false;
        }
        case GUI_EV_FOCUS: case GUI_EV_BLUR:
            if (f->focus) gw_redraw(f->focus);
            set_hot(f, NULL);
            return false;
    }
    return false;
}
