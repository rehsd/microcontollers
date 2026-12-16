// shredx Notepad: plain text files, edited with the keyboard and mouse.
// The text is kept in PSRAM (up to 512 KB) with '\n' line ends; a file that
// came with CR LF line ends is saved with them again.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "gui_widgets.h"
#include "keyboard.h"

#define NP_W        500
#define NP_H        340
#define TEXT_CAP    (512 * 1024)
#define LINES_CAP   32768
#define MENU_H      22
#define STATUS_H    20
#define TAB_SPACES  4

#define CW  6                       // font_term: 6 x 12
#define CH  12

typedef struct {
    gw_form_t form;
    gw_t *menubar;
    char *text;
    int len;
    uint32_t *lines;                // where each line starts
    int nlines;
    int cur, anchor;                // cursor and the other end of the selection
    int top, left;                  // first line and column shown
    int want_col;                   // for up/down through short lines
    bool modified, crlf, selecting, thumb_drag;
    int thumb_off;
    char path[256];
    int pending;                    // what to do after "Save changes?": 0 close, 1 new, 2 open
} np_t;

static const char *const menus[] = { "File", "Edit" };
static const char *const file_items[] = { "New\tCtrl+N", "Open...\tCtrl+O", "Save\tCtrl+S", "Save as...", "-", "Close\tAlt+F4" };
static const char *const edit_items[] = { "Cut\tCtrl+X", "Copy\tCtrl+C", "Paste\tCtrl+V", "Delete\tDel", "-", "Select all\tCtrl+A" };

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

static void index_lines(np_t *n) {
    n->nlines = 1;
    n->lines[0] = 0;
    for (int i = 0; i < n->len && n->nlines < LINES_CAP; i++)
        if (n->text[i] == '\n') n->lines[n->nlines++] = (uint32_t)(i + 1);
}

static int line_of(np_t *n, int pos) {                      // binary search
    int lo = 0, hi = n->nlines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if ((int)n->lines[mid] <= pos) lo = mid; else hi = mid - 1;
    }
    return lo;
}

static int line_end(np_t *n, int line) {
    return line + 1 < n->nlines ? (int)n->lines[line + 1] - 1 : n->len;
}

static int sel_a(np_t *n) { return n->anchor < n->cur ? n->anchor : n->cur; }
static int sel_b(np_t *n) { return n->anchor < n->cur ? n->cur : n->anchor; }

static void title_update(gui_win_t *w) {
    np_t *n = w->data;
    char t[64];
    const char *name = n->path[0] ? strrchr(n->path, '/') + 1 : "Untitled";
    snprintf(t, sizeof t, "%s%s - Notepad", n->modified ? "*" : "", name);
    if (strcmp(t, w->title) != 0) gui_window_title(w, t);
}

static void delete_range(np_t *n, int a, int b) {
    if (a >= b) return;
    memmove(n->text + a, n->text + b, (size_t)(n->len - b));
    n->len -= b - a;
    n->modified = true;
}

