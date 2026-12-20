// shredx dialogs (message, question, text input, Open / Save as), menus,
// and folder listings. See gui.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "gui_widgets.h"

// ---------------------------------------------------------------------------
// Paths and folder listings
// ---------------------------------------------------------------------------

bool gui_path_join(char *out, int n, const char *folder, const char *name) {
    int k = snprintf(out, (size_t)n, "%s%s%s", folder, (folder[0] && folder[strlen(folder) - 1] == '/') ? "" : "/", name);
    return k > 0 && k < n;
}

void gui_path_up(char *path) {
    char *s = strrchr(path, '/');
    if (!s) { strcpy(path, "/"); return; }
    if (s == path) path[1] = '\0';
    else *s = '\0';
}

void gui_path_show(char *out, int n, const char *path) {
    int k = 0;
    for (; *path && k < n - 1; path++) out[k++] = *path == '/' ? '\\' : *path;
    out[k] = '\0';
}

const char *gui_path_ext(const char *path) {
    const char *slash = strrchr(path, '/'), *dot = strrchr(path, '.');
    return (dot && (!slash || dot > slash)) ? dot : "";
}

void gui_size_text(char *out, int n, uint32_t b) {
    if (b < 1024) snprintf(out, (size_t)n, "%lu bytes", (unsigned long)b);
    else if (b < 1024 * 1024) snprintf(out, (size_t)n, "%lu KB", (unsigned long)((b + 1023) / 1024));
    else if (b < 1024u * 1024 * 1024) snprintf(out, (size_t)n, "%.1f MB", b / 1048576.0);
    else snprintf(out, (size_t)n, "%.1f GB", b / 1073741824.0);
}

static bool wild_match(const char *pat, const char *s) {        // * and ?, no case
    for (; *pat; pat++, s++) {
        if (*pat == '*') {
            while (pat[1] == '*') pat++;
            if (!pat[1]) return true;
            for (; *s; s++) if (wild_match(pat + 1, s)) return true;
            return false;
        }
        if (!*s) return false;
        if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return false;
    }
    return !*s;
}

static bool pattern_ok(const char *pattern, const char *name) {  // "*.txt;*.bat"
    if (!pattern || !*pattern) return true;
    char one[32];
    while (*pattern) {
        int k = 0;
        while (*pattern && *pattern != ';' && k < (int)sizeof one - 1) one[k++] = *pattern++;
        one[k] = '\0';
        if (*pattern == ';') pattern++;
        if (wild_match(one, name)) return true;
    }
    return false;
}

static int sort_mode;
static bool sort_rev;
static gui_dir_t *sort_dir;

static int cmp_entries(const void *a, const void *b) {
    const gui_dirent_t *x = a, *y = b;
    bool dx = x->attr & AM_DIR, dy = y->attr & AM_DIR;
    if (dx != dy) return dx ? -1 : 1;                       // folders first
    int r = 0;
    if (sort_mode == GUI_SORT_SIZE && !dx) r = x->size < y->size ? -1 : x->size > y->size ? 1 : 0;
    if (sort_mode == GUI_SORT_DATE) {
        uint32_t tx = ((uint32_t)x->date << 16) | x->time, ty = ((uint32_t)y->date << 16) | y->time;
        r = tx < ty ? 1 : tx > ty ? -1 : 0;                 // newest first
    }
    if (!r) r = strcasecmp(sort_dir->names + x->name, sort_dir->names + y->name);
    return sort_rev ? -r : r;
}

#define DIR_CAP     2048
#define NAMES_CAP   (64 * 1024)

bool gui_dir_load(gui_dir_t *d, const char *path, const char *pattern, int sort, bool reverse) {
    if (!d->e) {
        d->e = gui_alloc(DIR_CAP * sizeof(gui_dirent_t));
        d->names = gui_alloc(NAMES_CAP);
        if (!d->e || !d->names) { gui_dir_free(d); return false; }
        d->cap = DIR_CAP;
        d->names_cap = NAMES_CAP;
    }
    d->n = 0;
    d->used = 0;
    DIR dir;
    static FILINFO __uninitialized_psram("gui_dialogs") fi;
    if (f_opendir(&dir, path) != FR_OK) return false;
    while (d->n < d->cap && f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        if (fi.fattrib & (AM_HID | AM_SYS)) continue;
        if (!(fi.fattrib & AM_DIR) && !pattern_ok(pattern, fi.fname)) continue;
        uint32_t len = (uint32_t)strlen(fi.fname) + 1;
        if (d->used + len > d->names_cap) break;
        memcpy(d->names + d->used, fi.fname, len);
        d->e[d->n++] = (gui_dirent_t){ d->used, (uint32_t)fi.fsize, fi.fdate, fi.ftime, fi.fattrib };
        d->used += len;
    }
    f_closedir(&dir);
    sort_mode = sort;
    sort_rev = reverse;
    sort_dir = d;
    qsort(d->e, (size_t)d->n, sizeof(gui_dirent_t), cmp_entries);
    return true;
}

