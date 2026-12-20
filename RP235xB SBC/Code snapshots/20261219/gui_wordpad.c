// shredx WordPad: documents with formatting, kept as RTF (Rich Text Format),
// which WordPad, Word and LibreOffice on a PC open, and the PC's RTF opens
// here (what this can show of it). Plain .txt files open and save too.
//
// The document is three arrays side by side, in PSRAM: the characters (ASCII,
// each paragraph ended by '\n', and the document always ending with one), a
// style for each character (font, size, bold, italic, underline, strikeout,
// color: 16 bits) and, at each '\n', its paragraph's settings (alignment,
// list, indent). Undo keeps each change as "this stretch (with its styles)
// became that"; a change of style is one too.
//
// Fonts are shredx's own: DejaVu Sans (11, 14, 17 and 20 px, regular and
// bold) and a monospace one (Spleen 12 px, DejaVu Sans Mono 14 to 20 px).
// Italic is drawn slanted; bold monospace twice, a pixel apart. In RTF the
// sizes are 9, 11, 13 and 15 points, Sans is Arial and Mono Courier New.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdarg.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "gui_widgets.h"
#include "keyboard.h"
#include "video.h"
#ifndef GUI_HOST
#include "pico/platform/sections.h"
#define WP_PSRAM __uninitialized_psram("wordpad")      // (internal RAM is scarce: shredx needs it)
#else
#define WP_PSRAM
#endif

#define WP_W        560
#define WP_H        380
#define TEXT_CAP    (256 * 1024)            // characters (and as many styles and paragraph bytes)
#define ROWS_CAP    16384
#define MENU_H      22
#define TOOL_H      26
#define STATUS_H    20
#define MARGIN      12
#define INDENT_W    24                      // each indent step
#define LIST_W      18                      // room for a bullet or a number
#define INDENT_MAX  6
#define UNDO_POOL   (192 * 1024)
#define UNDO_MAX    1024
#define TAB_SPACES  4

// ---- A character's style (16 bits) ----
#define ST_SIZE     0x0003                  // 0..3: 11, 14, 17, 20 px (9, 11, 13, 15 pt)
#define ST_MONO     0x0004
#define ST_BOLD     0x0008
#define ST_ITALIC   0x0010
#define ST_UNDER    0x0020
#define ST_STRIKE   0x0040
#define ST_COLOR_SH 8                       // bits 8..11: one of the 16 colors
#define ST_COLOR    (0xF << ST_COLOR_SH)
#define ST_DEFAULT  1                       // Sans 14 px (11 pt), black

// ---- A paragraph's settings (at its '\n', 8 bits) ----
#define PA_ALIGN    0x03                    // 0 left, 1 center, 2 right
#define PA_LIST_SH  2
#define PA_LIST     (3 << PA_LIST_SH)       // 0 none, 1 bullets, 2 numbers
#define PA_IND_SH   4
#define PA_INDENT   (7 << PA_IND_SH)        // 0..INDENT_MAX steps
enum { AL_LEFT, AL_CENTER, AL_RIGHT };
enum { LS_NONE, LS_BULLET, LS_NUMBER };

static const int size_pt[4] = { 9, 11, 13, 15 };
static const char *const size_name[4] = { "9", "11", "13", "15" };

// The 16 colors: what they look like here, and as RGB in RTF
static const struct { uint8_t r, g, b; const char *name; } colors[16] = {
    { 0, 0, 0, "Black" },       { 109, 109, 109, "Gray" },   { 182, 182, 182, "Silver" }, { 182, 0, 0, "Dark red" },
    { 255, 0, 0, "Red" },       { 255, 146, 0, "Orange" },   { 182, 146, 0, "Gold" },     { 0, 128, 0, "Green" },
    { 0, 182, 0, "Lime" },      { 0, 128, 128, "Teal" },     { 0, 0, 255, "Blue" },       { 0, 0, 128, "Navy" },
    { 128, 0, 128, "Purple" },  { 219, 0, 219, "Magenta" },  { 128, 73, 0, "Brown" },     { 255, 255, 255, "White" },
};
static uint8_t color_px(int i) { return VIDEO_RGB(colors[i].r, colors[i].g, colors[i].b); }

typedef struct {
    int pos, del, ins;                      // at pos, del characters became ins
    uint32_t off;                           // in the pool: the old (chars, styles, paras), then the new
    int cur, anchor;                        // before
    uint16_t group;
    uint8_t kind;
} wundo_t;
enum { K_OTHER, K_TYPE, K_BACK, K_DEL };

typedef struct {                            // a row on the screen
    int start, end;                         // characters [start, end) (end: before a '\n')
    int y, h, base;                         // top (in the document), height, baseline from the top
    int x0;                                 // where its first character goes
    int number;                             // a numbered paragraph's first row: its number (0: none)
    bool first;                             // the paragraph's first row (where a bullet or number goes)
} row_t;

typedef struct {
    gw_form_t form;
    gw_t *menubar;
    char *text;
    uint16_t *sty;
    uint8_t *para;
    int len;                                // characters, the last '\n' included
    row_t *rows;
    int nrows, doc_h;
    int cur, anchor;
    int scroll;                             // pixels from the top shown at the top
    int want_x;                             // for up / down (-1: none yet)
    uint16_t pend_style;                    // the style the next typed character gets
    bool pend_set;                          // (set by the toolbar with nothing selected)
    bool modified, selecting, thumb_drag, plain;
    int thumb_off;
    char path[256];
    int pending;                            // after "Save changes?": 0 close, 1 new, 2 open
    wundo_t *u;
    uint8_t *upool;
    int nu, uhead;
    uint32_t upool_len;
    uint16_t ugroup;
    int saved_at;
    uint8_t kind;
    bool hold_group;
    int tool_hot, tool_down;                // the toolbar button under the pointer / held
} wp_t;

static gui_win_t *menu_win;
static char find_text[96], repl_text[96];   // (small: SRAM)
static gui_win_t *find_win;                 // (the window a Find / Replace box is for)

// ---------------------------------------------------------------------------
// Fonts
// ---------------------------------------------------------------------------

static const gfx_font_t *font_of(uint16_t st) {
    static const gfx_font_t *const sans[4] = { &font_ui, &font_ui14, &font_ui17, &font_ui20 };
    static const gfx_font_t *const bold[4] = { &font_ui_bold, &font_ui14_bold, &font_ui17_bold, &font_ui20_bold };
    static const gfx_font_t *const mono[4] = { &font_term, &font_mono14, &font_mono17, &font_mono20 };
    int s = st & ST_SIZE;
    if (st & ST_MONO) return mono[s];
    return (st & ST_BOLD) ? bold[s] : sans[s];
}

static int glyph_index(const gfx_font_t *f, char c) {
    unsigned i = (unsigned char)c - f->first;
    return i < f->count ? (int)i : '?' - f->first;
}

static int char_w(uint16_t st, char c) {
    const gfx_font_t *f = font_of(st);
    if (c == '\t') c = ' ';
    return f->fixed ? f->fixed : f->adv[glyph_index(f, c)];
}

// One character, its style's way: slanted for italic, twice for monospace bold
static void draw_glyph(const gfx_surf_t *s, int x, int y, uint16_t st, char c, uint8_t fg) {
    const gfx_font_t *f = font_of(st);
    if (c == '\t') return;
    int gi = glyph_index(f, c);
    const uint16_t *rows = f->rows ? f->rows + gi * f->h : NULL;
    const uint32_t *rows32 = f->rows32 ? f->rows32 + gi * f->h : NULL;
    int wmax = rows32 ? 32 : 16;
    bool fake_bold = (st & ST_BOLD) && (st & ST_MONO);
    for (int r = 0; r < f->h; r++) {
        int py = y + r;
        if ((unsigned)py >= (unsigned)s->h) continue;
        uint32_t bits = rows32 ? rows32[r] : (uint32_t)rows[r] << 16;
        if (!bits) continue;
        int slant = (st & ST_ITALIC) ? (f->baseline - r) / 4 : 0;   // (the top leans right)
        uint8_t *dp = s->px + py * s->stride;
        for (int b = 0; b < wmax; b++) {
            if (!(bits & (0x80000000u >> b))) continue;
            int px = x + b + slant;
            if ((unsigned)px < (unsigned)s->w) dp[px] = fg;
            if (fake_bold && (unsigned)(px + 1) < (unsigned)s->w) dp[px + 1] = fg;
        }
    }
}

// ---------------------------------------------------------------------------
// The document
// ---------------------------------------------------------------------------

// Scratch for changes made a piece at a time (PSRAM)
static char WP_PSRAM tt_buf[512];
static uint16_t WP_PSRAM ss_buf[512];
static uint8_t WP_PSRAM pp_buf[512];

static int sel_a(wp_t *d) { return d->anchor < d->cur ? d->anchor : d->cur; }
static int sel_b(wp_t *d) { return d->anchor < d->cur ? d->cur : d->anchor; }

static int para_end(wp_t *d, int pos) {         // its '\n'
    while (pos < d->len - 1 && d->text[pos] != '\n') pos++;
    return pos;
}
static int para_begin(wp_t *d, int pos) {
    while (pos > 0 && d->text[pos - 1] != '\n') pos--;
    return pos;
}

// The style for what's typed at pos: the character before it's (or after, at a paragraph's start)
static uint16_t style_at(wp_t *d, int pos) {
    if (pos > 0 && d->text[pos - 1] != '\n') return d->sty[pos - 1];
    return d->sty[pos < d->len ? pos : d->len - 1];
}

static void raw_replace(wp_t *d, int a, int b, const char *t, const void *s, const uint8_t *p, int k) {
    int tail = d->len - b;
    memmove(d->text + a + k, d->text + b, (size_t)tail);
    memmove(d->sty + a + k, d->sty + b, (size_t)tail * sizeof d->sty[0]);
    memmove(d->para + a + k, d->para + b, (size_t)tail);
    if (k) {
        memcpy(d->text + a, t, (size_t)k);
        memcpy(d->sty + a, s, (size_t)k * sizeof d->sty[0]);
        memcpy(d->para + a, p, (size_t)k);
    }
    d->len += k - (b - a);
}

// ---- Undo ----

#define REC(n) ((uint32_t)(n) * 4u)              // pool bytes for n characters (char + 2 style + para)

static void undo_clear(wp_t *d) { d->nu = d->uhead = 0; d->upool_len = 0; d->saved_at = 0; }

static void pool_put(uint8_t *at, const char *t, const void *s, const uint8_t *p, int n) {
    memcpy(at, t, (size_t)n);
    memcpy(at + n, s, (size_t)n * 2);
    memcpy(at + 3 * n, p, (size_t)n);
}

static void undo_drop_oldest(wp_t *d) {
    uint32_t sz = REC(d->u[0].del) + REC(d->u[0].ins);
    memmove(d->upool, d->upool + sz, d->upool_len - sz);
    d->upool_len -= sz;
    memmove(&d->u[0], &d->u[1], sizeof d->u[0] * (size_t)(d->nu - 1));
    d->nu--;
    for (int i = 0; i < d->nu; i++) d->u[i].off -= sz;
    d->uhead--;
    d->saved_at = d->saved_at > 0 ? d->saved_at - 1 : -1;
}

static bool is_gap(char c) { return c == ' ' || c == '\n' || c == '\t'; }