static bool insert(np_t *n, const char *t, int k) {
    int a = sel_a(n), b = sel_b(n);
    delete_range(n, a, b);
    n->cur = n->anchor = a;
    if (n->len + k > TEXT_CAP) k = TEXT_CAP - n->len;
    if (k <= 0) return false;
    memmove(n->text + n->cur + k, n->text + n->cur, (size_t)(n->len - n->cur));
    memcpy(n->text + n->cur, t, (size_t)k);
    n->len += k;
    n->cur += k;
    n->anchor = n->cur;
    n->modified = true;
    return true;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static gfx_rect_t text_area(gui_win_t *w) {
    return gfx_rect(0, MENU_H, w->client.w - GW_SCROLL_W, w->client.h - MENU_H - STATUS_H);
}

static int rows_shown(gui_win_t *w) { return text_area(w).h / CH; }
static int cols_shown(gui_win_t *w) { return (text_area(w).w - 4) / CW; }

static void draw_text(gui_win_t *w) {
    np_t *n = w->data;
    gfx_rect_t ta = text_area(w);
    gfx_surf_t s = gfx_sub(&w->client, ta.x, ta.y, ta.w, ta.h);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    int rows = rows_shown(w), a = sel_a(n), b = sel_b(n);
    bool active = gui_window_active(w);
    int cur_line = line_of(n, n->cur);
    for (int r = 0; r <= rows && n->top + r < n->nlines; r++) {
        int line = n->top + r, p = (int)n->lines[line], e = line_end(n, line), y = r * CH, col = 0;
        for (int i = p; i <= e; i++) {
            bool selected = i >= a && i < b;
            char c = i < e ? n->text[i] : ' ';
            int x = 2 + (col - n->left) * CW;
            if (i == e && !(selected && line + 1 < n->nlines)) break;      // (the line end shows only as selected)
            if (c == '\r') continue;
            if (x >= 0 && x < s.w) {
                if (selected) gfx_fill(&s, x, y, CW, CH, active ? GUI_C_SELECT : VIDEO_RGB(219, 219, 255));
                char one[2] = { c == '\t' ? ' ' : c, 0 };
                gfx_text(&s, x, y, &font_term, one, GUI_C_TEXT, GFX_NONE, 0);
            }
            col++;
        }
        if (line == cur_line && active) {
            int col_c = 0;
            for (int i = p; i < n->cur; i++) if (n->text[i] != '\r') col_c++;
            int x = 2 + (col_c - n->left) * CW;
            if (x >= 0 && x < s.w) gfx_vline(&s, x, y, CH, GUI_C_TEXT);
        }
    }
    gfx_surf_t sb = gfx_sub(&w->client, w->client.w - GW_SCROLL_W, ta.y, GW_SCROLL_W, ta.h);
    gw_vscroll_paint(&sb, 0, 0, sb.h, n->nlines, rows, n->top);
    gui_dirty(w, gfx_rect(0, ta.y, w->client.w, ta.h));
}

static void draw_status(gui_win_t *w) {
    np_t *n = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    int line = line_of(n, n->cur), col = n->cur - (int)n->lines[line];
    char t[80];
    snprintf(t, sizeof t, "Ln %d, Col %d   %s   %d bytes", line + 1, col + 1, n->crlf ? "CR LF" : "LF", n->len);
    gfx_text(&s, 8, (s.h - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT, GFX_NONE, 0);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void np_paint(gui_win_t *w) {
    np_t *n = w->data;
    n->menubar->r = gfx_rect(0, 0, w->client.w, MENU_H);
    gw_form_paint(&n->form);
    draw_text(w);
    draw_status(w);
}

// Scroll so the cursor shows, then draw
static void show_cursor(gui_win_t *w) {
    np_t *n = w->data;
    int line = line_of(n, n->cur), rows = rows_shown(w), cols = cols_shown(w);
    if (line < n->top) n->top = line;
    if (line >= n->top + rows) n->top = line - rows + 1;
    int col = n->cur - (int)n->lines[line];
    if (col < n->left) n->left = col;
    if (col >= n->left + cols) n->left = col - cols + 1;
    if (n->left < 0) n->left = 0;
    title_update(w);
    draw_text(w);
    draw_status(w);
}

static void edited(gui_win_t *w) {
    np_t *n = w->data;
    index_lines(n);
    n->want_col = -1;
    show_cursor(w);
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

static bool load(gui_win_t *w, const char *path) {
    np_t *n = w->data;
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) { gui_message("Notepad", "That file couldn't be opened."); return false; }
    if (f_size(&f) > TEXT_CAP) { f_close(&f); gui_message("Notepad", "That file is too big for Notepad (512 KB at most)."); return false; }
    UINT got = 0;
    FRESULT r = f_read(&f, n->text, TEXT_CAP, &got);
    f_close(&f);
    if (r != FR_OK) { gui_message("Notepad", "That file couldn't be read."); return false; }
    // CR LF to LF (remembered, for saving); other control characters kept
    int k = 0;
    n->crlf = false;
    for (UINT i = 0; i < got; i++) {
        if (n->text[i] == '\r' && i + 1 < got && n->text[i + 1] == '\n') { n->crlf = true; continue; }
        n->text[k++] = n->text[i];
    }
    n->len = k;
    n->cur = n->anchor = n->top = n->left = 0;
    n->modified = false;
    if (path != n->path) strncpy(n->path, path, sizeof n->path - 1);
    edited(w);
    return true;
}

static bool save_to(gui_win_t *w, const char *path) {
    np_t *n = w->data;
    FIL f;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { gui_message("Notepad", "The file couldn't be saved there."); return false; }
    FRESULT r = FR_OK;
    UINT put;
    int start = 0;
    for (int i = 0; i <= n->len && r == FR_OK; i++) {
        if (i < n->len && !(n->crlf && n->text[i] == '\n')) continue;
        if (i > start) r = f_write(&f, n->text + start, (UINT)(i - start), &put);
        if (i < n->len && r == FR_OK) r = f_write(&f, "\r\n", 2, &put);
        start = i + 1;
    }
    if (f_close(&f) != FR_OK) r = FR_DISK_ERR;
    if (r != FR_OK) { gui_message("Notepad", "Saving failed (is the card full?)"); return false; }
    if (path != n->path) strncpy(n->path, path, sizeof n->path - 1);
    n->modified = false;
    title_update(w);
    draw_status(w);
    return true;
}

static void after_save(gui_win_t *w);

static void saveas_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (path && save_to(w, path)) after_save(w);
    else ((np_t *)w->data)->pending = -1;
}

static void save_as(gui_win_t *w) {
    np_t *n = w->data;
    char folder[256] = "", name[64] = "Untitled.txt";
    if (n->path[0]) {
        strcpy(folder, n->path);
        gui_path_up(folder);
        strncpy(name, strrchr(n->path, '/') + 1, sizeof name - 1);
    }
    gui_file_dialog(w, true, folder[0] ? folder : NULL, name, NULL, saveas_done, w);
}

static void save(gui_win_t *w) {
    np_t *n = w->data;
    if (!n->path[0]) { save_as(w); return; }
    if (save_to(w, n->path)) after_save(w);
}

static void new_doc(gui_win_t *w) {
    np_t *n = w->data;
    n->len = n->cur = n->anchor = n->top = n->left = 0;
    n->path[0] = '\0';
    n->modified = false;
    n->crlf = false;
    edited(w);
}

static void open_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (path) load(w, path);
}

static void open_doc(gui_win_t *w) {
    np_t *n = w->data;
    char folder[256] = "";
    if (n->path[0]) { strcpy(folder, n->path); gui_path_up(folder); }
    gui_file_dialog(w, false, folder[0] ? folder : NULL, NULL, NULL, open_done, w);
}

// Do what was waiting on saving (close / new / open)
static void after_save(gui_win_t *w) {
    np_t *n = w->data;
    int p = n->pending;
    n->pending = -1;
    if (p == 0) gui_window_close(w);
    else if (p == 1) new_doc(w);
    else if (p == 2) open_doc(w);
}

static void ask_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    np_t *n = w->data;
    if (b == 0) save(w);                                    // Save, then carry on
    else if (b == 1) { n->modified = false; after_save(w); }
    else n->pending = -1;
}