void gui_dir_free(gui_dir_t *d) {
    gui_free(d->e);
    gui_free(d->names);
    memset(d, 0, sizeof *d);
}

// ---------------------------------------------------------------------------
// Menus (a pop-up)
// ---------------------------------------------------------------------------

#define MI_H    22
#define MI_SEP  7

static bool item_ok(int i);

static struct {
    const char *const *items;
    int n, hover;
    bool chose;
    void (*chosen)(int, void *);
    void *ctx;
    void (*side)(int dir);          // opened from the keyboard on a menu bar: Left / Right
} mn;

void gui_menu_keyboard(void (*side)(int dir)) {
    mn.side = side;
    for (int i = 0; i < mn.n; i++) if (item_ok(i)) { mn.hover = i; break; }
    gui_popup_redraw();
}

static int item_y(int i) {
    int y = 3;
    for (int k = 0; k < i; k++) y += strcmp(mn.items[k], "-") == 0 ? MI_SEP : MI_H;
    return y;
}

static bool item_ok(int i) { return i >= 0 && i < mn.n && strcmp(mn.items[i], "-") != 0 && mn.items[i][0] != '!'; }

// The letter that picks item i from the keyboard (underlined): the one after
// a '&' in its text, or else its first letter not already taken by an item
// above it. Returns its position in the label (-1: none); sets *letter.
static int accel_of(int i, char *letter) {
    const char *t = mn.items[i];
    if (t[0] == '!') t++;
    if (t[0] == '\001') t++;
    const char *amp = strchr(t, '&');
    const char *tab = strchr(t, '\t');
    if (amp && (!tab || amp < tab) && amp[1]) { *letter = (char)tolower((unsigned char)amp[1]); return (int)(amp - t); }
    for (int pass = 0; pass < 2; pass++) {                  // words' first letters, then any letter
        for (int p = 0; t[p] && t[p] != '\t'; p++) {
            if (!isalpha((unsigned char)t[p])) continue;
            if (pass == 0 && p > 0 && t[p - 1] != ' ') continue;
            char c = (char)tolower((unsigned char)t[p]);
            bool taken = false;
            for (int k = 0; k < i && !taken; k++) {
                char o;
                if (strcmp(mn.items[k], "-") != 0 && accel_of(k, &o) >= 0 && o == c) taken = true;
            }
            if (!taken) { *letter = c; return p; }
        }
    }
    *letter = 0;
    return -1;
}

static void menu_paint(gfx_surf_t *s, void *ctx) {
    (void)ctx;
    gfx_fill(s, 0, 0, s->w, s->h, 0xFF);
    gfx_frame(s, 0, 0, s->w, s->h, GUI_C_FRAME);
    for (int i = 0; i < mn.n; i++) {
        int y = item_y(i);
        const char *t = mn.items[i];
        if (strcmp(t, "-") == 0) { gfx_hline(s, 6, y + MI_SEP / 2, s->w - 12, GUI_C_FACE); continue; }
        bool dim = t[0] == '!';
        if (dim) t++;
        bool tick = t[0] == '\001';                        // a ticked item (a program's menu: Checked)
        if (tick) t++;
        if (i == mn.hover && !dim) gfx_fill(s, 2, y, s->w - 4, MI_H, GUI_C_SELECT);
        char label[48];
        const char *tab = strchr(t, '\t');
        int k = tab ? (int)(tab - t) : (int)strlen(t);
        if (k > (int)sizeof label - 1) k = (int)sizeof label - 1;
        char letter;
        int ap = accel_of(i, &letter);
        bool amp = ap >= 0 && t[ap] == '&';
        int j = 0;
        for (int p = 0; p < k; p++) if (!(amp && p == ap)) label[j++] = t[p];     // (the '&' isn't shown)
        label[j] = '\0';
        uint8_t fg = dim ? VIDEO_RGB(146, 146, 170) : GUI_C_TEXT;
        int ty = y + (MI_H - font_ui.h) / 2;
        gfx_text(s, 14, ty, &font_ui, label, fg, GFX_NONE, 0);
        if (tick)                                           // the tick, left of the label
            for (int k = 0; k < 2; k++) {
                gfx_line(s, 3, y + MI_H / 2 + k - 1, 5, y + MI_H / 2 + 2 + k - 1, fg);
                gfx_line(s, 5, y + MI_H / 2 + 2 + k - 1, 10, y + MI_H / 2 - 3 + k - 1, fg);
            }
        if (ap >= 0 && ap < k) {                            // underline the letter that picks it
            int at = amp ? ap : ap, x = 14;
            for (int p = 0; p < at; p++) x += gfx_char_width(&font_ui, label[p]);
            gfx_hline(s, x, ty + font_ui.baseline + 1, gfx_char_width(&font_ui, label[at]) - 1, fg);
        }
        if (tab) {
            int w = gfx_text_width(&font_ui, tab + 1);
            gfx_text(s, s->w - 12 - w, y + (MI_H - font_ui.h) / 2, &font_ui, tab + 1, GUI_C_TEXT_DIM, GFX_NONE, 0);
        }
    }
}