static void undo_note(wp_t *d, int a, int b, const char *t, const uint16_t *s, const uint8_t *p, int k) {
    if (!d->u) return;
    if (d->nu > d->uhead) {
        d->nu = d->uhead;
        d->upool_len = d->nu ? d->u[d->nu - 1].off + REC(d->u[d->nu - 1].del) + REC(d->u[d->nu - 1].ins) : 0;
        if (d->saved_at > d->uhead) d->saved_at = -1;
    }
    int del = b - a;
    wundo_t *l = d->nu ? &d->u[d->nu - 1] : NULL;
    bool same = l && d->uhead == d->nu && d->uhead != d->saved_at && l->kind == d->kind && !d->hold_group;
    // Typing on: a character at the end of the last typed run (in one go, a word at most)
    if (same && d->kind == K_TYPE && del == 0 && k == 1 && l->del == 0 && a == l->pos + l->ins &&
        !(is_gap(d->text[a - 1]) && !is_gap(t[0])) && d->upool_len + REC(1) <= UNDO_POOL) {
        // (the new run's arrays grow by one: move its styles and paras along)
        uint8_t *r = d->upool + l->off;
        int n = l->ins;
        memmove(r + 3 * (n + 1), r + 3 * n, (size_t)n);         // paras
        memmove(r + n + 1, r + n, (size_t)n * 2);               // styles
        r[n] = (uint8_t)t[0];
        memcpy(r + (n + 1) + 2 * n, &s[0], 2);
        r[3 * (n + 1) + n] = p[0];
        l->ins++;
        d->upool_len += REC(1);
        return;
    }
    uint32_t need = REC(del) + REC(k);
    if (need > UNDO_POOL) { undo_clear(d); d->saved_at = -1; return; }
    while (d->nu && (d->nu >= UNDO_MAX || d->upool_len + need > UNDO_POOL)) undo_drop_oldest(d);
    wundo_t *e = &d->u[d->nu++];
    e->pos = a; e->del = del; e->ins = k;
    e->off = d->upool_len;
    e->cur = d->cur; e->anchor = d->anchor;
    e->kind = d->kind;
    if (!d->hold_group || d->nu == 1) d->ugroup++;          // (held: one step with the change before)
    e->group = d->ugroup;
    pool_put(d->upool + e->off, d->text + a, d->sty + a, d->para + a, del);
    pool_put(d->upool + e->off + REC(del), t, s, p, k);
    d->upool_len += need;
    d->uhead = d->nu;
}

// The one way the document changes: [a, b) becomes k characters (kept for undo)
static int replace(wp_t *d, int a, int b, const char *t, const uint16_t *s, const uint8_t *p, int k) {
    if (b > d->len - 1 && !(k > 0 && t[k - 1] == '\n')) b = d->len - 1;   // (the last '\n' stays, or is replaced by one)
    if (a > b) a = b;
    if (d->len - (b - a) + k > TEXT_CAP) k = TEXT_CAP - (d->len - (b - a));
    if (k < 0) k = 0;
    undo_note(d, a, b, t, s, p, k);
    raw_replace(d, a, b, t, s, p, k);
    d->modified = true;
    return k;
}

static void undo_apply(wp_t *d, wundo_t *e, bool redo) {
    uint8_t *r = d->upool + e->off;
    uint8_t *from = redo ? r + REC(e->del) : r;
    int n_new = redo ? e->ins : e->del, n_old = redo ? e->del : e->ins;
    raw_replace(d, e->pos, e->pos + n_old, (const char *)from, from + n_new, from + 3 * n_new, n_new);
}

static bool undo(wp_t *d) {
    if (!d->uhead) return false;
    uint16_t g = d->u[d->uhead - 1].group;
    while (d->uhead && d->u[d->uhead - 1].group == g) {
        wundo_t *e = &d->u[--d->uhead];
        undo_apply(d, e, false);
        d->cur = e->cur; d->anchor = e->anchor;
    }
    d->modified = d->uhead != d->saved_at;
    return true;
}

static bool redo(wp_t *d) {
    if (d->uhead >= d->nu) return false;
    uint16_t g = d->u[d->uhead].group;
    while (d->uhead < d->nu && d->u[d->uhead].group == g) {
        wundo_t *e = &d->u[d->uhead++];
        undo_apply(d, e, true);
        d->cur = d->anchor = e->pos + e->ins;
    }
    d->modified = d->uhead != d->saved_at;
    return true;
}

// Typing or pasting plain text at the selection: in the style there
static void insert_plain(wp_t *d, const char *t, int k, uint16_t st) {
    uint16_t *ss = ss_buf;
    uint8_t *pp = pp_buf;
    int a = sel_a(d), b = sel_b(d);
    uint8_t para_here = d->para[para_end(d, a)];
    // (a long paste: in pieces, all one undo step)
    bool held = d->hold_group;
    int done = 0;
    while (done < k || (k == 0 && a != b)) {
        int n = k - done > 512 ? 512 : k - done;
        for (int i = 0; i < n; i++) { ss[i] = st; pp[i] = para_here; }
        int put = replace(d, a, b, t + done, ss, pp, n);
        a += put;
        b = a;
        done += n;
        if (put < n || !n) break;
        d->hold_group = true;
    }
    d->hold_group = held;
    d->cur = d->anchor = a;
}

// A style change over [a, b): set (or clear) bits, or set a field
static void restyle(wp_t *d, int a, int b, uint16_t mask, uint16_t val) {
    if (b <= a) return;
    char *tt = tt_buf;
    uint16_t *ss = ss_buf;
    uint8_t *pp = pp_buf;
    bool held = d->hold_group;
    int c0 = d->cur, a0 = d->anchor;
    for (int at = a; at < b; ) {
        int n = b - at > 512 ? 512 : b - at;
        memcpy(tt, d->text + at, (size_t)n);
        memcpy(pp, d->para + at, (size_t)n);
        for (int i = 0; i < n; i++) ss[i] = (uint16_t)((d->sty[at + i] & ~mask) | (val & mask));
        replace(d, at, at + n, tt, ss, pp, n);
        d->hold_group = true;
        at += n;
    }
    d->hold_group = held;
    d->cur = c0; d->anchor = a0;
}

// Paragraph settings over the paragraphs [a, b) touches
static void repara(wp_t *d, int a, int b, uint8_t mask, uint8_t val, int indent_by) {
    bool held = d->hold_group;
    int c0 = d->cur, a0 = d->anchor;
    for (int e = para_end(d, a); ; e = para_end(d, e + 1)) {
        uint8_t p = d->para[e];
        if (indent_by) {
            int ind = (p & PA_INDENT) >> PA_IND_SH;
            ind += indent_by;
            if (ind < 0) ind = 0;
            if (ind > INDENT_MAX) ind = INDENT_MAX;
            p = (uint8_t)((p & ~PA_INDENT) | (ind << PA_IND_SH));
        } else p = (uint8_t)((p & ~mask) | (val & mask));
        if (p != d->para[e]) {
            char c = '\n';
            uint16_t s = d->sty[e];
            replace(d, e, e + 1, &c, &s, &p, 1);
            d->hold_group = true;
        }
        if (e >= b || e >= d->len - 1) break;
    }
    d->hold_group = held;
    d->cur = c0; d->anchor = a0;
}

// ---------------------------------------------------------------------------
// Layout: the paragraphs broken into rows the window's width
// ---------------------------------------------------------------------------

static gfx_rect_t text_area(gui_win_t *w) {
    int top = MENU_H + TOOL_H;
    return gfx_rect(0, top, w->client.w - GW_SCROLL_W, w->client.h - top - STATUS_H);
}

static int para_left(uint8_t p) { return MARGIN + ((p & PA_INDENT) >> PA_IND_SH) * INDENT_W + (((p & PA_LIST) >> PA_LIST_SH) ? LIST_W : 0); }

static void add_row(wp_t *d, int start, int end, int y, int h, int base, int x0, bool first, int number) {
    if (d->nrows >= ROWS_CAP) return;
    row_t *r = &d->rows[d->nrows++];
    r->start = start; r->end = end; r->y = y; r->h = h; r->base = base; r->x0 = x0;
    r->first = first; r->number = number;
}

static void layout(gui_win_t *w) {
    wp_t *d = w->data;
    int width = text_area(w).w - MARGIN;            // (the right margin)
    d->nrows = 0;
    int y = 4, number = 0, last_list_indent = -1;
    for (int ps = 0; ps < d->len; ) {
        int pe = para_end(d, ps);
        uint8_t p = d->para[pe];
        int left = para_left(p), room = width - left;
        if (room < 40) room = 40;
        int list = (p & PA_LIST) >> PA_LIST_SH, ind = (p & PA_INDENT) >> PA_IND_SH;
        if (list == LS_NUMBER) { number = (last_list_indent == ind) ? number + 1 : 1; last_list_indent = ind; }
        else last_list_indent = -1;
        bool first = true;
        int i = ps;
        do {                                        // one row: as many words as fit
            int x = 0, brk = -1, rs = i, h = 0, base = 0;
            while (i < pe) {
                char c = d->text[i];
                int cw = c == '\t' ? char_w(d->sty[i], ' ') * TAB_SPACES : char_w(d->sty[i], c);
                if (x + cw > room && i > rs && c != ' ') {
                    if (brk > rs) i = brk;          // (back to after the last space)
                    break;
                }
                x += cw;
                if (c == ' ') brk = i + 1;
                i++;
            }
            for (int k = rs; k < (i > rs ? i : rs + 1) && k <= pe; k++) {
                const gfx_font_t *f = font_of(d->sty[k]);
                if (f->baseline > base) base = f->baseline;
                if (f->h - f->baseline > h) h = f->h - f->baseline;
            }
            int rh = base + h + 2;
            int xw = 0;
            for (int k = rs; k < i; k++) xw += d->text[k] == '\t' ? char_w(d->sty[k], ' ') * TAB_SPACES : char_w(d->sty[k], d->text[k]);
            int trail = 0;                          // (spaces at a row's end don't count for centring)
            for (int k = i - 1; k >= rs && d->text[k] == ' '; k--) trail += char_w(d->sty[k], ' ');
            int x0 = left;
            if ((p & PA_ALIGN) == AL_CENTER) x0 = left + (room - (xw - trail)) / 2;
            else if ((p & PA_ALIGN) == AL_RIGHT) x0 = left + room - (xw - trail);
            if (x0 < left) x0 = left;
            add_row(d, rs, i, y, rh, base, x0, first, list == LS_NUMBER && first ? number : 0);
            y += rh;
            first = false;
        } while (i < pe && d->nrows < ROWS_CAP);
        ps = pe + 1;
        y += 2;                                     // (a little between paragraphs)
    }
    d->doc_h = y + 4;
}

static int row_of(wp_t *d, int pos) {               // the row a position is shown in
    int lo = 0, hi = d->nrows - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (d->rows[mid].start <= pos) lo = mid; else hi = mid - 1;
    }
    return lo;
}

static int x_of(wp_t *d, int row, int pos) {
    row_t *r = &d->rows[row];
    int x = r->x0;
    for (int k = r->start; k < pos && k < r->end; k++) x += d->text[k] == '\t' ? char_w(d->sty[k], ' ') * TAB_SPACES : char_w(d->sty[k], d->text[k]);
    return x;
}