// Before closing / new / open: offer to save changes
static void guard(gui_win_t *w, int what) {
    np_t *n = w->data;
    n->pending = what;
    if (!n->modified) { after_save(w); return; }
    char q[200];
    snprintf(q, sizeof q, "Save the changes to %s?", n->path[0] ? strrchr(n->path, '/') + 1 : "Untitled");
    static const char *const b[] = { "Save", "Don't save", "Cancel" };
    gui_ask(w, "Notepad", q, b, 3, ask_answer, w);
}

// ---------------------------------------------------------------------------
// Editing commands
// ---------------------------------------------------------------------------

static void copy_sel(np_t *n) { if (sel_b(n) > sel_a(n)) gui_clip_set(n->text + sel_a(n), sel_b(n) - sel_a(n)); }

static void paste(gui_win_t *w) {
    np_t *n = w->data;
    int k;
    const char *c = gui_clip_get(&k);
    if (!c) return;
    insert(n, c, k);
    edited(w);
}

static void edit_cmd(gui_win_t *w, int i) {
    np_t *n = w->data;
    switch (i) {
        case 0: copy_sel(n); delete_range(n, sel_a(n), sel_b(n)); n->cur = n->anchor = sel_a(n); edited(w); break;
        case 1: copy_sel(n); break;
        case 2: paste(w); break;
        case 3: if (sel_b(n) > sel_a(n)) { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; edited(w); } break;
        case 5: n->anchor = 0; n->cur = n->len; show_cursor(w); break;
    }
}