static int menu_item_at(int y) {
    for (int i = 0; i < mn.n; i++) {
        int iy = item_y(i), h = strcmp(mn.items[i], "-") == 0 ? MI_SEP : MI_H;
        if (y >= iy && y < iy + h) return i;
    }
    return -1;
}

static void menu_choose(int i) {
    mn.chose = true;
    gui_popup_close();
    if (mn.chosen) mn.chosen(i, mn.ctx);
}

static void menu_event(const gui_event_t *e, void *ctx) {
    (void)ctx;
    int i;
    switch (e->type) {
        case GUI_EV_MOUSE_MOVE:
            i = (e->x >= 0 && e->y >= 0) ? menu_item_at(e->y) : -1;
            if (e->x < 0 || e->x > 400) i = -1;
            if (!item_ok(i)) i = -1;
            if (i != mn.hover) { mn.hover = i; gui_popup_redraw(); }
            break;
        case GUI_EV_MOUSE_UP:
            i = menu_item_at(e->y);
            if (item_ok(i)) menu_choose(i);
            break;
        case GUI_EV_KEY:
            if (e->key == HID_KEY_ESCAPE) { gui_popup_close(); break; }
            if (e->key >= HID_KEY_A && e->key <= HID_KEY_Z && !(e->mods & 0x11)) {   // an underlined letter
                char c = (char)('a' + e->key - HID_KEY_A), letter;
                for (int k = 0; k < mn.n; k++)
                    if (strcmp(mn.items[k], "-") != 0 && accel_of(k, &letter) >= 0 && letter == c && item_ok(k)) { menu_choose(k); break; }
                break;
            }
            if ((e->key == HID_KEY_ARROW_LEFT || e->key == HID_KEY_ARROW_RIGHT) && mn.side) {
                void (*side)(int) = mn.side;
                gui_popup_close();
                side(e->key == HID_KEY_ARROW_RIGHT ? 1 : -1);
                break;
            }
            if (e->key == HID_KEY_ENTER || e->key == HID_KEY_KEYPAD_ENTER) { if (item_ok(mn.hover)) menu_choose(mn.hover); break; }
            if (e->key == HID_KEY_ARROW_DOWN || e->key == HID_KEY_ARROW_UP) {
                int step = e->key == HID_KEY_ARROW_DOWN ? 1 : -1;
                for (int k = 0, h = mn.hover; k < mn.n; k++) {
                    h = (h + step + mn.n) % mn.n;
                    if (item_ok(h)) { mn.hover = h; break; }
                }
                gui_popup_redraw();
            }
            break;
    }
}

static void menu_closed(void *ctx) {
    (void)ctx;
    if (!mn.chose && mn.chosen) mn.chosen(-1, mn.ctx);
}

static const gui_popup_ops_t menu_ops = { menu_paint, menu_event, menu_closed };

void gui_menu(gui_win_t *owner, int x, int y, const char *const items[], int n,
              void (*chosen)(int item, void *ctx), void *ctx) {
    gui_popup_close();
    int w = 120;
    for (int i = 0; i < n; i++) {
        const char *t = items[i][0] == '!' ? items[i] + 1 : items[i];
        if (t[0] == '\001') t++;
        const char *tab = strchr(t, '\t');
        int tw = 0;
        if (tab) {
            char label[48];
            int k = (int)(tab - t) < 47 ? (int)(tab - t) : 47;
            memcpy(label, t, (size_t)k);
            label[k] = '\0';
            tw = gfx_text_width(&font_ui, label) + 30 + gfx_text_width(&font_ui, tab + 1);
        } else tw = gfx_text_width(&font_ui, t);
        if (tw + 30 > w) w = tw + 30;
    }
    mn.items = items;
    mn.n = n;
    mn.hover = -1;
    mn.chose = false;
    mn.chosen = chosen;
    mn.ctx = ctx;
    mn.side = NULL;
    int h = item_y(n) + 3;
    if (!gui_popup_open(owner, gfx_rect(x, y, w, h), &menu_ops, NULL) && chosen) chosen(-1, ctx);
}