static int pos_in_row(wp_t *d, int row, int x) {
    row_t *r = &d->rows[row];
    int cx = r->x0, k = r->start;
    for (; k < r->end; k++) {
        int cw = d->text[k] == '\t' ? char_w(d->sty[k], ' ') * TAB_SPACES : char_w(d->sty[k], d->text[k]);
        if (x < cx + cw / 2) break;
        cx += cw;
    }
    if (k == r->end && row + 1 < d->nrows && d->rows[row + 1].start == r->end && r->end > r->start && d->text[r->end - 1] == ' ')
        k = r->end - 1;                             // (a wrapped row: before its last space, not on the next row)
    return k;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void draw_doc(gui_win_t *w) {
    wp_t *d = w->data;
    gfx_rect_t ta = text_area(w);
    gfx_surf_t s = gfx_sub(&w->client, ta.x, ta.y, ta.w, ta.h);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    int a = sel_a(d), b = sel_b(d);
    bool active = gui_window_active(w);
    uint8_t sel_c = active ? GUI_C_SELECT : VIDEO_RGB(219, 219, 255);
    int first = 0;
    { int lo = 0, hi = d->nrows - 1; while (lo < hi) { int m = (lo + hi + 1) / 2; if (d->rows[m].y <= d->scroll) lo = m; else hi = m - 1; } first = lo; }
    int cur_row = row_of(d, d->cur);
    for (int ri = first; ri < d->nrows; ri++) {
        row_t *r = &d->rows[ri];
        int y = r->y - d->scroll;
        if (y >= s.h) break;
        if (y + r->h < 0) continue;
        int pe = para_end(d, r->start);
        uint8_t p = d->para[pe];
        if (r->first) {                             // a bullet or a number
            int list = (p & PA_LIST) >> PA_LIST_SH;
            uint16_t st = d->sty[r->start];
            const gfx_font_t *f = font_of(st);
            int lx = para_left(p) - LIST_W;
            if (list == LS_BULLET) {
                int cy = y + r->base - f->baseline / 3 - 1, rr = f->h >= 17 ? 3 : 2;
                gfx_fill(&s, lx + 4, cy - rr, rr * 2, rr * 2, color_px((st & ST_COLOR) >> ST_COLOR_SH));
            } else if (list == LS_NUMBER && r->number) {
                char num[8];
                snprintf(num, sizeof num, "%d.", r->number);
                int nx = lx;
                for (const char *c = num; *c; c++) { draw_glyph(&s, nx, y + r->base - f->baseline, st & ~(ST_UNDER | ST_STRIKE), *c, color_px((st & ST_COLOR) >> ST_COLOR_SH)); nx += char_w(st, *c); }
            }
        }
        int x = r->x0;
        for (int k = r->start; k <= r->end; k++) {
            bool selected = k >= a && k < b;
            if (k == r->end) {                      // (a selected paragraph end shows as a sliver)
                if (selected && d->text[k] == '\n') gfx_fill(&s, x, y, 5, r->h, sel_c);
                break;
            }
            char c = d->text[k];
            uint16_t st = d->sty[k];
            int cw = c == '\t' ? char_w(st, ' ') * TAB_SPACES : char_w(st, c);
            if (selected) gfx_fill(&s, x, y, cw, r->h, sel_c);
            const gfx_font_t *f = font_of(st);
            uint8_t fg = color_px((st & ST_COLOR) >> ST_COLOR_SH);
            if (fg == 0xFF && !selected) fg = 0xFF;
            draw_glyph(&s, x, y + r->base - f->baseline, st, c, fg);
            if (st & ST_UNDER) gfx_hline(&s, x, y + r->base + 1, cw, fg);
            if (st & ST_STRIKE) gfx_hline(&s, x, y + r->base - f->baseline / 3, cw, fg);
            x += cw;
        }
        if (ri == cur_row && active) {
            int cx = x_of(d, ri, d->cur);
            gfx_vline(&s, cx, y, r->h, GUI_C_TEXT);
        }
    }
    gfx_surf_t sb = gfx_sub(&w->client, w->client.w - GW_SCROLL_W, ta.y, GW_SCROLL_W, ta.h);
    gw_vscroll_paint(&sb, 0, 0, sb.h, d->doc_h, ta.h, d->scroll);
    gui_dirty(w, gfx_rect(0, ta.y, w->client.w, ta.h));
}

// ---- The toolbar ----

enum { T_FONT, T_SMALLER, T_SIZE, T_BIGGER, T_BOLD, T_ITALIC, T_UNDER, T_STRIKE, T_COLOR,
       T_LEFT, T_CENTER, T_RIGHT, T_BULLETS, T_NUMBERS, T_OUTDENT, T_INDENT, NTOOLS };
static const uint8_t tool_w[NTOOLS] = { 44, 18, 24, 18, 22, 22, 22, 22, 30, 22, 22, 22, 22, 22, 22, 22 };
static const uint8_t tool_gap[NTOOLS] = { 0, 4, 0, 0, 6, 0, 0, 0, 0, 6, 0, 0, 6, 0, 6, 0 };     // (space before it)
static const char *const tool_tip[NTOOLS] = {
    "Font: Sans or Mono", "Smaller", "Text size (points)", "Bigger", "Bold (Ctrl+B)", "Italic (Ctrl+I)", "Underline (Ctrl+U)",
    "Strikeout", "Text color", "Align left (Ctrl+L)", "Center (Ctrl+E)", "Align right (Ctrl+R)", "Bullets",
    "Numbering", "Indent less", "Indent more" };

static int tool_x(int t) {
    int x = 6;
    for (int i = 0; i < t; i++) x += tool_w[i] + 2 + tool_gap[i + 1];
    return x + tool_gap[0];
}

static int tool_at(int mx, int my) {
    if (my < MENU_H + 2 || my >= MENU_H + TOOL_H - 2) return -1;
    for (int t = 0; t < NTOOLS; t++) if (mx >= tool_x(t) && mx < tool_x(t) + tool_w[t]) return t;
    return -1;
}

// The style shown on the toolbar: what's typed next, or where the selection starts
static uint16_t shown_style(wp_t *d) {
    if (d->pend_set && sel_a(d) == sel_b(d)) return d->pend_style;
    if (sel_a(d) != sel_b(d)) return d->sty[sel_a(d)];
    return style_at(d, d->cur);
}

static void draw_tools(gui_win_t *w) {
    wp_t *d = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, MENU_H, w->client.w, TOOL_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    gfx_hline(&s, 0, s.h - 1, s.w, VIDEO_RGB(146, 146, 170));
    uint16_t st = shown_style(d);
    uint8_t p = d->para[para_end(d, d->cur)];
    for (int t = 0; t < NTOOLS; t++) {
        int x = tool_x(t), y = 3, bw = tool_w[t], bh = TOOL_H - 7;
        bool on = (t == T_BOLD && (st & ST_BOLD)) || (t == T_ITALIC && (st & ST_ITALIC)) || (t == T_UNDER && (st & ST_UNDER)) ||
                  (t == T_STRIKE && (st & ST_STRIKE)) || (t == T_LEFT && (p & PA_ALIGN) == AL_LEFT) ||
                  (t == T_CENTER && (p & PA_ALIGN) == AL_CENTER) || (t == T_RIGHT && (p & PA_ALIGN) == AL_RIGHT) ||
                  (t == T_BULLETS && ((p & PA_LIST) >> PA_LIST_SH) == LS_BULLET) || (t == T_NUMBERS && ((p & PA_LIST) >> PA_LIST_SH) == LS_NUMBER);
        bool down = t == d->tool_down, hot = t == d->tool_hot;
        uint8_t bg = down || on ? GUI_C_SELECT : hot ? 0xFF : GUI_C_FACE;
        gfx_fill(&s, x, y, bw, bh, bg);
        if (on || hot || down || t == T_FONT || t == T_SIZE) gfx_frame(&s, x, y, bw, bh, VIDEO_RGB(109, 109, 146));
        int cx = x + bw / 2, cy = y + bh / 2;
        const gfx_font_t *f = &font_ui;
        char lab[8] = "";
        uint8_t fg = GUI_C_TEXT;
        switch (t) {
            case T_FONT: snprintf(lab, sizeof lab, "%s", (st & ST_MONO) ? "Mono" : "Sans"); break;
            case T_SIZE: snprintf(lab, sizeof lab, "%s", size_name[st & ST_SIZE]); break;
            case T_SMALLER: snprintf(lab, sizeof lab, "-"); f = &font_ui_bold; break;
            case T_BIGGER: snprintf(lab, sizeof lab, "+"); f = &font_ui_bold; break;
            case T_BOLD: snprintf(lab, sizeof lab, "B"); f = &font_ui_bold; break;
            case T_ITALIC: draw_glyph(&s, cx - 2, cy - 7, ST_ITALIC | 1, 'I', fg); break;
            case T_UNDER: snprintf(lab, sizeof lab, "U"); gfx_hline(&s, cx - 4, cy + 6, 9, fg); break;
            case T_STRIKE: snprintf(lab, sizeof lab, "S"); gfx_hline(&s, cx - 5, cy, 11, fg); break;
            case T_COLOR: {
                int ci = (st & ST_COLOR) >> ST_COLOR_SH;
                gfx_text(&s, x + 4, cy - font_ui_bold.h / 2 - 2, &font_ui_bold, "A", fg, GFX_NONE, 0);
                gfx_fill(&s, x + 3, y + bh - 6, 12, 4, color_px(ci));
                gfx_frame(&s, x + 3, y + bh - 6, 12, 4, VIDEO_RGB(109, 109, 109));
                for (int k = 0; k < 3; k++) gfx_hline(&s, x + 20 + k, cy - 1 + k, 5 - 2 * k, fg);    // (a little down arrow)
                break;
            }
            case T_LEFT: case T_CENTER: case T_RIGHT:
                for (int k = 0; k < 4; k++) {
                    int lw = k % 2 ? 8 : 12, lx = t == T_LEFT ? x + 5 : t == T_RIGHT ? x + bw - 5 - lw : cx - lw / 2;
                    gfx_hline(&s, lx, y + 5 + k * 3, lw, fg);
                }
                break;
            case T_BULLETS: case T_NUMBERS:
                for (int k = 0; k < 3; k++) {
                    if (t == T_BULLETS) gfx_fill(&s, x + 4, y + 5 + k * 4, 2, 2, fg);
                    else { char n1[2] = { (char)('1' + k), 0 }; (void)n1; gfx_fill(&s, x + 4, y + 4 + k * 4, 1, 3, fg); }
                    gfx_hline(&s, x + 8, y + 5 + k * 4, 10, fg);
                }
                break;
            case T_OUTDENT: case T_INDENT:
                for (int k = 0; k < 4; k++) gfx_hline(&s, x + 10, y + 4 + k * 3, 8, fg);
                for (int k = 0; k < 3; k++) {
                    if (t == T_INDENT) gfx_vline(&s, x + 4 + k, y + 6 + k, 5 - 2 * k, fg);
                    else gfx_vline(&s, x + 7 - k, y + 6 + k, 5 - 2 * k, fg);
                }
                break;
        }
        if (lab[0]) gfx_text(&s, cx - gfx_text_width(f, lab) / 2, cy - f->h / 2, f, lab, fg, GFX_NONE, 0);
    }
    gui_dirty(w, gfx_rect(0, MENU_H, w->client.w, TOOL_H));
}

static void draw_status(gui_win_t *w, const char *msg) {
    wp_t *d = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    char t[120];
    if (msg) snprintf(t, sizeof t, "%s", msg);
    else {
        int paras = 0, here = 0, words = 0;
        bool inw = false;
        for (int i = 0; i < d->len; i++) {
            if (d->text[i] == '\n') { paras++; if (i < d->cur) here++; }
            bool g = is_gap(d->text[i]);
            if (!g && !inw) words++;
            inw = !g;
        }
        uint16_t st = shown_style(d);
        snprintf(t, sizeof t, "Paragraph %d of %d   %d words   %s %d pt%s%s   %s", here + 1, paras, words,
                 (st & ST_MONO) ? "Mono" : "Sans", size_pt[st & ST_SIZE], (st & ST_BOLD) ? " bold" : "", (st & ST_ITALIC) ? " italic" : "",
                 d->plain ? "Plain text" : "RTF");
    }
    gfx_text(&s, 8, (s.h - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT, GFX_NONE, s.w - 16);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void title_update(gui_win_t *w) {
    wp_t *d = w->data;
    char t[64];
    const char *name = d->path[0] ? strrchr(d->path, '/') + 1 : "Untitled";
    snprintf(t, sizeof t, "%s%s - WordPad", d->modified ? "*" : "", name);
    if (strcmp(t, w->title) != 0) gui_window_title(w, t);
}

static void wp_paint(gui_win_t *w) {
    wp_t *d = w->data;
    d->menubar->r = gfx_rect(0, 0, w->client.w, MENU_H);
    gw_form_paint(&d->form);
    draw_tools(w);
    draw_doc(w);
    draw_status(w, NULL);
}

// Scroll so the cursor shows, then draw
static void show_cursor(gui_win_t *w) {
    wp_t *d = w->data;
    gfx_rect_t ta = text_area(w);
    row_t *r = &d->rows[row_of(d, d->cur)];
    if (r->y < d->scroll) d->scroll = r->y;
    if (r->y + r->h > d->scroll + ta.h) d->scroll = r->y + r->h - ta.h;
    int max = d->doc_h - ta.h;
    if (d->scroll > max) d->scroll = max;
    if (d->scroll < 0) d->scroll = 0;
    title_update(w);
    draw_tools(w);
    draw_doc(w);
    draw_status(w, NULL);
}

static void edited(gui_win_t *w) {
    wp_t *d = w->data;
    layout(w);
    d->want_x = -1;
    show_cursor(w);
}

// ---------------------------------------------------------------------------
// RTF out
// ---------------------------------------------------------------------------

typedef struct { FIL f; char buf[1024]; int n; bool bad; } out_t;

static void put(out_t *o, const char *s) {
    while (*s) {
        if (o->n == (int)sizeof o->buf) { UINT w; if (f_write(&o->f, o->buf, (UINT)o->n, &w) != FR_OK || w != (UINT)o->n) o->bad = true; o->n = 0; }
        o->buf[o->n++] = *s++;
    }
}
static void putf(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void putf(out_t *o, const char *fmt, ...) {
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    put(o, t);
}
static bool out_close(out_t *o) {
    UINT w;
    if (o->n && (f_write(&o->f, o->buf, (UINT)o->n, &w) != FR_OK || w != (UINT)o->n)) o->bad = true;
    if (f_close(&o->f) != FR_OK) o->bad = true;
    return !o->bad;
}

static bool save_rtf(wp_t *d, const char *path) {
    static out_t WP_PSRAM o;
    memset(&o, 0, sizeof o);
    if (f_open(&o.f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return false;
    put(&o, "{\\rtf1\\ansi\\ansicpg1252\\deff0{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}{\\f1\\fmodern\\fcharset0 Courier New;}}\r\n{\\colortbl ;");
    for (int i = 0; i < 16; i++) putf(&o, "\\red%u\\green%u\\blue%u;", colors[i].r, colors[i].g, colors[i].b);
    put(&o, "}\r\n{\\*\\generator shred OS WordPad;}\\viewkind4\\uc1\r\n");
    uint16_t cs = 0xFFFF;                           // the character style written so far (none yet)
    int number = 0, last_ind = -1;
    for (int ps = 0; ps < d->len; ) {
        int pe = para_end(d, ps);
        uint8_t p = d->para[pe];
        int list = (p & PA_LIST) >> PA_LIST_SH, ind = (p & PA_INDENT) >> PA_IND_SH;
        if (list == LS_NUMBER) { number = last_ind == ind ? number + 1 : 1; last_ind = ind; } else last_ind = -1;
        int li = ind * 360 + (list ? 360 : 0);
        put(&o, "\\pard");
        if (list == LS_BULLET) put(&o, "{\\pntext\\f0\\'b7\\tab}{\\*\\pn\\pnlvlblt\\pnf0\\pnindent360{\\pntxtb\\'b7}}");
        else if (list == LS_NUMBER) putf(&o, "{\\pntext\\f0 %d.\\tab}{\\*\\pn\\pnlvlbody\\pnf0\\pnindent360\\pnstart1\\pndec{\\pntxta.}}", number);
        if (li) putf(&o, "\\fi%d\\li%d", list ? -360 : 0, li);
        put(&o, (p & PA_ALIGN) == AL_CENTER ? "\\qc" : (p & PA_ALIGN) == AL_RIGHT ? "\\qr" : "\\ql");
        put(&o, " ");
        cs = 0xFFFF;
        for (int i = ps; i <= pe; i++) {
            uint16_t st = d->sty[i];
            if (st != cs) {                         // what changed, as RTF switches it
                if (cs == 0xFFFF || (st & ST_MONO) != (cs & ST_MONO)) putf(&o, "\\f%d", (st & ST_MONO) ? 1 : 0);
                if (cs == 0xFFFF || (st & ST_SIZE) != (cs & ST_SIZE)) putf(&o, "\\fs%d", size_pt[st & ST_SIZE] * 2);
                if (cs == 0xFFFF || (st & ST_BOLD) != (cs & ST_BOLD)) put(&o, (st & ST_BOLD) ? "\\b" : "\\b0");
                if (cs == 0xFFFF || (st & ST_ITALIC) != (cs & ST_ITALIC)) put(&o, (st & ST_ITALIC) ? "\\i" : "\\i0");
                if (cs == 0xFFFF || (st & ST_UNDER) != (cs & ST_UNDER)) put(&o, (st & ST_UNDER) ? "\\ul" : "\\ulnone");
                if (cs == 0xFFFF || (st & ST_STRIKE) != (cs & ST_STRIKE)) put(&o, (st & ST_STRIKE) ? "\\strike" : "\\strike0");
                if (cs == 0xFFFF || (st & ST_COLOR) != (cs & ST_COLOR)) putf(&o, "\\cf%d", ((st & ST_COLOR) >> ST_COLOR_SH) + 1);
                put(&o, " ");
                cs = st;
            }
            char c = d->text[i];
            if (c == '\n') { put(&o, "\\par\r\n"); break; }
            if (c == '\\' || c == '{' || c == '}') { char e[3] = { '\\', c, 0 }; put(&o, e); }
            else if (c == '\t') put(&o, "\\tab ");
            else { char e[2] = { c, 0 }; put(&o, e); }
        }
        ps = pe + 1;
    }
    put(&o, "}\r\n");
    return out_close(&o);
}

static bool save_txt(wp_t *d, const char *path) {
    static out_t WP_PSRAM o;
    memset(&o, 0, sizeof o);
    if (f_open(&o.f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return false;
    for (int i = 0; i < d->len - 1; i++) {
        if (d->text[i] == '\n') put(&o, "\r\n");
        else { char e[2] = { d->text[i], 0 }; put(&o, e); }
    }
    return out_close(&o);
}

// ---------------------------------------------------------------------------
// RTF in: what this can show of it (fonts as Sans or Mono, sizes to the
// nearest of four, the 16 colors, bold, italic, underline, strikeout,
// alignment, indents and lists); pictures, tables and the like are left out
// ---------------------------------------------------------------------------

typedef struct {
    const char *s;
    int n, i;
    wp_t *d;
    uint16_t st;                                    // the character style now
    uint8_t pa;                                     // the paragraph's settings now
    int li, fi;                                     // the indent asked for (twips)
    int uc, skip;                                   // \uc: characters after \u to skip
    // fonts and colors as the file numbers them
    uint8_t font_mono[64];
    uint8_t ctab[64];
    int ncolors;
} rtf_t;

#define G_MAX 32
typedef struct { uint16_t st; int uc; uint8_t dest; } rtf_state_t;
enum { D_TEXT, D_SKIP, D_FONTTBL, D_COLORTBL, D_PN };

static int nearest_color(int r, int g, int b) {
    int best = 0;
    long bd = 1L << 30;
    for (int i = 0; i < 16; i++) {
        long dr = r - colors[i].r, dg = g - colors[i].g, db = b - colors[i].b, dd = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (dd < bd) { bd = dd; best = i; }
    }
    return best;
}

static int size_of_pt(int halfpts) {                // the nearest of the four
    int best = 1, bd = 1 << 20;
    for (int i = 0; i < 4; i++) { int dd = abs(size_pt[i] * 2 - halfpts); if (dd < bd) { bd = dd; best = i; } }
    return best;
}

static void rtf_char(rtf_t *r, char c) {
    wp_t *d = r->d;
    if (d->len >= TEXT_CAP - 1) return;
    if ((unsigned char)c < 32 && c != '\n' && c != '\t') return;
    d->text[d->len] = c;
    d->sty[d->len] = r->st;
    d->para[d->len] = r->pa;
    d->len++;
}

// cp1252 and Unicode to what the fonts have
static const char *ascii_of(unsigned c) {
    switch (c) {
        case 0x91: case 0x92: case 0x2018: case 0x2019: return "'";
        case 0x93: case 0x94: case 0x201C: case 0x201D: return "\"";
        case 0x96: case 0x97: case 0x2013: case 0x2014: return "-";
        case 0x85: case 0x2026: return "...";
        case 0x95: case 0xB7: case 0x2022: return "*";
        case 0xA0: return " ";
        case 0xA9: return "(c)";
        case 0xAE: return "(R)";
        case 0x99: case 0x2122: return "TM";
        case 0x80: case 0x20AC: return "EUR";
        case 0xB0: return "o";
        case 0xD7: return "x";
    }
    static const char lat[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    if (c >= 0xC0 && c <= 0xFF) { static char one[2]; one[0] = lat[c - 0xC0]; return one; }
    if (c >= 32 && c < 127) { static char one2[2]; one2[0] = (char)c; return one2; }
    return "?";
}

static void rtf_par(rtf_t *r) {
    int ind = r->li > 0 ? (r->li - (((r->pa & PA_LIST) >> PA_LIST_SH) ? 360 : 0) + 180) / 360 : 0;
    if (ind < 0) ind = 0;
    if (ind > INDENT_MAX) ind = INDENT_MAX;
    r->pa = (uint8_t)((r->pa & ~PA_INDENT) | (ind << PA_IND_SH));
    rtf_char(r, '\n');
}

static bool load_rtf(wp_t *d, const char *s, int n) {
    static rtf_t WP_PSRAM r;
    static rtf_state_t WP_PSRAM stack[G_MAX];
    memset(&r, 0, sizeof r);
    r.s = s; r.n = n; r.d = d;
    r.st = ST_DEFAULT;
    r.uc = 1;
    int depth = 0;
    uint8_t dest = D_TEXT;
    int font_no = 0, cr = 0, cg = 0, cb = 0, fdepth = -1;
    char font_name[48];
    int fnl = 0;
    bool font_modern = false;
    d->len = 0;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '{') {
            if (depth < G_MAX) { stack[depth].st = r.st; stack[depth].uc = r.uc; stack[depth].dest = dest; }
            depth++;
            if (dest == D_FONTTBL && depth == fdepth + 1) { fnl = 0; font_modern = false; }    // (a font's own group)
            continue;
        }
        if (c == '}') {
            if (fdepth >= 0 && depth == fdepth + 1 && fnl) {   // (a font's group ended: is it a monospace one?)
                font_name[fnl] = '\0';
                bool mono = font_modern || strstr(font_name, "Courier") || strstr(font_name, "Mono") || strstr(font_name, "Consol");
                if (font_no >= 0 && font_no < 64) r.font_mono[font_no] = mono;
                fnl = 0;
            }
            depth--;
            if (depth < 0) break;
            if (depth <= fdepth) fdepth = -1;
            // (character formatting belongs to the group; paragraph settings last until \pard)
            if (depth < G_MAX) { r.st = stack[depth].st; r.uc = stack[depth].uc; dest = stack[depth].dest; }
            continue;
        }
        if (c == '\r' || c == '\n') continue;
        if (c == '\\') {
            i++;
            if (i >= n) break;
            c = s[i];
            if (c == '\\' || c == '{' || c == '}') { if (dest == D_TEXT) { if (r.skip) r.skip--; else rtf_char(&r, c); } continue; }
            if (c == '\'') {                         // \'hh
                unsigned v = 0;
                for (int k = 0; k < 2 && i + 1 < n && isxdigit((unsigned char)s[i + 1]); k++) { i++; v = v * 16 + (unsigned)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower((unsigned char)s[i]) - 'a' + 10)); }
                if (dest == D_TEXT) { if (r.skip) r.skip--; else for (const char *t = ascii_of(v); *t; t++) rtf_char(&r, *t); }
                continue;
            }
            if (c == '*') { dest = D_SKIP; continue; }       // an ignorable destination
            if (c == '~') { if (dest == D_TEXT) rtf_char(&r, ' '); continue; }
            if (c == '-' || c == '_') { if (dest == D_TEXT && c == '_') rtf_char(&r, '-'); continue; }
            if (!isalpha((unsigned char)c)) continue;
            char word[32];
            int wl = 0;
            while (i < n && isalpha((unsigned char)s[i]) && wl < 31) word[wl++] = s[i++];
            word[wl] = '\0';
            bool has = false, neg = false;
            long num = 0;
            if (i < n && s[i] == '-') { neg = true; i++; }
            while (i < n && isdigit((unsigned char)s[i])) { num = num * 10 + (s[i] - '0'); i++; has = true; }
            if (neg) num = -num;
            if (!(i < n && s[i] == ' ')) i--;        // (one space after a control word is part of it)
            #define IS(x) (!strcmp(word, x))
            // Destinations
            if (IS("fonttbl")) { dest = D_FONTTBL; fdepth = depth; fnl = 0; continue; }
            if (IS("colortbl")) { dest = D_COLORTBL; r.ncolors = 0; cr = cg = cb = 0; continue; }
            if (IS("stylesheet") || IS("info") || IS("pict") || IS("header") || IS("footer") || IS("headerl") || IS("headerr") ||
                IS("footerl") || IS("footerr") || IS("pntext") || IS("object") || IS("fldinst") || IS("listtable") ||
                IS("listoverridetable") || IS("rsidtbl") || IS("generator") || IS("themedata") || IS("colorschememapping") ||
                IS("latentstyles") || IS("datastore") || IS("xmlnstbl") || IS("mmathPr") || IS("listtext") || IS("footnote") ||
                IS("annotation") || IS("bkmkstart") || IS("bkmkend") || IS("shp") || IS("nonshppict")) { dest = D_SKIP; continue; }
            if (IS("pn")) { if (dest == D_TEXT || dest == D_SKIP) dest = D_PN; continue; }
            if (dest == D_FONTTBL) {
                if (IS("f")) { font_no = (int)num; fnl = 0; font_modern = false; }
                else if (IS("fmodern")) font_modern = true;
                continue;
            }
            if (dest == D_COLORTBL) {
                if (IS("red")) cr = (int)num; else if (IS("green")) cg = (int)num; else if (IS("blue")) cb = (int)num;
                continue;
            }
            if (dest == D_PN) {                     // an old-style list: bullets or numbers
                if (IS("pnlvlblt")) r.pa = (uint8_t)((r.pa & ~PA_LIST) | (LS_BULLET << PA_LIST_SH));
                else if (IS("pnlvlbody") || IS("pndec") || IS("pnlcltr") || IS("pnucltr") || IS("pnlcrm") || IS("pnucrm"))
                    r.pa = (uint8_t)((r.pa & ~PA_LIST) | (LS_NUMBER << PA_LIST_SH));
                continue;
            }
            if (dest == D_SKIP) continue;
            // Text and its look
            if (IS("par") || IS("sect") || IS("page")) { rtf_par(&r); continue; }
            if (IS("line")) { rtf_par(&r); continue; }
            if (IS("tab")) { rtf_char(&r, '\t'); continue; }
            if (IS("cell")) { rtf_char(&r, '\t'); continue; }
            if (IS("row")) { rtf_par(&r); continue; }
            if (IS("emdash") || IS("endash")) { rtf_char(&r, '-'); continue; }
            if (IS("bullet")) { rtf_char(&r, '*'); continue; }
            if (IS("lquote") || IS("rquote")) { rtf_char(&r, '\''); continue; }
            if (IS("ldblquote") || IS("rdblquote")) { rtf_char(&r, '"'); continue; }
            if (IS("u")) {                          // \uN then \uc characters to skip
                unsigned v = (unsigned)(num < 0 ? num + 65536 : num);
                if (r.skip) r.skip--; else for (const char *t = ascii_of(v); *t; t++) rtf_char(&r, *t);
                r.skip = r.uc;
                continue;
            }
            if (IS("uc")) { r.uc = (int)num; continue; }
            if (IS("plain")) { r.st = ST_DEFAULT; continue; }
            if (IS("pard")) { r.pa = 0; r.li = r.fi = 0; continue; }
            if (IS("b")) { r.st = (uint16_t)(has && !num ? r.st & ~ST_BOLD : r.st | ST_BOLD); continue; }
            if (IS("i")) { r.st = (uint16_t)(has && !num ? r.st & ~ST_ITALIC : r.st | ST_ITALIC); continue; }
            if (IS("ul") || IS("uld") || IS("uldb") || IS("ulw")) { r.st = (uint16_t)(has && !num ? r.st & ~ST_UNDER : r.st | ST_UNDER); continue; }
            if (IS("ulnone")) { r.st &= (uint16_t)~ST_UNDER; continue; }
            if (IS("strike")) { r.st = (uint16_t)(has && !num ? r.st & ~ST_STRIKE : r.st | ST_STRIKE); continue; }
            if (IS("fs")) { r.st = (uint16_t)((r.st & ~ST_SIZE) | size_of_pt((int)num)); continue; }
            if (IS("f")) { r.st = (uint16_t)(num >= 0 && num < 64 && r.font_mono[num] ? r.st | ST_MONO : r.st & ~ST_MONO); continue; }
            if (IS("cf")) { int ci = num >= 0 && num < r.ncolors ? r.ctab[num] : 0; r.st = (uint16_t)((r.st & ~ST_COLOR) | (ci << ST_COLOR_SH)); continue; }
            if (IS("ql") || IS("qj")) { r.pa = (uint8_t)((r.pa & ~PA_ALIGN) | AL_LEFT); continue; }
            if (IS("qc")) { r.pa = (uint8_t)((r.pa & ~PA_ALIGN) | AL_CENTER); continue; }
            if (IS("qr")) { r.pa = (uint8_t)((r.pa & ~PA_ALIGN) | AL_RIGHT); continue; }
            if (IS("li")) { r.li = (int)num; continue; }
            if (IS("fi")) { r.fi = (int)num; continue; }
            #undef IS
            continue;
        }
        // Plain characters
        if (dest == D_FONTTBL) {
            if (c == ';') {                         // (a font's name ends)
                font_name[fnl] = '\0';
                bool mono = font_modern || strstr(font_name, "Courier") || strstr(font_name, "Mono") || strstr(font_name, "Consol");
                if (font_no >= 0 && font_no < 64) r.font_mono[font_no] = mono;
                fnl = 0;
            } else if (fnl < (int)sizeof font_name - 1 && (fnl || c != ' ')) font_name[fnl++] = c;
            continue;
        }
        if (dest == D_COLORTBL) {
            if (c == ';') { if (r.ncolors < 64) r.ctab[r.ncolors++] = (uint8_t)nearest_color(cr, cg, cb); cr = cg = cb = 0; }
            continue;
        }
        if (dest != D_TEXT) continue;
        if (r.skip) { r.skip--; continue; }
        rtf_char(&r, c);
    }
    if (d->len == 0 || d->text[d->len - 1] != '\n') { r.pa = 0; rtf_char(&r, '\n'); }
    return true;
}

static void load_plain(wp_t *d, const char *s, int n) {
    d->len = 0;
    for (int i = 0; i < n && d->len < TEXT_CAP - 1; i++) {
        char c = s[i];
        if (c == '\r') continue;
        if ((unsigned char)c >= 128) { for (const char *t = ascii_of((unsigned char)c); *t && d->len < TEXT_CAP - 1; t++) { d->text[d->len] = *t; d->sty[d->len] = ST_DEFAULT | ST_MONO; d->para[d->len] = 0; d->len++; } continue; }
        if ((unsigned char)c < 32 && c != '\n' && c != '\t') continue;
        d->text[d->len] = c;
        d->sty[d->len] = ST_DEFAULT | ST_MONO;      // (plain text: in the monospace font, as Notepad shows it)
        d->para[d->len] = 0;
        d->len++;
    }
    if (d->len == 0 || d->text[d->len - 1] != '\n') { d->text[d->len] = '\n'; d->sty[d->len] = ST_DEFAULT | ST_MONO; d->para[d->len] = 0; d->len++; }
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

static bool is_txt(const char *path) { const char *x = gui_path_ext(path); return !strcasecmp(x, ".txt"); }

static void new_doc(gui_win_t *w) {
    wp_t *d = w->data;
    d->text[0] = '\n';
    d->sty[0] = ST_DEFAULT;
    d->para[0] = 0;
    d->len = 1;
    d->cur = d->anchor = d->scroll = 0;
    d->path[0] = '\0';
    d->modified = d->plain = d->pend_set = false;
    undo_clear(d);
    edited(w);
}

static bool load(gui_win_t *w, const char *path) {
    wp_t *d = w->data;
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) { gui_message("WordPad", "That file couldn't be opened."); return false; }
    FSIZE_t sz = f_size(&f);
    if (sz > 2u * 1024 * 1024) { f_close(&f); gui_message("WordPad", "That file is too big for WordPad (2 MB at most)."); return false; }
    char *buf = gui_alloc((uint32_t)sz + 1);
    if (!buf) { f_close(&f); gui_message("WordPad", "Not enough memory to open that file."); return false; }
    UINT got = 0;
    FRESULT r = f_read(&f, buf, (UINT)sz, &got);
    f_close(&f);
    if (r != FR_OK) { gui_free(buf); gui_message("WordPad", "That file couldn't be read."); return false; }
    buf[got] = '\0';
    bool rtf = got >= 5 && !strncmp(buf, "{\\rtf", 5);
    if (rtf) load_rtf(d, buf, (int)got);
    else load_plain(d, buf, (int)got);
    gui_free(buf);
    d->plain = !rtf;
    d->cur = d->anchor = d->scroll = 0;
    d->modified = d->pend_set = false;
    undo_clear(d);
    if (path != d->path) snprintf(d->path, sizeof d->path, "%s", path);
    edited(w);
    if (d->len >= TEXT_CAP - 1) gui_message("WordPad", "Only the first part of that document fit (256 KB of text).");
    return true;
}

static bool save_to(gui_win_t *w, const char *path) {
    wp_t *d = w->data;
    bool txt = is_txt(path);
    if (!(txt ? save_txt(d, path) : save_rtf(d, path))) { gui_message("WordPad", "Saving failed (is the card full?)"); return false; }
    if (path != d->path) snprintf(d->path, sizeof d->path, "%s", path);
    d->plain = txt;
    d->modified = false;
    d->saved_at = d->uhead;
    title_update(w);
    draw_status(w, txt ? "Saved as plain text (without its formatting)" : "Saved");
    return true;
}

static void after_save(gui_win_t *w);
static void open_doc(gui_win_t *w);

static void saveas_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (!path) { ((wp_t *)w->data)->pending = -1; return; }
    char p[256];
    snprintf(p, sizeof p, "%s", path);
    if (!gui_path_ext(p)[0] && strlen(p) + 4 < sizeof p) strcat(p, ".rtf");        // (no ending: RTF)
    if (save_to(w, p)) after_save(w);
    else ((wp_t *)w->data)->pending = -1;
}

static void save_as(gui_win_t *w) {
    wp_t *d = w->data;
    char folder[256] = "", name[64] = "Untitled.rtf";
    if (d->path[0]) {
        snprintf(folder, sizeof folder, "%s", d->path);
        gui_path_up(folder);
        snprintf(name, sizeof name, "%s", strrchr(d->path, '/') + 1);
    }
    gui_file_dialog_hint("RTF keeps the formatting; .txt saves just the text.");
    gui_file_dialog(w, true, folder[0] ? folder : NULL, name, NULL, saveas_done, w);
}

static void save(gui_win_t *w) {
    wp_t *d = w->data;
    if (!d->path[0] || d->plain) { save_as(w); return; }    // (a .txt: asked where, so formatting isn't lost unawares)
    if (save_to(w, d->path)) after_save(w);
}

static void open_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (path) load(w, path);
}

static void open_doc(gui_win_t *w) {
    wp_t *d = w->data;
    char folder[256] = "";
    if (d->path[0]) { snprintf(folder, sizeof folder, "%s", d->path); gui_path_up(folder); }
    gui_file_dialog(w, false, folder[0] ? folder : NULL, NULL, NULL, open_done, w);
}

static void after_save(gui_win_t *w) {
    wp_t *d = w->data;
    int p = d->pending;
    d->pending = -1;
    if (p == 0) gui_window_close(w);
    else if (p == 1) new_doc(w);
    else if (p == 2) open_doc(w);
}

static void ask_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    wp_t *d = w->data;
    if (b == 0) save(w);
    else if (b == 1) { d->modified = false; after_save(w); }
    else d->pending = -1;
}

static void guard(gui_win_t *w, int what) {
    wp_t *d = w->data;
    d->pending = what;
    if (!d->modified) { after_save(w); return; }
    char q[200];
    snprintf(q, sizeof q, "Save the changes to %s?", d->path[0] ? strrchr(d->path, '/') + 1 : "Untitled");
    static const char *const b[] = { "Save", "Don't save", "Cancel" };
    gui_ask(w, "WordPad", q, b, 3, ask_answer, w);
}

// ---------------------------------------------------------------------------
// Editing commands
// ---------------------------------------------------------------------------

// The clipboard: plain text for everyone, and WordPad's own copy with its styles
static char *rclip_text;
static uint16_t *rclip_sty;
static uint8_t *rclip_para;
static int rclip_len;
static uint32_t rclip_ver;
#define RCLIP_CAP (64 * 1024)

static void copy_sel(wp_t *d) {
    int a = sel_a(d), b = sel_b(d);
    if (b <= a) return;
    static char *plain;
    if (!plain) plain = gui_alloc(RCLIP_CAP);
    int n = b - a > RCLIP_CAP - 1 ? RCLIP_CAP - 1 : b - a;
    if (plain) { memcpy(plain, d->text + a, (size_t)n); gui_clip_set(plain, n); }
    else gui_clip_set(d->text + a, n);
    if (!rclip_text) { rclip_text = gui_alloc(RCLIP_CAP); rclip_sty = gui_alloc(RCLIP_CAP * 2); rclip_para = gui_alloc(RCLIP_CAP); }
    if (rclip_text && rclip_sty && rclip_para) {
        memcpy(rclip_text, d->text + a, (size_t)n);
        memcpy(rclip_sty, d->sty + a, (size_t)n * 2);
        memcpy(rclip_para, d->para + a, (size_t)n);
        rclip_len = n;
        rclip_ver = gui_clip_version();
    }
}

static void delete_sel(wp_t *d) {
    int a = sel_a(d), b = sel_b(d);
    if (b <= a) return;
    replace(d, a, b, NULL, NULL, NULL, 0);
    d->cur = d->anchor = a;
}

static void paste(gui_win_t *w) {
    wp_t *d = w->data;
    if (rclip_len && rclip_ver == gui_clip_version() && rclip_text) {      // (still WordPad's: with its styles)
        int a = sel_a(d), b = sel_b(d);
        int put = replace(d, a, b, rclip_text, rclip_sty, rclip_para, rclip_len);
        d->cur = d->anchor = a + put;
    } else {
        int k;
        const char *c = gui_clip_get(&k);
        if (!c) return;
        static char WP_PSRAM clean[4096];
        uint16_t st = d->pend_set ? d->pend_style : style_at(d, sel_a(d));
        bool held = d->hold_group;
        // (pieces, without CRs and other control characters; one undo step)
        int i = 0;
        bool first = true;
        while (i < k) {
            int m = 0;
            while (i < k && m < (int)sizeof clean) {
                char ch = c[i++];
                if (ch == '\r' || ((unsigned char)ch < 32 && ch != '\n' && ch != '\t')) continue;
                if ((unsigned char)ch >= 128) ch = '?';
                clean[m++] = ch;
            }
            insert_plain(d, clean, m, st);
            if (first) { d->hold_group = true; first = false; }
        }
        d->hold_group = held;
    }
    d->pend_set = false;
    edited(w);
}

static void apply_style(gui_win_t *w, uint16_t mask, uint16_t val) {
    wp_t *d = w->data;
    int a = sel_a(d), b = sel_b(d);
    if (b > a) { restyle(d, a, b, mask, val); edited(w); return; }
    uint16_t st = d->pend_set ? d->pend_style : style_at(d, d->cur);
    d->pend_style = (uint16_t)((st & ~mask) | (val & mask));
    d->pend_set = true;
    if (d->text[d->cur] == '\n' && (d->cur == 0 || d->text[d->cur - 1] == '\n')) {     // an empty paragraph: its mark takes it too
        uint16_t s2 = d->pend_style;
        char c = '\n';
        uint8_t p = d->para[d->cur];
        replace(d, d->cur, d->cur + 1, &c, &s2, &p, 1);
        layout(w);
    }
    draw_tools(w);
    draw_status(w, NULL);
}

// Bold, italic and so on: on if any of the selection lacks it (or the next character)
static void toggle(gui_win_t *w, uint16_t bit) {
    wp_t *d = w->data;
    int a = sel_a(d), b = sel_b(d);
    bool all = true;
    if (b > a) { for (int i = a; i < b; i++) if (!(d->sty[i] & bit) && d->text[i] != '\n') { all = false; break; } }
    else all = (shown_style(d) & bit) != 0;
    apply_style(w, bit, all ? 0 : bit);
}

static void resize_by(gui_win_t *w, int by) {
    wp_t *d = w->data;
    int a = sel_a(d), b = sel_b(d);
    if (b > a) {                                    // each character one size along
        char *tt = tt_buf;
        uint16_t *ss = ss_buf;
        uint8_t *pp = pp_buf;
        bool held = d->hold_group;
        int c0 = d->cur, a0 = d->anchor;
        for (int at = a; at < b; ) {
            int n = b - at > 512 ? 512 : b - at;
            memcpy(tt, d->text + at, (size_t)n);
            memcpy(pp, d->para + at, (size_t)n);
            for (int i = 0; i < n; i++) {
                int sz = (d->sty[at + i] & ST_SIZE) + by;
                if (sz < 0) sz = 0;
                if (sz > 3) sz = 3;
                ss[i] = (uint16_t)((d->sty[at + i] & ~ST_SIZE) | sz);
            }
            replace(d, at, at + n, tt, ss, pp, n);
            d->hold_group = true;
            at += n;
        }
        d->hold_group = held;
        d->cur = c0; d->anchor = a0;
        edited(w);
        return;
    }
    int sz = (shown_style(d) & ST_SIZE) + by;
    if (sz < 0) sz = 0;
    if (sz > 3) sz = 3;
    apply_style(w, ST_SIZE, (uint16_t)sz);
}

static void set_para(gui_win_t *w, uint8_t mask, uint8_t val, int indent_by) {
    wp_t *d = w->data;
    repara(d, sel_a(d), sel_b(d), mask, val, indent_by);
    edited(w);
}

static void toggle_list(gui_win_t *w, int kind) {
    wp_t *d = w->data;
    int now = (d->para[para_end(d, d->cur)] & PA_LIST) >> PA_LIST_SH;
    set_para(w, PA_LIST, (uint8_t)((now == kind ? LS_NONE : kind) << PA_LIST_SH), 0);
}

static void color_chosen(int i, void *ctx) {
    gui_win_t *w = ctx;
    if (i < 0 || w != menu_win || !w->data) return;
    apply_style(w, ST_COLOR, (uint16_t)(i << ST_COLOR_SH));
}

static void color_menu(gui_win_t *w, int sx, int sy) {
    static const char *items[16];
    for (int i = 0; i < 16; i++) items[i] = colors[i].name;
    menu_win = w;
    gui_menu(w, sx, sy, items, 16, color_chosen, w);
}

// ---- Find and Replace (one line each, asked for) ----

static int search(wp_t *d, int from, const char *t) {
    int k = (int)strlen(t);
    if (!k) return -1;
    for (int pass = 0; pass < 2; pass++) {
        int a = pass ? 0 : from, b = pass ? from : d->len - k;
        for (int p = a; p <= b && p <= d->len - k; p++) if (!strncasecmp(d->text + p, t, (size_t)k)) return p;
    }
    return -1;
}

static bool find_next(gui_win_t *w) {
    wp_t *d = w->data;
    if (!find_text[0]) return false;
    int p = search(d, sel_b(d), find_text);
    if (p < 0) { draw_status(w, "Not found"); return false; }
    d->anchor = p;
    d->cur = p + (int)strlen(find_text);
    d->want_x = -1;
    show_cursor(w);
    return true;
}

static void find_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    if (!text || w != find_win) return;
    snprintf(find_text, sizeof find_text, "%s", text);
    find_next(w);
}

static void repl_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    if (!text || w != find_win) return;
    snprintf(repl_text, sizeof repl_text, "%s", text);
    wp_t *d = w->data;
    int k = (int)strlen(find_text), rk = (int)strlen(repl_text), count = 0;
    if (!k) return;
    bool held = d->hold_group;
    int c0 = d->cur;
    for (int p = 0; p <= d->len - k; ) {
        if (strncasecmp(d->text + p, find_text, (size_t)k)) { p++; continue; }
        d->anchor = p;
        d->cur = p + k;
        insert_plain(d, repl_text, rk, d->sty[p]);
        d->hold_group = true;
        p += rk;
        count++;
    }
    d->hold_group = held;
    d->cur = d->anchor = c0 < d->len ? c0 : d->len - 1;
    edited(w);
    char msg[60];
    snprintf(msg, sizeof msg, "%d replaced", count);
    draw_status(w, msg);
}