static gui_win_t *menu_win;

static void menu_chosen(int i, void *ctx) {
    int which = (int)(intptr_t)ctx;
    gui_win_t *w = menu_win;
    if (!w) return;
    np_t *n = w->data;
    n->menubar->menu_open = -1;
    gw_redraw(n->menubar);
    if (i < 0) return;
    if (which == 0) {
        switch (i) {
            case 0: guard(w, 1); break;
            case 1: guard(w, 2); break;
            case 2: n->pending = -1; save(w); break;
            case 3: n->pending = -1; save_as(w); break;
            case 5: guard(w, 0); break;
        }
    } else edit_cmd(w, i);
}

static void open_menu(gw_t *g, int menu, int sx, int sy) {
    menu_win = g->form->win;
    if (menu == 0) gui_menu(menu_win, sx, sy, file_items, 6, menu_chosen, (void *)0);
    else gui_menu(menu_win, sx, sy, edit_items, 6, menu_chosen, (void *)1);
}

// ---------------------------------------------------------------------------
// Keys and mouse
// ---------------------------------------------------------------------------

static void move_to(gui_win_t *w, int pos, bool shift) {
    np_t *n = w->data;
    if (pos < 0) pos = 0;
    if (pos > n->len) pos = n->len;
    n->cur = pos;
    if (!shift) n->anchor = pos;
    show_cursor(w);
}

static void vertical(gui_win_t *w, int by, bool shift) {
    np_t *n = w->data;
    int line = line_of(n, n->cur);
    if (n->want_col < 0) n->want_col = n->cur - (int)n->lines[line];
    int to = line + by;
    if (to < 0) to = 0;
    if (to >= n->nlines) to = n->nlines - 1;
    int pos = (int)n->lines[to] + n->want_col, e = line_end(n, to);
    if (pos > e) pos = e;
    int keep = n->want_col;
    move_to(w, pos, shift);
    n->want_col = keep;
}