// ---------------------------------------------------------------------------
// Dialog windows
// ---------------------------------------------------------------------------

typedef struct {
    gw_form_t form;
    char *text;
    void (*done_btn)(int, void *);
    void (*done_text)(const char *, void *);
    void (*done_path)(const char *, void *);
    void *ctx;
    bool finished;
    gw_t *input, *input2, *note;            // (a password: typed twice, and what's wrong)
    // file dialog
    bool save;
    char folder[256];
    char pattern[32];
    gui_dir_t dir;
    gw_t *list, *places, *where, *name;
    int nplaces;
} dlg_t;

static char last_folder[256] = "/";

static bool place_next;                     // (gui_message_placed: the next dialog's place is remembered)

static gui_win_t *dialog_new(gui_win_t *owner, const char *title, const uint8_t *icon, int cw, int ch) {
    uint8_t flags = GUI_WIN_DIALOG | (place_next && !owner ? GUI_WIN_PLACE : 0);
    place_next = false;
    gui_win_t *w = gui_window_new(title, icon, cw, ch, flags);
    if (!w) return NULL;
    dlg_t *d = gui_alloc(sizeof *d);
    if (!d) { gui_window_close(w); return NULL; }
    memset(d, 0, sizeof *d);
    w->data = d;
    gw_form_init(&d->form, w);
    d->form.bg = 0xFF;
    if (owner) { w->owner = owner; owner->modal = w; }
    return w;
}

static void dlg_paint(gui_win_t *w) {
    dlg_t *d = w->data;
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, d->form.bg);
    if (d->text) {                                          // message text, a line at a time
        const char *t = d->text;
        int y = 16;
        char line[96];
        while (*t) {
            int n = 0;
            while (t[n] && t[n] != '\n' && n < (int)sizeof line - 1) { line[n] = t[n]; n++; }
            line[n] = '\0';
            gfx_text(&w->client, 16, y, &font_ui, line, GUI_C_TEXT, GFX_NONE, w->client.w - 32);
            y += font_ui.h + 3;
            t += n;
            if (*t == '\n') t++;
        }
    }
    gw_form_paint(&d->form);
}

static void dlg_destroy(gui_win_t *w) {
    dlg_t *d = w->data;
    if (!d->finished) {                                     // closed: tell the caller it was cancelled
        d->finished = true;
        if (d->done_btn) d->done_btn(-1, d->ctx);
        if (d->done_text) d->done_text(NULL, d->ctx);
        if (d->done_path) d->done_path(NULL, d->ctx);
    }
    gui_dir_free(&d->dir);
    for (int i = 0; i < d->form.n; i++) {
        if (d->form.g[i]->password) memset(d->form.g[i]->text, 0, sizeof d->form.g[i]->text);
        gui_free(d->form.g[i]->sel);
        gui_free(d->form.g[i]);
    }
    gui_free(d->text);
    gui_free(d);
}

static bool dlg_event(gui_win_t *w, const gui_event_t *e) {
    dlg_t *d = w->data;
    if (gw_form_event(&d->form, e)) return true;
    if (e->type == GUI_EV_KEY && e->key == HID_KEY_ESCAPE) { gui_window_close(w); return true; }
    return false;
}

// Finish: close the dialog, then tell the caller (who may open another)
static void finish_btn(gui_win_t *w, int b) {
    dlg_t *d = w->data;
    d->finished = true;
    void (*cb)(int, void *) = d->done_btn;
    void *ctx = d->ctx;
    gui_window_close(w);
    if (cb) cb(b, ctx);
}

static gui_win_t *win_of(gw_t *g) { return g->form->win; }

// ---- Message and question ----

static void btn_pressed(gw_t *g) { finish_btn(win_of(g), (int)(intptr_t)g->user); }

static int text_lines(const char *t, int *longest) {
    int lines = 1, cur = 0;
    *longest = 0;
    for (;; t++) {
        if (*t == '\n' || !*t) {
            if (cur > *longest) *longest = cur;
            cur = 0;
            if (!*t) break;
            lines++;
            continue;
        }
        cur += gfx_char_width(&font_ui, *t);
    }
    return lines;
}