static void repl_find_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    if (!text || w != find_win || !text[0]) return;
    snprintf(find_text, sizeof find_text, "%s", text);
    gui_input(w, "Replace all", "Replace it with:", repl_text, repl_done, w);
}

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------

static const char *const menus[] = { "File", "Edit", "Format" };
static const char *const file_items[] = { "New\tCtrl+N", "Open...\tCtrl+O", "Save\tCtrl+S", "Save as...", "-", "Close\tAlt+F4" };
static const char *const edit_items[] = { "Undo\tCtrl+Z", "Redo\tCtrl+Y", "-", "Cut\tCtrl+X", "Copy\tCtrl+C", "Paste\tCtrl+V",
                                         "Delete\tDel", "-", "Find...\tCtrl+F", "Find next\tF3", "Replace all...\tCtrl+H", "-",
                                         "Select all\tCtrl+A" };
enum { E_UNDO, E_REDO, E_CUT = 3, E_COPY, E_PASTE, E_DELETE, E_FIND = 8, E_NEXT, E_REPLACE, E_ALL = 12 };
static const char *const format_items[] = { "Bold\tCtrl+B", "Italic\tCtrl+I", "Underline\tCtrl+U", "Strikeout", "-",
                                           "Bigger\tCtrl+]", "Smaller\tCtrl+[", "Sans / Mono", "Text color...", "-",
                                           "Align left\tCtrl+L", "Center\tCtrl+E", "Align right\tCtrl+R", "-",
                                           "Bullets", "Numbering", "Indent more\tTab", "Indent less\tShift+Tab", "-",
                                           "Plain text style" };