static bool np_key(gui_win_t *w, uint8_t key, uint8_t mods) {
    np_t *n = w->data;
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
    int line = line_of(n, n->cur), rows = rows_shown(w);
    if (key != HID_KEY_ARROW_UP && key != HID_KEY_ARROW_DOWN && key != HID_KEY_PAGE_UP && key != HID_KEY_PAGE_DOWN) n->want_col = -1;
    if (ctrl) {
        switch (key) {
            case HID_KEY_S: n->pending = -1; save(w); return true;
            case HID_KEY_O: guard(w, 2); return true;
            case HID_KEY_N: guard(w, 1); return true;
            case HID_KEY_A: edit_cmd(w, 5); return true;
            case HID_KEY_C: edit_cmd(w, 1); return true;
            case HID_KEY_X: edit_cmd(w, 0); return true;
            case HID_KEY_V: edit_cmd(w, 2); return true;
            case HID_KEY_HOME: move_to(w, 0, shift); return true;
            case HID_KEY_END: move_to(w, n->len, shift); return true;
            case HID_KEY_ARROW_LEFT: {                       // a word at a time
                int p = n->cur;
                while (p > 0 && n->text[p - 1] == ' ') p--;
                while (p > 0 && n->text[p - 1] != ' ' && n->text[p - 1] != '\n') p--;
                move_to(w, p, shift);
                return true;
            }
            case HID_KEY_ARROW_RIGHT: {
                int p = n->cur;
                while (p < n->len && n->text[p] != ' ' && n->text[p] != '\n') p++;
                while (p < n->len && n->text[p] == ' ') p++;
                move_to(w, p, shift);
                return true;
            }
        }
        return false;
    }
    switch (key) {
        case HID_KEY_ARROW_LEFT:
            if (!shift && sel_b(n) > sel_a(n)) move_to(w, sel_a(n), false);
            else move_to(w, n->cur - 1, shift);
            return true;
        case HID_KEY_ARROW_RIGHT:
            if (!shift && sel_b(n) > sel_a(n)) move_to(w, sel_b(n), false);
            else move_to(w, n->cur + 1, shift);
            return true;
        case HID_KEY_ARROW_UP:    vertical(w, -1, shift); return true;
        case HID_KEY_ARROW_DOWN:  vertical(w, 1, shift); return true;
        case HID_KEY_PAGE_UP:     n->top -= rows - 1; if (n->top < 0) n->top = 0; vertical(w, -(rows - 1), shift); return true;
        case HID_KEY_PAGE_DOWN:   n->top += rows - 1; if (n->top > n->nlines - rows) n->top = n->nlines - rows; if (n->top < 0) n->top = 0;
                                  vertical(w, rows - 1, shift); return true;
        case HID_KEY_HOME:        move_to(w, (int)n->lines[line], shift); return true;
        case HID_KEY_END:         move_to(w, line_end(n, line), shift); return true;
        case HID_KEY_ENTER: case HID_KEY_KEYPAD_ENTER: {
            // Keep the indent of the line
            char buf[64] = "\n";
            int k = 1;
            for (int i = (int)n->lines[line]; i < n->len && n->text[i] == ' ' && k < 63; i++) buf[k++] = ' ';
            insert(n, buf, k);
            edited(w);
            return true;
        }
        case HID_KEY_TAB: {
            int col = n->cur - (int)n->lines[line];
            char sp[TAB_SPACES];
            memset(sp, ' ', sizeof sp);
            insert(n, sp, TAB_SPACES - col % TAB_SPACES);
            edited(w);
            return true;
        }
        case HID_KEY_BACKSPACE:
            if (sel_b(n) == sel_a(n)) { if (!n->cur) return true; n->anchor = n->cur - 1; }
            { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; }
            edited(w);
            return true;
        case HID_KEY_DELETE:
            if (sel_b(n) == sel_a(n)) { if (n->cur >= n->len) return true; n->anchor = n->cur + 1; }
            { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; }
            edited(w);
            return true;
    }
    char c = gui_key_char(key, mods);
    if (!c) return false;
    insert(n, &c, 1);
    edited(w);
    return true;
}

static int pos_at(gui_win_t *w, int x, int y) {
    np_t *n = w->data;
    gfx_rect_t ta = text_area(w);
    int r = (y - ta.y) / CH;
    if (y < ta.y) r = -1;
    int line = n->top + r;
    if (line < 0) line = 0;
    if (line >= n->nlines) line = n->nlines - 1;
    int col = n->left + (x - ta.x - 2 + CW / 2) / CW;
    if (col < 0) col = 0;
    int pos = (int)n->lines[line] + col, e = line_end(n, line);
    return pos > e ? e : pos;
}