// Wrap a message at spaces so no line is wider than 'maxw' pixels (lines
// already broken stay broken; a word wider than that is left whole)
#define ASK_TEXT_MAX_W  420
static void wrap_text(char *t, int maxw) {
    int w = 0, w_after_space = 0;
    char *space = NULL;
    for (char *p = t; *p; p++) {
        if (*p == '\n') { w = 0; space = NULL; continue; }
        int cw = gfx_char_width(&font_ui, *p);
        w += cw;
        if (*p == ' ') { space = p; w_after_space = w; continue; }
        if (w > maxw && space) {
            *space = '\n';
            w -= w_after_space;
            space = NULL;
        }
    }
}

void gui_ask(gui_win_t *owner, const char *title, const char *text_in, const char *const buttons[], int nb,
             void (*done)(int button, void *ctx), void *ctx) {
    char *text = gui_alloc((uint32_t)strlen(text_in) + 1);
    if (!text) { if (done) done(-1, ctx); return; }
    strcpy(text, text_in);
    wrap_text(text, ASK_TEXT_MAX_W);
    int longest, lines = text_lines(text, &longest);
    int bw[3], total = 0;
    for (int i = 0; i < nb && i < 3; i++) { bw[i] = gfx_text_width(&font_ui, buttons[i]) + 28; if (bw[i] < 80) bw[i] = 80; total += bw[i] + 8; }
    int cw = longest + 32;
    if (cw < total + 24) cw = total + 24;
    if (cw < 260) cw = 260;
    int ch = 16 + lines * (font_ui.h + 3) + 14 + 26 + 12;
    gui_win_t *w = dialog_new(owner, title, icon_about16, cw, ch);
    if (!w) { gui_free(text); if (done) done(-1, ctx); return; }
    dlg_t *d = w->data;
    d->text = text;                                         // (the wrapped copy: freed with the dialog)
    d->done_btn = done;
    d->ctx = ctx;
    int x = cw - 12;
    for (int i = (nb < 3 ? nb : 3) - 1; i >= 0; i--) {     // right to left; the first is the default
        x -= bw[i];
        gw_t *b = gw_add(&d->form, GW_BUTTON, x, ch - 26 - 12, bw[i], 26, buttons[i]);
        if (!b) continue;
        b->user = (void *)(intptr_t)i;
        b->on_click = btn_pressed;
        b->primary = i == 0;
        x -= 8;
    }
    w->paint = dlg_paint;
    w->event = dlg_event;
    w->destroy = dlg_destroy;
    gui_window_repaint(w);
}

void gui_message(const char *title, const char *text) {
    static const char *const ok[] = { "OK" };
    gui_ask(NULL, title, text, ok, 1, NULL, NULL);
}

void gui_ask_placed(gui_win_t *owner, const char *title, const char *text, const char *const buttons[], int nb,
                    void (*done)(int button, void *ctx), void *ctx) {
    place_next = true;
    gui_ask(owner, title, text, buttons, nb, done, ctx);
    place_next = false;
}

void gui_message_placed(const char *title, const char *text) {
    place_next = true;
    gui_message(title, text);
    place_next = false;
}

// ---- One line of text ----

static void input_finish(gui_win_t *w, bool ok) {
    dlg_t *d = w->data;
    d->finished = true;
    void (*cb)(const char *, void *) = d->done_text;
    void *ctx = d->ctx;
    char text[GW_TEXT_MAX];
    strcpy(text, d->input->text);
    gui_window_close(w);
    if (cb) cb(ok ? text : NULL, ctx);
}

static void input_ok(gw_t *g) { input_finish(win_of(g), true); }
static void input_cancel(gw_t *g) { input_finish(win_of(g), false); }

void gui_input(gui_win_t *owner, const char *title, const char *prompt, const char *initial,
               void (*done)(const char *text, void *ctx), void *ctx) {
    int cw = 340, ch = 16 + font_ui.h + 8 + 26 + 16 + 26 + 12;
    gui_win_t *w = dialog_new(owner, title, icon_notepad16, cw, ch);
    if (!w) { if (done) done(NULL, ctx); return; }
    dlg_t *d = w->data;
    d->done_text = done;
    d->ctx = ctx;
    gw_add(&d->form, GW_LABEL, 16, 14, cw - 32, font_ui.h + 2, prompt);
    d->input = gw_add(&d->form, GW_TEXT, 16, 14 + font_ui.h + 8, cw - 32, 26, initial ? initial : "");
    gw_t *ok = gw_add(&d->form, GW_BUTTON, cw - 12 - 80 - 8 - 80, ch - 38, 80, 26, "OK");
    gw_t *cancel = gw_add(&d->form, GW_BUTTON, cw - 12 - 80, ch - 38, 80, 26, "Cancel");
    if (!d->input || !ok || !cancel) { gui_window_close(w); return; }
    ok->primary = true;
    ok->on_click = input_ok;
    cancel->on_click = input_cancel;
    d->form.focus = d->input;
    // Select the name without its extension, as when renaming in Windows
    const char *dot = strrchr(d->input->text, '.');
    d->input->anchor = 0;
    d->input->cur = (dot && dot != d->input->text) ? (int)(dot - d->input->text) : d->input->len;
    w->paint = dlg_paint;
    w->event = dlg_event;
    w->destroy = dlg_destroy;
    gui_window_repaint(w);
}