enum { F_BOLD, F_ITALIC, F_UNDER, F_STRIKE, F_BIGGER = 5, F_SMALLER, F_FONT, F_COLOR, F_LEFT = 10, F_CENTER, F_RIGHT,
       F_BULLETS = 14, F_NUMBERS, F_INDENT, F_OUTDENT, F_PLAIN = 19 };

static void edit_cmd(gui_win_t *w, int i) {
    wp_t *d = w->data;
    switch (i) {
        case E_UNDO: if (undo(d)) { d->pend_set = false; edited(w); } break;
        case E_REDO: if (redo(d)) { d->pend_set = false; edited(w); } break;
        case E_CUT: copy_sel(d); delete_sel(d); edited(w); break;
        case E_COPY: copy_sel(d); break;
        case E_PASTE: paste(w); break;
        case E_DELETE: if (sel_b(d) > sel_a(d)) { delete_sel(d); edited(w); } break;
        case E_FIND: find_win = w; gui_input(w, "Find", "Find what:", find_text, find_done, w); break;
        case E_NEXT: if (find_text[0]) find_next(w); else { find_win = w; gui_input(w, "Find", "Find what:", find_text, find_done, w); } break;
        case E_REPLACE: find_win = w; gui_input(w, "Replace all", "Find what:", find_text, repl_find_done, w); break;
        case E_ALL: d->anchor = 0; d->cur = d->len - 1; show_cursor(w); break;
    }
}