static bool np_event(gui_win_t *w, const gui_event_t *e) {
    np_t *n = w->data;
    gfx_rect_t ta = text_area(w);
    switch (e->type) {
        case GUI_EV_KEY:
            if (gw_menubar_key(&n->form, e->key, e->mods)) return true;     // Alt+F, Alt+E
            return np_key(w, e->key, e->mods);
        case GUI_EV_CLOSE:
            if (n->modified) { guard(w, 0); return true; }  // asks first; closes itself if told to
            return false;
        case GUI_EV_FOCUS: case GUI_EV_BLUR:
            draw_text(w);
            return false;
        case GUI_EV_RESIZE:
            return true;
        case GUI_EV_WHEEL: {
            int rows = rows_shown(w);
            n->top -= e->wheel * 3;
            if (n->top > n->nlines - rows) n->top = n->nlines - rows;
            if (n->top < 0) n->top = 0;
            draw_text(w);
            return true;
        }
        case GUI_EV_MOUSE_DOWN:
            if (e->y < MENU_H) return gw_form_event(&n->form, e);
            if (e->x >= w->client.w - GW_SCROLL_W && e->y >= ta.y && e->y < ta.y + ta.h) {
                int rows = rows_shown(w), off = 0;
                int h = gw_vscroll_hit(e->y - ta.y, ta.h, n->nlines, rows, n->top, &off);
                if (h == 0) { n->thumb_drag = true; n->thumb_off = off; return true; }
                n->top += h == -1 ? -1 : h == 1 ? 1 : h == -2 ? -(rows - 1) : rows - 1;
                if (n->top > n->nlines - rows) n->top = n->nlines - rows;
                if (n->top < 0) n->top = 0;
                draw_text(w);
                return true;
            }
            if (e->button != SHRED_MOUSE_LEFT || e->y >= ta.y + ta.h) return true;
            {
                int p = pos_at(w, e->x, e->y);
                bool shift = keyboard_modifiers() & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
                if (e->dbl) {                               // a word
                    int a = p, b = p;
                    while (a > 0 && n->text[a - 1] != ' ' && n->text[a - 1] != '\n') a--;
                    while (b < n->len && n->text[b] != ' ' && n->text[b] != '\n') b++;
                    n->anchor = a;
                    n->cur = b;
                } else {
                    n->cur = p;
                    if (!shift) n->anchor = p;
                    n->selecting = true;
                }
                n->want_col = -1;
                show_cursor(w);
            }
            return true;
        case GUI_EV_MOUSE_MOVE:
            if (n->thumb_drag) {
                int top = gw_vscroll_drag(e->y - ta.y, ta.h, n->nlines, rows_shown(w), n->thumb_off);
                if (top != n->top) { n->top = top; draw_text(w); }
                return true;
            }
            if (n->selecting && (e->buttons & SHRED_MOUSE_LEFT)) {
                int p = pos_at(w, e->x, e->y);
                if (p != n->cur) { n->cur = p; show_cursor(w); }
                return true;
            }
            return gw_form_event(&n->form, e);
        case GUI_EV_MOUSE_UP:
            n->selecting = n->thumb_drag = false;
            return gw_form_event(&n->form, e);
    }
    return false;
}

static void np_destroy(gui_win_t *w) {
    np_t *n = w->data;
    if (menu_win == w) menu_win = NULL;
    for (int i = 0; i < n->form.n; i++) gui_free(n->form.g[i]);
    gui_free(n->text);
    gui_free(n->lines);
    gui_free(n);
}

void gui_notepad_open(const char *path) {
    gui_win_t *w = gui_window_new("Untitled - Notepad", icon_notepad16, NP_W, NP_H, GUI_WIN_NORMAL);
    if (!w) return;
    np_t *n = gui_alloc(sizeof *n);
    char *text = gui_alloc(TEXT_CAP);
    uint32_t *lines = gui_alloc(LINES_CAP * sizeof(uint32_t));
    if (!n || !text || !lines) {
        gui_free(n); gui_free(text); gui_free(lines);
        gui_window_close(w);
        gui_message("Notepad", "Not enough memory for another Notepad.");
        return;
    }
    memset(n, 0, sizeof *n);
    n->text = text;
    n->lines = lines;
    n->want_col = -1;
    n->pending = -1;
    w->data = n;
    w->min_w = 240;
    w->min_h = 120;
    gw_form_init(&n->form, w);
    n->menubar = gw_add(&n->form, GW_MENUBAR, 0, 0, NP_W, MENU_H, NULL);
    if (!n->menubar) { gui_window_close(w); return; }
    n->menubar->menus = menus;
    n->menubar->nmenus = 2;
    n->menubar->on_menubar = open_menu;
    n->form.focus = NULL;
    w->paint = np_paint;
    w->event = np_event;
    w->destroy = np_destroy;
    index_lines(n);
    if (path) load(w, path);
    gui_window_repaint(w);
    title_update(w);
}