// ---- A new password, typed twice ----

static void pw_finish(gui_win_t *w, bool ok) {
    dlg_t *d = w->data;
    if (ok && strcmp(d->input->text, d->input2->text) != 0) {
        gw_set_text(d->note, "They don't match. Type it again in both.");
        gw_set_text(d->input, "");
        gw_set_text(d->input2, "");
        gw_focus(d->input);
        gui_window_repaint(w);
        return;
    }
    d->finished = true;
    void (*cb)(const char *, void *) = d->done_text;
    void *ctx = d->ctx;
    char text[GW_TEXT_MAX];
    strcpy(text, d->input->text);
    gui_window_close(w);                                    // (clears the boxes)
    if (cb) cb(ok ? text : NULL, ctx);
    memset(text, 0, sizeof text);
}

static void pw_ok(gw_t *g) { pw_finish(win_of(g), true); }
static void pw_cancel(gw_t *g) { pw_finish(win_of(g), false); }

void gui_password(gui_win_t *owner, const char *title, const char *text,
                  void (*done)(const char *password, void *ctx), void *ctx) {
    int longest, lines = text_lines(text, &longest);
    int cw = longest + 32 < 360 ? 360 : longest + 32;
    int top = 16 + lines * (font_ui.h + 3) + 8;
    int ch = top + 2 * 34 + font_ui.h + 12 + 26 + 12;
    gui_win_t *w = dialog_new(owner, title, icon_settings16, cw, ch);
    if (!w) { if (done) done(NULL, ctx); return; }
    dlg_t *d = w->data;
    d->text = gui_alloc((uint32_t)strlen(text) + 1);
    if (d->text) strcpy(d->text, text);
    d->done_text = done;
    d->ctx = ctx;
    gw_add(&d->form, GW_LABEL, 16, top + 5, 100, font_ui.h + 2, "Password");
    d->input = gw_add(&d->form, GW_TEXT, 120, top, cw - 136, 26, "");
    gw_add(&d->form, GW_LABEL, 16, top + 34 + 5, 100, font_ui.h + 2, "Again");
    d->input2 = gw_add(&d->form, GW_TEXT, 120, top + 34, cw - 136, 26, "");
    d->note = gw_add(&d->form, GW_LABEL, 16, top + 68 + 2, cw - 32, font_ui.h + 2, "");
    gw_t *ok = gw_add(&d->form, GW_BUTTON, cw - 12 - 80 - 8 - 80, ch - 38, 80, 26, "OK");
    gw_t *cancel = gw_add(&d->form, GW_BUTTON, cw - 12 - 80, ch - 38, 80, 26, "Cancel");
    if (!d->input || !d->input2 || !d->note || !ok || !cancel) { gui_window_close(w); return; }
    d->input->password = d->input2->password = true;
    ok->primary = true;
    ok->on_click = pw_ok;
    cancel->on_click = pw_cancel;
    d->form.focus = d->input;
    w->paint = dlg_paint;
    w->event = dlg_event;
    w->destroy = dlg_destroy;
    gui_window_repaint(w);
}

// ---- Open / Save as ----

#define FD_W        480
#define FD_H        320
#define FD_PLACES_W 104

static const char *fd_cell(gw_t *g, int row, int col, const uint8_t **icon) {
    dlg_t *d = win_of(g)->data;
    static char buf[24];
    gui_dirent_t *e = &d->dir.e[row];
    bool dir = e->attr & AM_DIR;
    if (col == 0) { *icon = dir ? icon_folder16 : icon_notepad16; return gui_dir_name(&d->dir, row); }
    if (dir) return "";
    gui_size_text(buf, sizeof buf, e->size);
    return buf;
}

static const char *place_path(int i) {
    static char p[12];
    if (i == 0) return "/";
    snprintf(p, sizeof p, "/thumb%d", i);
    return p;
}

static const char *place_cell(gw_t *g, int row, int col, const uint8_t **icon) {
    (void)g; (void)col;
    *icon = icon_folder16;
    static char t[12];
    if (row == 0) return "SD card";
    snprintf(t, sizeof t, "thumb%d", row);
    return t;
}