static void format_cmd(gui_win_t *w, int i, int sx, int sy) {
    switch (i) {
        case F_BOLD: toggle(w, ST_BOLD); break;
        case F_ITALIC: toggle(w, ST_ITALIC); break;
        case F_UNDER: toggle(w, ST_UNDER); break;
        case F_STRIKE: toggle(w, ST_STRIKE); break;
        case F_BIGGER: resize_by(w, 1); break;
        case F_SMALLER: resize_by(w, -1); break;
        case F_FONT: toggle(w, ST_MONO); break;
        case F_COLOR: color_menu(w, sx, sy); break;
        case F_LEFT: set_para(w, PA_ALIGN, AL_LEFT, 0); break;
        case F_CENTER: set_para(w, PA_ALIGN, AL_CENTER, 0); break;
        case F_RIGHT: set_para(w, PA_ALIGN, AL_RIGHT, 0); break;
        case F_BULLETS: toggle_list(w, LS_BULLET); break;
        case F_NUMBERS: toggle_list(w, LS_NUMBER); break;
        case F_INDENT: set_para(w, 0, 0, 1); break;
        case F_OUTDENT: set_para(w, 0, 0, -1); break;
        case F_PLAIN: apply_style(w, 0xFFFF, ST_DEFAULT); break;
    }
}