static void fd_fill_places(dlg_t *d) {
    int n = 1;
    for (int i = 1; i <= 2; i++) {
        FILINFO fi;
        if (f_stat(place_path(i), &fi) == FR_OK) n = i + 1;
    }
    d->nplaces = n;
    gw_list_set_rows(d->places, n);
    int cur = 0;
    for (int i = 1; i < n; i++) if (strncasecmp(d->folder, place_path(i), 7) == 0) cur = i;
    gw_list_select(d->places, cur, true);
}

static void fd_load(dlg_t *d) {
    gui_dir_load(&d->dir, d->folder, d->pattern, GUI_SORT_NAME, false);
    gw_list_set_rows(d->list, d->dir.n);
    d->list->top = 0;
    char shown[260];
    gui_path_show(shown, sizeof shown, d->folder);
    gw_set_text(d->where, shown);
    fd_fill_places(d);
    gw_redraw(d->list);
    gw_redraw(d->where);
    gw_redraw(d->places);
}

static void fd_finish(gui_win_t *w, const char *path) {
    dlg_t *d = w->data;
    d->finished = true;
    void (*cb)(const char *, void *) = d->done_path;
    void *ctx = d->ctx;
    char p[300];
    if (path) { strncpy(p, path, sizeof p - 1); p[sizeof p - 1] = '\0'; strncpy(last_folder, d->folder, sizeof last_folder - 1); }
    gui_window_close(w);
    if (cb) cb(path ? p : NULL, ctx);
}

static char fd_hint[96];

void gui_file_dialog_hint(const char *text) {
    strncpy(fd_hint, text ? text : "", sizeof fd_hint - 1);
}

static gui_win_t *fd_pending;
static char __uninitialized_psram("gui_dialogs") fd_pending_path[300];

static void fd_overwrite(int b, void *ctx) {
    gui_win_t *w = ctx;
    if (b == 0) fd_finish(w, fd_pending_path);
    fd_pending = NULL;
}

static void fd_ok(gw_t *g) {
    gui_win_t *w = win_of(g);
    dlg_t *d = w->data;
    const char *name = d->name->text;
    if (!name[0]) {                                         // nothing typed: open the selected folder
        int row = gw_list_selected(d->list);
        if (row >= 0 && (d->dir.e[row].attr & AM_DIR)) {
            char p[256];
            if (gui_path_join(p, sizeof p, d->folder, gui_dir_name(&d->dir, row))) { strcpy(d->folder, p); fd_load(d); }
        }
        return;
    }
    char path[300];
    if (name[0] == '\\' || name[0] == '/') {                // a whole path typed
        int k = 0;
        for (; name[k] && k < (int)sizeof path - 1; k++) path[k] = name[k] == '\\' ? '/' : name[k];
        path[k] = '\0';
    } else if (!gui_path_join(path, sizeof path, d->folder, name)) return;
    FILINFO fi;
    FRESULT r = f_stat(path, &fi);
    if (r == FR_OK && (fi.fattrib & AM_DIR)) {              // a folder: go into it
        strncpy(d->folder, path, sizeof d->folder - 1);
        gw_set_text(d->name, "");
        gw_redraw(d->name);
        fd_load(d);
        return;
    }
    if (!d->save && r != FR_OK) { gui_message("Open", "That file isn't there."); return; }
    if (d->save && r == FR_OK) {
        char q[340], shown[300];
        gui_path_show(shown, sizeof shown, path);
        snprintf(q, sizeof q, "%s is already there.\nReplace it?", shown);
        static const char *const yn[] = { "Replace", "Cancel" };
        strcpy(fd_pending_path, path);
        fd_pending = w;
        gui_ask(w, "Save as", q, yn, 2, fd_overwrite, w);
        return;
    }
    fd_finish(w, path);
}

static void fd_cancel(gw_t *g) { fd_finish(win_of(g), NULL); }

static void fd_activate(gw_t *g) {                          // double-click / Enter in the list
    dlg_t *d = win_of(g)->data;
    int row = gw_list_selected(g);
    if (row < 0) return;
    if (d->dir.e[row].attr & AM_DIR) {
        char p[256];
        if (gui_path_join(p, sizeof p, d->folder, gui_dir_name(&d->dir, row))) { strcpy(d->folder, p); fd_load(d); }
        return;
    }
    gw_set_text(d->name, gui_dir_name(&d->dir, row));
    fd_ok(d->name);
}

static void fd_select(gw_t *g) {
    dlg_t *d = win_of(g)->data;
    int row = gw_list_selected(g);
    if (row >= 0 && !(d->dir.e[row].attr & AM_DIR)) { gw_set_text(d->name, gui_dir_name(&d->dir, row)); gw_redraw(d->name); }
}