static int menu_sx, menu_sy;

static void menu_chosen(int i, void *ctx) {
    int which = (int)(intptr_t)ctx;
    gui_win_t *w = menu_win;
    if (!w || !w->data) return;
    wp_t *d = w->data;
    d->menubar->menu_open = -1;
    gw_redraw(d->menubar);
    if (i < 0) return;
    if (which == 0) {
        switch (i) {
            case 0: guard(w, 1); break;
            case 1: guard(w, 2); break;
            case 2: d->pending = -1; save(w); break;
            case 3: d->pending = -1; save_as(w); break;
            case 5: guard(w, 0); break;
        }
    } else if (which == 1) edit_cmd(w, i);
    else format_cmd(w, i, menu_sx, menu_sy);
}

static void open_menu(gw_t *g, int menu, int sx, int sy) {
    menu_win = g->form->win;
    menu_sx = sx; menu_sy = sy;
    if (menu == 0) gui_menu(menu_win, sx, sy, file_items, 6, menu_chosen, (void *)0);
    else if (menu == 1) gui_menu(menu_win, sx, sy, edit_items, 13, menu_chosen, (void *)1);
    else gui_menu(menu_win, sx, sy, format_items, 20, menu_chosen, (void *)2);
}

static void tool_click(gui_win_t *w, int t) {
    int sx, sy;
    gui_client_to_screen(w, tool_x(t), MENU_H + TOOL_H - 2, &sx, &sy);
    switch (t) {
        case T_FONT: toggle(w, ST_MONO); break;
        case T_SMALLER: resize_by(w, -1); break;
        case T_BIGGER: resize_by(w, 1); break;
        case T_SIZE: {                              // (round: 9, 11, 13, 15, 9...)
            wp_t *d = w->data;
            if (sel_b(d) > sel_a(d)) { resize_by(w, 1); break; }
            int sz = ((shown_style(d) & ST_SIZE) + 1) & 3;
            apply_style(w, ST_SIZE, (uint16_t)sz);
            break;
        }
        case T_BOLD: toggle(w, ST_BOLD); break;
        case T_ITALIC: toggle(w, ST_ITALIC); break;
        case T_UNDER: toggle(w, ST_UNDER); break;
        case T_STRIKE: toggle(w, ST_STRIKE); break;
        case T_COLOR: color_menu(w, sx, sy); break;
        case T_LEFT: set_para(w, PA_ALIGN, AL_LEFT, 0); break;
        case T_CENTER: set_para(w, PA_ALIGN, AL_CENTER, 0); break;
        case T_RIGHT: set_para(w, PA_ALIGN, AL_RIGHT, 0); break;
        case T_BULLETS: toggle_list(w, LS_BULLET); break;
        case T_NUMBERS: toggle_list(w, LS_NUMBER); break;
        case T_OUTDENT: set_para(w, 0, 0, -1); break;
        case T_INDENT: set_para(w, 0, 0, 1); break;
    }
}

// ---------------------------------------------------------------------------
// Keys and mouse
// ---------------------------------------------------------------------------

static void move_to(gui_win_t *w, int pos, bool shift) {
    wp_t *d = w->data;
    if (pos < 0) pos = 0;
    if (pos > d->len - 1) pos = d->len - 1;
    d->cur = pos;
    if (!shift) d->anchor = pos;
    d->pend_set = false;
    show_cursor(w);
}

static void vertical(gui_win_t *w, int by, bool shift) {
    wp_t *d = w->data;
    int row = row_of(d, d->cur);
    if (d->want_x < 0) d->want_x = x_of(d, row, d->cur);
    int to = row + by;
    if (to < 0) to = 0;
    if (to >= d->nrows) to = d->nrows - 1;
    int keep = d->want_x;
    move_to(w, pos_in_row(d, to, keep), shift);
    d->want_x = keep;
}

static bool wp_key(gui_win_t *w, uint8_t key, uint8_t mods) {
    wp_t *d = w->data;
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
    gfx_rect_t ta = text_area(w);
    if (key != HID_KEY_ARROW_UP && key != HID_KEY_ARROW_DOWN && key != HID_KEY_PAGE_UP && key != HID_KEY_PAGE_DOWN) d->want_x = -1;
    if (ctrl) {
        switch (key) {
            case HID_KEY_S: d->pending = -1; save(w); return true;
            case HID_KEY_O: guard(w, 2); return true;
            case HID_KEY_N: guard(w, 1); return true;
            case HID_KEY_A: edit_cmd(w, E_ALL); return true;
            case HID_KEY_C: edit_cmd(w, E_COPY); return true;
            case HID_KEY_X: edit_cmd(w, E_CUT); return true;
            case HID_KEY_V: edit_cmd(w, E_PASTE); return true;
            case HID_KEY_Z: edit_cmd(w, shift ? E_REDO : E_UNDO); return true;
            case HID_KEY_Y: edit_cmd(w, E_REDO); return true;
            case HID_KEY_F: edit_cmd(w, E_FIND); return true;
            case HID_KEY_H: edit_cmd(w, E_REPLACE); return true;
            case HID_KEY_B: toggle(w, ST_BOLD); return true;
            case HID_KEY_I: toggle(w, ST_ITALIC); return true;
            case HID_KEY_U: toggle(w, ST_UNDER); return true;
            case HID_KEY_L: set_para(w, PA_ALIGN, AL_LEFT, 0); return true;
            case HID_KEY_E: set_para(w, PA_ALIGN, AL_CENTER, 0); return true;
            case HID_KEY_R: set_para(w, PA_ALIGN, AL_RIGHT, 0); return true;
            case HID_KEY_BRACKET_RIGHT: resize_by(w, 1); return true;
            case HID_KEY_BRACKET_LEFT: resize_by(w, -1); return true;
            case HID_KEY_SPACE: apply_style(w, 0xFFFF, ST_DEFAULT); return true;
            case HID_KEY_HOME: move_to(w, 0, shift); return true;
            case HID_KEY_END: move_to(w, d->len - 1, shift); return true;
            case HID_KEY_ARROW_LEFT: {
                int p = d->cur;
                while (p > 0 && is_gap(d->text[p - 1])) p--;
                while (p > 0 && !is_gap(d->text[p - 1])) p--;
                move_to(w, p, shift);
                return true;
            }
            case HID_KEY_ARROW_RIGHT: {
                int p = d->cur;
                while (p < d->len - 1 && !is_gap(d->text[p])) p++;
                while (p < d->len - 1 && is_gap(d->text[p])) p++;
                move_to(w, p, shift);
                return true;
            }
        }
        return false;
    }
    int row = row_of(d, d->cur);
    switch (key) {
        case HID_KEY_F3: find_next(w); return true;
        case HID_KEY_ARROW_LEFT:
            if (!shift && sel_b(d) > sel_a(d)) move_to(w, sel_a(d), false);
            else move_to(w, d->cur - 1, shift);
            return true;
        case HID_KEY_ARROW_RIGHT:
            if (!shift && sel_b(d) > sel_a(d)) move_to(w, sel_b(d), false);
            else move_to(w, d->cur + 1, shift);
            return true;
        case HID_KEY_ARROW_UP: vertical(w, -1, shift); return true;
        case HID_KEY_ARROW_DOWN: vertical(w, 1, shift); return true;
        case HID_KEY_PAGE_UP: case HID_KEY_PAGE_DOWN: {
            int by = 0, h = 0;
            if (key == HID_KEY_PAGE_DOWN) { for (int r = row; r < d->nrows - 1 && h < ta.h - 20; r++) { h += d->rows[r].h; by++; } }
            else { for (int r = row; r > 0 && h < ta.h - 20; r--) { h += d->rows[r].h; by--; } }
            d->scroll += key == HID_KEY_PAGE_DOWN ? h : -h;
            vertical(w, by, shift);
            return true;
        }
        case HID_KEY_HOME: move_to(w, d->rows[row].start, shift); return true;
        case HID_KEY_END: {
            int e = d->rows[row].end;
            if (row + 1 < d->nrows && d->rows[row + 1].start == e && e > d->rows[row].start && d->text[e - 1] == ' ') e--;
            move_to(w, e, shift);
            return true;
        }
        case HID_KEY_ENTER: case HID_KEY_KEYPAD_ENTER: {
            // A new paragraph, with this one's settings (an empty list item ends the list)
            int pe = para_end(d, d->cur);
            uint8_t p = d->para[pe];
            if (((p & PA_LIST) >> PA_LIST_SH) && sel_a(d) == sel_b(d) && d->cur == para_begin(d, d->cur) && pe == d->cur) {
                set_para(w, PA_LIST, 0, 0);
                return true;
            }
            uint16_t st = d->pend_set ? d->pend_style : style_at(d, sel_a(d));
            char c = '\n';
            int a = sel_a(d), b = sel_b(d);
            bool at_end = b == pe;                      // (a new, empty paragraph: its mark in the style being typed)
            d->kind = K_OTHER;
            replace(d, a, b, &c, &st, &p, 1);
            if (at_end && d->text[a + 1] == '\n' && d->sty[a + 1] != st) {
                bool held = d->hold_group;
                d->hold_group = true;
                char c2 = '\n';
                uint8_t p2 = d->para[a + 1];
                replace(d, a + 1, a + 2, &c2, &st, &p2, 1);
                d->hold_group = held;
            }
            d->cur = d->anchor = a + 1;
            edited(w);
            return true;
        }
        case HID_KEY_TAB:
            if (sel_b(d) > sel_a(d) || ((d->para[para_end(d, d->cur)] & PA_LIST) && d->cur == para_begin(d, d->cur)) || shift) {
                set_para(w, 0, 0, shift ? -1 : 1);       // (selected lines, or a list item at its start: indent)
                return true;
            }
            { char t = '\t'; insert_plain(d, &t, 1, d->pend_set ? d->pend_style : style_at(d, d->cur)); edited(w); }
            return true;
        case HID_KEY_BACKSPACE:
            if (sel_b(d) == sel_a(d)) {
                if (!d->cur) return true;
                int pb = para_begin(d, d->cur);
                uint8_t p = d->para[para_end(d, d->cur)];
                if (d->cur == pb && (p & (PA_LIST | PA_INDENT))) {      // at a list item's or an indented paragraph's start: that first
                    if (p & PA_LIST) set_para(w, PA_LIST, 0, 0); else set_para(w, 0, 0, -1);
                    return true;
                }
                d->anchor = d->cur - 1;
                d->kind = K_BACK;
            }
            delete_sel(d);
            d->kind = K_OTHER;
            edited(w);
            return true;
        case HID_KEY_DELETE:
            if (sel_b(d) == sel_a(d)) { if (d->cur >= d->len - 1) return true; d->anchor = d->cur + 1; d->kind = K_DEL; }
            delete_sel(d);
            d->kind = K_OTHER;
            edited(w);
            return true;
    }
    char c = gui_key_char(key, mods);
    if (!c || (unsigned char)c < 32 || (unsigned char)c > 126) return false;
    uint16_t st = d->pend_set ? d->pend_style : style_at(d, sel_a(d));
    d->kind = sel_b(d) == sel_a(d) ? K_TYPE : K_OTHER;
    insert_plain(d, &c, 1, st);
    d->kind = K_OTHER;
    d->pend_set = false;
    edited(w);
    return true;
}

static int pos_at(gui_win_t *w, int x, int y) {
    wp_t *d = w->data;
    gfx_rect_t ta = text_area(w);
    int dy = y - ta.y + d->scroll;
    int row = 0;
    { int lo = 0, hi = d->nrows - 1; while (lo < hi) { int m = (lo + hi + 1) / 2; if (d->rows[m].y <= dy) lo = m; else hi = m - 1; } row = lo; }
    return pos_in_row(d, row, x - ta.x);
}

static bool wp_event(gui_win_t *w, const gui_event_t *e) {
    wp_t *d = w->data;
    gfx_rect_t ta = text_area(w);
    switch (e->type) {
        case GUI_EV_KEY:
            if (gw_menubar_key(&d->form, e->key, e->mods)) return true;
            return wp_key(w, e->key, e->mods);
        case GUI_EV_CLOSE:
            if (d->modified) { guard(w, 0); return true; }
            return false;
        case GUI_EV_FOCUS: case GUI_EV_BLUR:
            draw_doc(w);
            return false;
        case GUI_EV_RESIZE:
            layout(w);
            show_cursor(w);
            return true;
        case GUI_EV_WHEEL: {
            d->scroll -= e->wheel * 42;
            int max = d->doc_h - ta.h;
            if (d->scroll > max) d->scroll = max;
            if (d->scroll < 0) d->scroll = 0;
            draw_doc(w);
            return true;
        }
        case GUI_EV_MOUSE_DOWN: {
            if (e->y < MENU_H) return gw_form_event(&d->form, e);
            int t = tool_at(e->x, e->y);
            if (e->y < MENU_H + TOOL_H) {
                if (t >= 0 && e->button == SHRED_MOUSE_LEFT) { d->tool_down = t; draw_tools(w); }
                return true;
            }
            if (e->x >= w->client.w - GW_SCROLL_W && e->y >= ta.y && e->y < ta.y + ta.h) {
                int off = 0;
                int h = gw_vscroll_hit(e->y - ta.y, ta.h, d->doc_h, ta.h, d->scroll, &off);
                if (h == 0) { d->thumb_drag = true; d->thumb_off = off; return true; }
                d->scroll += h == -1 ? -42 : h == 1 ? 42 : h == -2 ? -(ta.h - 20) : ta.h - 20;
                int max = d->doc_h - ta.h;
                if (d->scroll > max) d->scroll = max;
                if (d->scroll < 0) d->scroll = 0;
                draw_doc(w);
                return true;
            }
            if (e->button != SHRED_MOUSE_LEFT || e->y >= ta.y + ta.h) return true;
            int p = pos_at(w, e->x, e->y);
            bool shift = keyboard_modifiers() & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
            if (e->dbl) {
                int a = p, b = p;
                while (a > 0 && !is_gap(d->text[a - 1])) a--;
                while (b < d->len - 1 && !is_gap(d->text[b])) b++;
                d->anchor = a;
                d->cur = b;
            } else {
                d->cur = p;
                if (!shift) d->anchor = p;
                d->selecting = true;
            }
            d->want_x = -1;
            d->pend_set = false;
            show_cursor(w);
            return true;
        }
        case GUI_EV_MOUSE_MOVE: {
            if (d->thumb_drag) {
                int s = gw_vscroll_drag(e->y - ta.y, ta.h, d->doc_h, ta.h, d->thumb_off);
                if (s != d->scroll) { d->scroll = s; draw_doc(w); }
                return true;
            }
            if (d->selecting && (e->buttons & SHRED_MOUSE_LEFT)) {
                int p = pos_at(w, e->x, e->y);
                if (p != d->cur) { d->cur = p; show_cursor(w); }
                return true;
            }
            int t = tool_at(e->x, e->y);
            if (t != d->tool_hot) {
                d->tool_hot = t;
                draw_tools(w);
                draw_status(w, t >= 0 ? tool_tip[t] : NULL);
            }
            return gw_form_event(&d->form, e);
        }
        case GUI_EV_MOUSE_UP: {
            d->selecting = d->thumb_drag = false;
            if (d->tool_down >= 0) {
                int t = d->tool_down;
                d->tool_down = -1;
                draw_tools(w);
                if (tool_at(e->x, e->y) == t) tool_click(w, t);
                return true;
            }
            return gw_form_event(&d->form, e);
        }
    }
    return false;
}

static void wp_destroy(gui_win_t *w) {
    wp_t *d = w->data;
    if (menu_win == w) menu_win = NULL;
    if (find_win == w) find_win = NULL;
    gui_free(d->u);
    gui_free(d->upool);
    for (int i = 0; i < d->form.n; i++) gui_free(d->form.g[i]);
    gui_free(d->text);
    gui_free(d->sty);
    gui_free(d->para);
    gui_free(d->rows);
    gui_free(d);
}

void gui_wordpad_open(const char *path) {
    gui_win_t *w = gui_window_new("Untitled - WordPad", icon_wordpad16, WP_W, WP_H, GUI_WIN_NORMAL);
    if (!w) return;
    wp_t *d = gui_alloc(sizeof *d);
    char *text = gui_alloc(TEXT_CAP);
    uint16_t *sty = gui_alloc(TEXT_CAP * sizeof(uint16_t));
    uint8_t *para = gui_alloc(TEXT_CAP);
    row_t *rows = gui_alloc(ROWS_CAP * sizeof(row_t));
    if (!d || !text || !sty || !para || !rows) {
        gui_free(d); gui_free(text); gui_free(sty); gui_free(para); gui_free(rows);
        gui_window_close(w);
        gui_message("WordPad", "Not enough memory for another WordPad.");
        return;
    }
    memset(d, 0, sizeof *d);
    d->text = text; d->sty = sty; d->para = para; d->rows = rows;
    d->u = gui_alloc(UNDO_MAX * sizeof(wundo_t));
    d->upool = d->u ? gui_alloc(UNDO_POOL) : NULL;
    if (!d->upool) { gui_free(d->u); d->u = NULL; }
    d->want_x = -1;
    d->pending = -1;
    d->tool_hot = d->tool_down = -1;
    w->data = d;
    w->min_w = 420;
    w->min_h = 160;
    gw_form_init(&d->form, w);
    d->menubar = gw_add(&d->form, GW_MENUBAR, 0, 0, WP_W, MENU_H, NULL);
    if (!d->menubar) { gui_window_close(w); return; }
    d->menubar->menus = menus;
    d->menubar->nmenus = 3;
    d->menubar->on_menubar = open_menu;
    d->form.focus = NULL;
    w->paint = wp_paint;
    w->event = wp_event;
    w->destroy = wp_destroy;
    new_doc(w);
    if (path) load(w, path);
    gui_window_repaint(w);
    title_update(w);
}