static void fd_place(gw_t *g) {
    dlg_t *d = win_of(g)->data;
    int row = gw_list_selected(g);
    if (row < 0) return;
    strcpy(d->folder, place_path(row));
    fd_load(d);
}

static void fd_up(gw_t *g) {
    dlg_t *d = win_of(g)->data;
    gui_path_up(d->folder);
    fd_load(d);
}

void gui_file_dialog(gui_win_t *owner, bool save, const char *folder, const char *name, const char *pattern,
                     void (*done)(const char *path, void *ctx), void *ctx) {
    gui_win_t *w = dialog_new(owner, save ? "Save as" : "Open", icon_folder16, FD_W, FD_H);
    if (!w) { if (done) done(NULL, ctx); return; }
    dlg_t *d = w->data;
    d->form.bg = GUI_C_FACE;
    d->save = save;
    d->done_path = done;
    d->ctx = ctx;
    strncpy(d->folder, folder ? folder : last_folder, sizeof d->folder - 1);
    if (pattern) strncpy(d->pattern, pattern, sizeof d->pattern - 1);
    FILINFO fi;
    if (strcmp(d->folder, "/") != 0 && (f_stat(d->folder, &fi) != FR_OK || !(fi.fattrib & AM_DIR))) strcpy(d->folder, "/");

    gw_t *up = gw_add(&d->form, GW_BUTTON, 8, 8, 60, 24, "Up");
    d->where = gw_add(&d->form, GW_LABEL, 76, 8, FD_W - 84, 24, "");
    d->places = gw_add(&d->form, GW_LIST, 8, 40, FD_PLACES_W, FD_H - 40 - 80, NULL);
    d->list = gw_add(&d->form, GW_LIST, 8 + FD_PLACES_W + 8, 40, FD_W - FD_PLACES_W - 24, FD_H - 40 - 80, NULL);
    gw_add(&d->form, GW_LABEL, 8, FD_H - 70, 70, 24, "File name:");
    d->name = gw_add(&d->form, GW_TEXT, 80, FD_H - 70, FD_W - 88, 24, name ? name : "");
    // Which files: the caller's words, or the pattern's endings
    char types[96] = "";
    if (fd_hint[0]) strcpy(types, fd_hint);
    else if (pattern && pattern[0]) {
        strcpy(types, "Showing:");
        for (const char *p = pattern; *p; ) {
            const char *dot = strchr(p, '.');
            const char *end = strchr(p, ';');
            if (!end) end = p + strlen(p);
            if (dot && dot < end && strlen(types) + (size_t)(end - dot) + 2 < sizeof types) {
                strcat(types, " ");
                strncat(types, dot, (size_t)(end - dot));
            }
            p = *end ? end + 1 : end;
        }
        strcat(types, " files");
    }
    fd_hint[0] = '\0';                                     // (a hint is for one dialog)
    if (types[0]) gw_add(&d->form, GW_LABEL, 8, FD_H - 34, FD_W - 8 - 2 * 88 - 16, 22, types);
    gw_t *ok = gw_add(&d->form, GW_BUTTON, FD_W - 8 - 80 - 8 - 80, FD_H - 36, 80, 26, save ? "Save" : "Open");
    gw_t *cancel = gw_add(&d->form, GW_BUTTON, FD_W - 8 - 80, FD_H - 36, 80, 26, "Cancel");
    if (!up || !d->where || !d->places || !d->list || !d->name || !ok || !cancel ||
        !gw_list_setup(d->list, DIR_CAP) || !gw_list_setup(d->places, 3)) {
        gui_window_close(w);
        return;
    }
    up->on_click = fd_up;
    d->places->ncols = 1;
    d->places->cols[0] = (gw_col_t){ "Places", 0, false };
    d->places->cell = place_cell;
    d->places->on_change = fd_place;
    d->list->ncols = 2;
    d->list->cols[0] = (gw_col_t){ "Name", 250, false };
    d->list->cols[1] = (gw_col_t){ "Size", 0, true };
    d->list->cell = fd_cell;
    d->list->on_click = fd_activate;
    d->list->on_change = fd_select;
    ok->primary = true;
    ok->on_click = fd_ok;
    cancel->on_click = fd_cancel;
    d->form.focus = save ? d->name : d->list;
    if (save) { d->name->anchor = 0; const char *dot = strrchr(d->name->text, '.'); d->name->cur = dot ? (int)(dot - d->name->text) : d->name->len; }
    w->paint = dlg_paint;
    w->event = dlg_event;
    w->destroy = dlg_destroy;
    fd_load(d);
    gui_window_repaint(w);
}
