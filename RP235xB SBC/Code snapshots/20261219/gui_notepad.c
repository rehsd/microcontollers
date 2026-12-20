// shredx Notepad: plain text files, edited with the keyboard and mouse.
// The text is kept in PSRAM (up to 512 KB) with '\n' line ends; a file that
// came with CR LF line ends is saved with them again.
//
// Undo and redo (Ctrl+Z, Ctrl+Y): every change is one "replace this stretch
// with that text", kept with what it removed and what it put in (64 KB of
// text and 1024 changes; the oldest go first). Typing runs together into
// a step a word long, as does backspacing; Replace all is one step.
// Find and Replace (Ctrl+F, F3, Shift+F3, Ctrl+H) in a small window of
// their own beside the text.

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
#include "keyboard.h"

#define NP_W        500
#define NP_H        340
#define TEXT_CAP    (512 * 1024)
#define LINES_CAP   32768
#define MENU_H      22
#define STATUS_H    20
#define TAB_SPACES  4
#define UNDO_POOL   (64 * 1024)
#define UNDO_MAX    1024

enum { K_OTHER, K_TYPE, K_BACK, K_DEL };    // (typing and deleting run together into one step)

typedef struct {
    int pos, del, ins;              // at pos, del bytes were replaced by ins bytes
    uint32_t off;                   // in the pool: the del bytes, then the ins bytes
    int cur, anchor;                // before
    uint16_t group;                 // one undo step: all the changes with this number
    uint8_t kind;
} undo_t;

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
    int wrap_cols;                  // word wrap: rows this many columns wide (0: off)
    undo_t *u;                      // undo: the changes, oldest first
    char *upool;
    int nu, uhead;                  // how many kept; how many are applied (the rest can be redone)
    uint32_t upool_len;
    uint16_t ugroup;
    int saved_at;                   // uhead when last saved (-1: not reachable by undo)
    uint8_t kind;                   // what the next change is (K_...)
    bool hold_group;                // (Replace all: its changes are one step)
    gui_win_t *find;                // its Find / Replace window, if open
} np_t;

static bool wrap_on;                // Format > Word wrap, for each new Notepad too (while shredx runs)
static gui_win_t *menu_win_goto;    // (the window a Go to line box is for)

static const char *const menus[] = { "File", "Edit", "Format" };
static const char *const file_items[] = { "New\tCtrl+N", "Open...\tCtrl+O", "Save\tCtrl+S", "Save as...", "-", "Close\tAlt+F4" };
static const char *const edit_items[] = { "Undo\tCtrl+Z", "Redo\tCtrl+Y", "-", "Cut\tCtrl+X", "Copy\tCtrl+C", "Paste\tCtrl+V",
                                         "Delete\tDel", "-", "Find...\tCtrl+F", "Find next\tF3", "Replace...\tCtrl+H",
                                         "Go to line...\tCtrl+G", "-", "Select all\tCtrl+A" };
#define N_EDIT_ITEMS 14
enum { E_UNDO, E_REDO, E_CUT = 3, E_COPY, E_PASTE, E_DELETE, E_FIND = 8, E_NEXT, E_REPLACE, E_GOTO, E_ALL = 13 };
static bool colors_on = true;       // Format > Syntax colors (QBasic and C files)

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

// The rows shown: one per line, or with word wrap, each line broken after the
// last space that fits (a word longer than a row is cut). Spaces at a break
// stay at the end of the row above.
static void index_lines(np_t *n) {
    n->nlines = 1;
    n->lines[0] = 0;
    int wc = n->wrap_cols, col = 0, brk = -1, start = 0;
    for (int i = 0; i < n->len && n->nlines < LINES_CAP; i++) {
        char c = n->text[i];
        if (c == '\n') { n->lines[n->nlines++] = (uint32_t)(i + 1); start = i + 1; col = 0; brk = -1; continue; }
        if (!wc || c == '\r') continue;
        if (col >= wc) {
            if (c == ' ') continue;                         // spaces hang past the edge
            int b = brk > start ? brk : i;
            n->lines[n->nlines++] = (uint32_t)b;
            start = b;
            brk = -1;
            col = 0;
            for (int k = b; k < i; k++) if (n->text[k] != '\r') col++;
            if (n->nlines >= LINES_CAP) break;
        }
        col++;
        if (c == ' ') brk = i + 1;
    }
}

// The start of the line (not the row) pos is in
static int para_start(np_t *n, int pos) {
    while (pos > 0 && n->text[pos - 1] != '\n') pos--;
    return pos;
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
    if (line + 1 >= n->nlines) return n->len;
    int next = (int)n->lines[line + 1];
    return n->text[next - 1] == '\n' || n->text[next - 1] == ' ' ? next - 1 : next;   // (a wrapped row: before its last space)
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

// The text itself: [a, b) becomes t (k bytes)
static void raw_replace(np_t *n, int a, int b, const char *t, int k) {
    memmove(n->text + a + k, n->text + b, (size_t)(n->len - b));
    if (k) memcpy(n->text + a, t, (size_t)k);
    n->len += k - (b - a);
}

static void undo_clear(np_t *n) {
    n->nu = n->uhead = 0;
    n->upool_len = 0;
    n->saved_at = 0;
}

static void undo_drop_oldest(np_t *n) {
    uint32_t sz = (uint32_t)(n->u[0].del + n->u[0].ins);
    memmove(n->upool, n->upool + sz, n->upool_len - sz);
    n->upool_len -= sz;
    memmove(&n->u[0], &n->u[1], sizeof n->u[0] * (size_t)(n->nu - 1));
    n->nu--;
    for (int i = 0; i < n->nu; i++) n->u[i].off -= sz;
    n->uhead--;
    n->saved_at = n->saved_at > 0 ? n->saved_at - 1 : -1;
}

static bool is_gap(char c) { return c == ' ' || c == '\n' || c == '\t'; }

// Note a change in the undo list (before it's made: the removed text is still there)
static void undo_note(np_t *n, int a, int b, const char *t, int k) {
    if (!n->u) return;
    if (n->nu > n->uhead) {                                 // (a new change: what could be redone goes)
        n->nu = n->uhead;
        n->upool_len = n->nu ? n->u[n->nu - 1].off + (uint32_t)(n->u[n->nu - 1].del + n->u[n->nu - 1].ins) : 0;
        if (n->saved_at > n->uhead) n->saved_at = -1;
    }
    undo_t *l = n->nu ? &n->u[n->nu - 1] : NULL;
    int del = b - a;
    bool same = l && n->uhead == n->nu && n->uhead != n->saved_at && l->kind == n->kind && !n->hold_group;
    // Typing on: a character at the end of the last typed run (a new word starts a new step)
    if (same && n->kind == K_TYPE && del == 0 && k == 1 && l->del == 0 && a == l->pos + l->ins
        && !(is_gap(n->text[a - 1]) && !is_gap(t[0])) && n->upool_len < UNDO_POOL) {
        n->upool[n->upool_len++] = t[0];
        l->ins++;
        return;
    }
    // Backspace on: one before the last run (put first); Delete on: one at the same place (put after)
    if (same && (n->kind == K_BACK || n->kind == K_DEL) && k == 0 && del == 1 && l->ins == 0
        && n->upool_len < UNDO_POOL && !is_gap(n->text[a])) {
        if (n->kind == K_BACK && b == l->pos) {
            memmove(n->upool + l->off + 1, n->upool + l->off, (size_t)l->del);
            n->upool[l->off] = n->text[a];
            l->pos = a;
            l->del++;
            n->upool_len++;
            return;
        }
        if (n->kind == K_DEL && a == l->pos) {
            n->upool[n->upool_len++] = n->text[a];
            l->del++;
            return;
        }
    }
    uint32_t need = (uint32_t)(del + k);
    if (need > UNDO_POOL) { undo_clear(n); n->saved_at = -1; return; }   // (too big to keep: no undo past here)
    while (n->nu && (n->upool_len + need > UNDO_POOL || n->nu >= UNDO_MAX)) undo_drop_oldest(n);
    undo_t *r = &n->u[n->nu++];
    r->pos = a;
    r->del = del;
    r->ins = k;
    r->off = n->upool_len;
    r->cur = n->cur;
    r->anchor = n->anchor;
    r->kind = n->kind;
    if (!n->hold_group || !l) n->ugroup++;
    r->group = n->ugroup;
    memcpy(n->upool + n->upool_len, n->text + a, (size_t)del);
    if (k) memcpy(n->upool + n->upool_len + del, t, (size_t)k);
    n->upool_len += need;
    n->uhead = n->nu;
}

// Every change goes through here: [a, b) becomes t (k bytes); returns k (cut to the room left)
static int replace(np_t *n, int a, int b, const char *t, int k) {
    if (n->len - (b - a) + k > TEXT_CAP) k = TEXT_CAP - n->len + (b - a);
    if (k < 0) k = 0;
    if (a >= b && k == 0) return 0;
    undo_note(n, a, b, t, k);
    raw_replace(n, a, b, t, k);
    n->modified = true;
    return k;
}

static void delete_range(np_t *n, int a, int b) {
    if (a < b) replace(n, a, b, NULL, 0);
}

static bool insert(np_t *n, const char *t, int k) {
    int a = sel_a(n), b = sel_b(n);
    k = replace(n, a, b, t, k);
    n->cur = n->anchor = a + k;
    return k > 0;
}

static bool undo(np_t *n) {
    if (!n->uhead) return false;
    uint16_t g = n->u[n->uhead - 1].group;
    while (n->uhead && n->u[n->uhead - 1].group == g) {
        undo_t *r = &n->u[--n->uhead];
        raw_replace(n, r->pos, r->pos + r->ins, n->upool + r->off, r->del);
        n->cur = r->cur;
        n->anchor = r->anchor;
    }
    n->modified = n->uhead != n->saved_at;
    return true;
}

static bool redo(np_t *n) {
    if (n->uhead >= n->nu) return false;
    uint16_t g = n->u[n->uhead].group;
    while (n->uhead < n->nu && n->u[n->uhead].group == g) {
        undo_t *r = &n->u[n->uhead++];
        raw_replace(n, r->pos, r->pos + r->del, n->upool + r->off + r->del, r->ins);
        n->cur = n->anchor = r->pos + r->ins;
    }
    n->modified = n->uhead != n->saved_at;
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

// ---- Syntax colors: QBasic (.BAS) and C (.C, .H) ----

enum { L_NONE, L_BAS, L_C };
#define SC_TEXT     GUI_C_TEXT
#define SC_KEY      VIDEO_RGB(0, 0, 219)
#define SC_COMMENT  VIDEO_RGB(0, 128, 0)
#define SC_STRING   VIDEO_RGB(164, 0, 0)
#define SC_NUMBER   VIDEO_RGB(128, 0, 128)
#define SC_PRE      VIDEO_RGB(146, 73, 0)

static int lang_of(const np_t *n) {
    if (!colors_on) return L_NONE;
    const char *d = strrchr(n->path, '.');
    if (!d || strchr(d, '/') || strchr(d, '\\')) return L_NONE;
    if (!strcasecmp(d, ".bas") || !strcasecmp(d, ".bi")) return L_BAS;
    if (!strcasecmp(d, ".c") || !strcasecmp(d, ".h") || !strcasecmp(d, ".cpp")) return L_C;
    return L_NONE;
}

static const char *const bas_words[] = {
    "ABS", "AND", "AS", "ASC", "ATN", "BEEP", "BLOAD", "BSAVE", "CALL", "CASE", "CDBL", "CHAIN", "CHDIR", "CHR$", "CINT",
    "CIRCLE", "CLEAR", "CLNG", "CLOSE", "CLS", "COLOR", "COMMON", "CONST", "COS", "CSNG", "CSRLIN", "DATA", "DATE$",
    "DECLARE", "DEF", "DEFDBL", "DEFINT", "DEFLNG", "DEFSNG", "DEFSTR", "DIM", "DO", "DOUBLE", "DRAW", "ELSE", "ELSEIF",
    "END", "ENVIRON$", "EOF", "EQV", "ERASE", "ERL", "ERR", "ERROR", "EXIT", "EXP", "FIELD", "FILES", "FIX", "FOR",
    "FREEFILE", "FUNCTION", "GET", "GOSUB", "GOTO", "HEX$", "IF", "IMP", "INKEY$", "INP", "INPUT", "INPUT$", "INSTR",
    "INT", "INTEGER", "IS", "KEY", "KILL", "LBOUND", "LCASE$", "LEFT$", "LEN", "LET", "LINE", "LOC", "LOCATE", "LOF",
    "LOG", "LONG", "LOOP", "LSET", "LTRIM$", "MID$", "MKDIR", "MOD", "NAME", "NEXT", "NOT", "OCT$", "ON", "OPEN",
    "OPTION", "OR", "OUT", "OUTPUT", "PAINT", "PALETTE", "PCOPY", "PEEK", "PLAY", "PMAP", "POINT", "POKE", "POS", "PRESET",
    "PRINT", "PSET", "PUT", "RANDOM", "RANDOMIZE", "READ", "REDIM", "RESET", "RESTORE", "RESUME", "RETURN", "RIGHT$",
    "RMDIR", "RND", "RSET", "RTRIM$", "RUN", "SCREEN", "SEEK", "SELECT", "SGN", "SHARED", "SHELL", "SIN", "SINGLE",
    "SLEEP", "SOUND", "SPACE$", "SPC", "SQR", "STATIC", "STEP", "STOP", "STR$", "STRING", "STRING$", "SUB", "SWAP",
    "SYSTEM", "TAB", "TAN", "THEN", "TIME$", "TIMER", "TO", "TYPE", "UBOUND", "UCASE$", "UNTIL", "USING", "VAL", "VIEW",
    "WAIT", "WEND", "WHILE", "WIDTH", "WINDOW", "WRITE", "XOR", NULL };
static const char *const c_words[] = {
    "auto", "bool", "break", "case", "char", "const", "continue", "default", "do", "double", "else", "enum", "extern",
    "false", "float", "for", "goto", "if", "inline", "int", "long", "NULL", "register", "return", "short", "signed",
    "sizeof", "static", "struct", "switch", "true", "typedef", "union", "unsigned", "void", "volatile", "while",
    "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "size_t", NULL };

static bool is_word_of(const char *const *list, const char *s, int k, bool nocase) {
    for (int i = 0; list[i]; i++)
        if ((int)strlen(list[i]) == k && !(nocase ? strncasecmp(list[i], s, (size_t)k) : strncmp(list[i], s, (size_t)k))) return true;
    return false;
}

// C: is pos inside a /* comment */? Looked for back from the first row's line
// (64 KB at most), then carried on forward to the rows after it
static int bc_pos = -1;
static bool bc_in;
static bool in_block_comment(const np_t *n, int pos) {
    if (bc_pos < 0 || pos < bc_pos || pos - bc_pos > 65536) {
        bc_in = false;
        for (int i = pos - 2, stop = pos > 65536 ? pos - 65536 : 0; i >= stop; i--) {
            if (n->text[i] == '*' && n->text[i + 1] == '/') break;
            if (n->text[i] == '/' && n->text[i + 1] == '*') { bc_in = true; break; }
        }
    } else {
        for (int i = bc_pos; i + 1 < pos; i++) {
            if (!bc_in && n->text[i] == '/' && n->text[i + 1] == '/') { while (i + 1 < pos && n->text[i] != '\n') i++; }
            else if (!bc_in && n->text[i] == '/' && n->text[i + 1] == '*') { bc_in = true; i++; }
            else if (bc_in && n->text[i] == '*' && n->text[i + 1] == '/') { bc_in = false; i++; }
        }
    }
    bc_pos = pos;
    return bc_in;
}

#define COLOR_MAX 1024
static uint8_t __uninitialized_psram("gui_notepad") row_color[COLOR_MAX];

// The colors of text[from..to), worked out from the start of its line (ps)
static void color_span(const np_t *n, int lang, int ps, int from, int to) {
    int span = to - from > COLOR_MAX ? COLOR_MAX : to - from;
    memset(row_color, SC_TEXT, (size_t)(span > 0 ? span : 0));
    if (lang == L_NONE || span <= 0) return;
    const char *t = n->text;
    int i = ps;
    bool block = lang == L_C && in_block_comment(n, ps);
    bool pre = false;
    if (lang == L_C) {                                      // a # line
        int k = ps;
        while (k < n->len && (t[k] == ' ' || t[k] == '\t')) k++;
        pre = k < n->len && t[k] == '#';
    }
    while (i < to) {
        int a = i;
        uint8_t c = pre ? SC_PRE : SC_TEXT;
        char ch = t[i];
        if (block) {                                        // C: to the */
            while (i < to && !(t[i] == '*' && i + 1 < n->len && t[i + 1] == '/') && t[i] != '\n') i++;
            if (i < to && t[i] == '*') { i += 2; block = false; }
            c = SC_COMMENT;
        } else if (ch == '\n') { i++; }
        else if ((lang == L_BAS && ch == '\'') || (lang == L_C && ch == '/' && i + 1 < n->len && t[i + 1] == '/')) {
            while (i < to && t[i] != '\n') i++;           // to the line's end
            c = SC_COMMENT;
        } else if (lang == L_C && ch == '/' && i + 1 < n->len && t[i + 1] == '*') {
            i += 2;
            block = true;
            c = SC_COMMENT;
            while (i < to && t[i] != '\n' && !(t[i] == '*' && i + 1 < n->len && t[i + 1] == '/')) i++;
            if (i < to && t[i] == '*') { i += 2; block = false; }
        } else if (ch == '"' || (lang == L_C && ch == '\'')) {
            i++;
            while (i < to && t[i] != ch && t[i] != '\n') { if (lang == L_C && t[i] == '\\') i++; i++; }
            if (i < to && t[i] == ch) i++;
            c = SC_STRING;
        } else if (isdigit((unsigned char)ch) || (ch == '&' && lang == L_BAS && i + 1 < n->len && strchr("HhOo", t[i + 1]))) {
            i++;
            while (i < to && (isalnum((unsigned char)t[i]) || t[i] == '.')) i++;
            if (!pre) c = SC_NUMBER;
        } else if (isalpha((unsigned char)ch) || ch == '_') {
            while (i < to && (isalnum((unsigned char)t[i]) || t[i] == '_')) i++;
            if (lang == L_BAS && i < n->len && t[i] == '$') i++;
            int k = i - a;
            if (lang == L_BAS && k == 3 && !strncasecmp(t + a, "REM", 3)) {     // REM: a comment
                while (i < to && t[i] != '\n') i++;
                c = SC_COMMENT;
            } else if (lang == L_BAS ? is_word_of(bas_words, t + a, k, true) : is_word_of(c_words, t + a, k, false)) {
                if (!pre) c = SC_KEY;
            }
        } else i++;
        for (int k = a; k < i && k < to; k++) if (k >= from && k - from < COLOR_MAX) row_color[k - from] = c;
    }
}

static void draw_text(gui_win_t *w) {
    np_t *n = w->data;
    int lang = lang_of(n);
    bc_pos = -1;
    gfx_rect_t ta = text_area(w);
    gfx_surf_t s = gfx_sub(&w->client, ta.x, ta.y, ta.w, ta.h);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    int rows = rows_shown(w), a = sel_a(n), b = sel_b(n);
    bool active = gui_window_active(w);
    int cur_line = line_of(n, n->cur);
    for (int r = 0; r <= rows && n->top + r < n->nlines; r++) {
        int line = n->top + r, p = (int)n->lines[line], e = line_end(n, line), y = r * CH, col = 0;
        if (lang != L_NONE) color_span(n, lang, para_start(n, p), p, e);
        for (int i = p; i <= e; i++) {
            bool selected = i >= a && i < b;
            char c = i < e ? n->text[i] : ' ';
            int x = 2 + (col - n->left) * CW;
            if (i == e && !(selected && e < n->len && n->text[e] == '\n')) break;  // (the line end shows only as selected)
            if (c == '\r') continue;
            if (x >= 0 && x < s.w) {
                if (selected) gfx_fill(&s, x, y, CW, CH, active ? GUI_C_SELECT : VIDEO_RGB(219, 219, 255));
                char one[2] = { c == '\t' ? ' ' : c, 0 };
                uint8_t fg = lang != L_NONE && i < e && i - p < COLOR_MAX ? row_color[i - p] : GUI_C_TEXT;
                gfx_text(&s, x, y, &font_term, one, fg, GFX_NONE, 0);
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
    int row = line_of(n, n->cur), line = row, p0 = para_start(n, n->cur), col = n->cur - p0;
    if (n->wrap_cols) {                                     // count real lines, not rows
        line = 0;
        for (int r = 1; r <= row; r++) if (n->text[n->lines[r] - 1] == '\n') line++;
    }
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
    if (n->left < 0 || n->wrap_cols) n->left = 0;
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
    undo_clear(n);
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
    n->saved_at = n->uhead;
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
    undo_clear(n);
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

static void find_open(gui_win_t *w, bool with_replace);
static bool find_next(gui_win_t *w, bool back, bool quiet);

static void move_to(gui_win_t *w, int pos, bool shift);

// Edit > Go to line: the line's number (lines as the file has them, not word wrap's rows)
static void goto_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    if (!text || w != menu_win_goto) return;
    np_t *n = w->data;
    long want = strtol(text, NULL, 10);
    if (want < 1) return;
    int pos = 0;
    for (long line = 1; line < want && pos < n->len; pos++) if (n->text[pos] == '\n') line++;
    move_to(w, pos, false);
}

static void goto_ask(gui_win_t *w) {
    np_t *n = w->data;
    char now[16];
    int line = 1;
    for (int i = 0; i < n->cur; i++) if (n->text[i] == '\n') line++;
    snprintf(now, sizeof now, "%d", line);
    menu_win_goto = w;
    gui_input(w, "Go to line", "Line number:", now, goto_done, w);
}

static void edit_cmd(gui_win_t *w, int i) {
    np_t *n = w->data;
    switch (i) {
        case E_UNDO: if (undo(n)) edited(w); break;
        case E_REDO: if (redo(n)) edited(w); break;
        case E_CUT: copy_sel(n); { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; } edited(w); break;
        case E_COPY: copy_sel(n); break;
        case E_PASTE: paste(w); break;
        case E_DELETE: if (sel_b(n) > sel_a(n)) { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; edited(w); } break;
        case E_FIND: find_open(w, false); break;
        case E_NEXT: find_next(w, false, false); break;
        case E_REPLACE: find_open(w, true); break;
        case E_GOTO: goto_ask(w); break;
        case E_ALL: n->anchor = 0; n->cur = n->len; show_cursor(w); break;
    }
}

// Word wrap on or off (or the window's width changed): the rows again
static void set_wrap(gui_win_t *w, bool on) {
    np_t *n = w->data;
    int cols = cols_shown(w) - 1;                           // (room for the cursor at a row's end)
    n->wrap_cols = on ? (cols < 8 ? 8 : cols) : 0;
    index_lines(n);
    int rows = rows_shown(w);
    if (n->top > n->nlines - rows) n->top = n->nlines - rows;
    if (n->top < 0) n->top = 0;
    n->want_col = -1;
    show_cursor(w);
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
    } else if (which == 2) {
        if (i == 0) { wrap_on = !n->wrap_cols; set_wrap(w, wrap_on); }
        if (i == 1) { colors_on = !colors_on; gui_window_repaint(w); }
    } else edit_cmd(w, i);
}

static void open_menu(gw_t *g, int menu, int sx, int sy) {
    menu_win = g->form->win;
    if (menu == 0) gui_menu(menu_win, sx, sy, file_items, 6, menu_chosen, (void *)0);
    else if (menu == 1) gui_menu(menu_win, sx, sy, edit_items, N_EDIT_ITEMS, menu_chosen, (void *)1);
    else {
        static const char *items[2];
        items[0] = ((np_t *)menu_win->data)->wrap_cols ? "Word wrap\tOn" : "Word wrap\tOff";
        items[1] = colors_on ? "Syntax colors\tOn" : "Syntax colors\tOff";
        gui_menu(menu_win, sx, sy, items, 2, menu_chosen, (void *)2);
    }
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

// (is this window still open)
static bool index_of_np(gui_win_t *w) {
    for (int i = 0; i < gui_window_count(); i++) if (gui_window_at(i) == w) return true;
    return false;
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
            case HID_KEY_A: edit_cmd(w, E_ALL); return true;
            case HID_KEY_C: edit_cmd(w, E_COPY); return true;
            case HID_KEY_X: edit_cmd(w, E_CUT); return true;
            case HID_KEY_V: edit_cmd(w, E_PASTE); return true;
            case HID_KEY_Z: edit_cmd(w, shift ? E_REDO : E_UNDO); return true;
            case HID_KEY_Y: edit_cmd(w, E_REDO); return true;
            case HID_KEY_F: edit_cmd(w, E_FIND); return true;
            case HID_KEY_H: edit_cmd(w, E_REPLACE); return true;
            case HID_KEY_G: edit_cmd(w, E_GOTO); return true;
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
        case HID_KEY_F3: find_next(w, shift, false); return true;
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
            for (int i = para_start(n, n->cur); i < n->len && n->text[i] == ' ' && k < 63; i++) buf[k++] = ' ';
            insert(n, buf, k);
            edited(w);
            return true;
        }
        case HID_KEY_TAB: {
            int col = n->cur - para_start(n, n->cur);
            char sp[TAB_SPACES];
            memset(sp, ' ', sizeof sp);
            insert(n, sp, TAB_SPACES - col % TAB_SPACES);
            edited(w);
            return true;
        }
        case HID_KEY_BACKSPACE:
            if (sel_b(n) == sel_a(n)) { if (!n->cur) return true; n->anchor = n->cur - 1; n->kind = K_BACK; }
            { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; }
            n->kind = K_OTHER;
            edited(w);
            return true;
        case HID_KEY_DELETE:
            if (sel_b(n) == sel_a(n)) { if (n->cur >= n->len) return true; n->anchor = n->cur + 1; n->kind = K_DEL; }
            { int a = sel_a(n); delete_range(n, a, sel_b(n)); n->cur = n->anchor = a; }
            n->kind = K_OTHER;
            edited(w);
            return true;
    }
    char c = gui_key_char(key, mods);
    if (!c) return false;
    n->kind = sel_b(n) == sel_a(n) ? K_TYPE : K_OTHER;      // (typing over a selection: a step of its own)
    insert(n, &c, 1);
    n->kind = K_OTHER;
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
            if (n->wrap_cols) set_wrap(w, true);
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
    if (n->find) { gui_win_t *f = n->find; n->find = NULL; gui_window_close(f); }
    gui_free(n->u);
    gui_free(n->upool);
    for (int i = 0; i < n->form.n; i++) gui_free(n->form.g[i]);
    gui_free(n->text);
    gui_free(n->lines);
    gui_free(n);
}

// ---------------------------------------------------------------------------
// Find and Replace: a small window of its own (one for each Notepad)
// ---------------------------------------------------------------------------

#define FD_W    360
static char find_text[96], repl_text[96];      // (kept for the next Find, and F3; SRAM, so not long)
static bool find_case, find_wrap = true;

typedef struct {
    gw_form_t form;
    gui_win_t *np;
    gw_t *what, *with, *b_case, *b_wrap, *b_next, *b_prev, *b_repl, *b_all, *status;
} fd_t;

static bool match_at(np_t *n, int p, const char *t, int k) {
    if (p < 0 || p + k > n->len) return false;
    return find_case ? memcmp(n->text + p, t, (size_t)k) == 0 : strncasecmp(n->text + p, t, (size_t)k) == 0;
}

// Where the text is next found from 'from' (back: the last before 'from'); -1
static int search(np_t *n, int from, bool back, bool wrap, const char *t, int k) {
    if (!k) return -1;
    if (!back) {
        for (int p = from; p + k <= n->len; p++) if (match_at(n, p, t, k)) return p;
        if (wrap) for (int p = 0; p < from && p + k <= n->len; p++) if (match_at(n, p, t, k)) return p;
    } else {
        for (int p = from - k; p >= 0; p--) if (match_at(n, p, t, k)) return p;
        if (wrap) for (int p = n->len - k; p > from - k && p >= 0; p--) if (match_at(n, p, t, k)) return p;
    }
    return -1;
}

static void fd_say(np_t *n, const char *msg) {
    if (!n->find) return;
    fd_t *d = n->find->data;
    gw_set_text(d->status, msg);
    gw_redraw(d->status);
}

static void fd_take(np_t *n) {                       // the window's boxes into the kept settings
    if (!n->find) return;
    fd_t *d = n->find->data;
    snprintf(find_text, sizeof find_text, "%s", d->what->text);
    if (d->with) snprintf(repl_text, sizeof repl_text, "%s", d->with->text);
    find_case = d->b_case->checked;
    find_wrap = d->b_wrap->checked;
}

static bool find_next(gui_win_t *w, bool back, bool quiet) {
    np_t *n = w->data;
    fd_take(n);
    int k = (int)strlen(find_text);
    if (!k) { if (!n->find) find_open(w, false); return false; }
    int p = search(n, back ? sel_a(n) : sel_b(n), back, find_wrap, find_text, k);
    if (p < 0) {
        char m[GW_TEXT_MAX + 24];
        snprintf(m, sizeof m, "Can't find \"%s\".", find_text);
        if (n->find) fd_say(n, m);
        else if (!quiet) gui_message("Notepad", m);
        return false;
    }
    bool wrapped = back ? p >= sel_a(n) : p < sel_b(n);
    n->anchor = p;
    n->cur = p + k;
    n->want_col = -1;
    show_cursor(w);
    fd_say(n, wrapped ? "Went round to the other end." : "");
    return true;
}

static void fd_next(gw_t *g) { fd_t *d = g->form->win->data; find_next(d->np, false, false); }
static void fd_prev(gw_t *g) { fd_t *d = g->form->win->data; find_next(d->np, true, false); }

static void fd_replace(gw_t *g) {
    fd_t *d = g->form->win->data;
    gui_win_t *w = d->np;
    np_t *n = w->data;
    fd_take(n);
    int k = (int)strlen(find_text);
    if (k && sel_b(n) - sel_a(n) == k && match_at(n, sel_a(n), find_text, k)) {    // the one selected: replaced
        insert(n, repl_text, (int)strlen(repl_text));
        edited(w);
    }
    find_next(w, false, false);
}

static void fd_all(gw_t *g) {
    fd_t *d = g->form->win->data;
    gui_win_t *w = d->np;
    np_t *n = w->data;
    fd_take(n);
    int k = (int)strlen(find_text), rk = (int)strlen(repl_text), count = 0;
    if (!k) return;
    n->ugroup++;                                    // (one undo step for all of them)
    n->hold_group = true;
    for (int p = search(n, 0, false, false, find_text, k); p >= 0; p = search(n, p + rk, false, false, find_text, k)) {
        if (n->len - k + rk > TEXT_CAP) break;
        n->anchor = p;
        n->cur = p + k;
        insert(n, repl_text, rk);
        count++;
    }
    n->hold_group = false;
    char m[64];
    if (count) snprintf(m, sizeof m, "Replaced %d time%s (Ctrl+Z puts them all back).", count, count == 1 ? "" : "s");
    else snprintf(m, sizeof m, "Can't find \"%.30s\".", find_text);
    if (count) edited(w);
    fd_say(n, m);
}

static void fd_paint(gui_win_t *w) {
    fd_t *d = w->data;
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_FACE);
    gw_form_paint(&d->form);
}

static bool fd_event(gui_win_t *w, const gui_event_t *e) {
    fd_t *d = w->data;
    if (e->type == GUI_EV_KEY) {
        if (e->key == HID_KEY_ESCAPE) { gui_window_close(w); return true; }
        if (e->key == HID_KEY_F3) { find_next(d->np, e->mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT), false); return true; }
    }
    return gw_form_event(&d->form, e);
}

static void fd_destroy(gui_win_t *w) {
    fd_t *d = w->data;
    if (index_of_np(d->np)) ((np_t *)d->np->data)->find = NULL;
    for (int i = 0; i < d->form.n; i++) gui_free(d->form.g[i]);
    gui_free(d);
}

static void find_open(gui_win_t *w, bool with_replace) {
    np_t *n = w->data;
    if (sel_b(n) > sel_a(n) && sel_b(n) - sel_a(n) < (int)sizeof find_text && !memchr(n->text + sel_a(n), '\n', (size_t)(sel_b(n) - sel_a(n)))) {
        memcpy(find_text, n->text + sel_a(n), (size_t)(sel_b(n) - sel_a(n)));      // the selection, to look for
        find_text[sel_b(n) - sel_a(n)] = '\0';
    }
    if (n->find) {                                  // open already: the other kind closes so this one can open
        fd_t *d = n->find->data;
        if ((d->with != NULL) == with_replace) {
            gw_set_text(d->what, find_text);
            gui_window_show(n->find);
            gw_focus(d->what);
            return;
        }
        gui_window_close(n->find);
    }
    int h = with_replace ? 150 : 100;
    gui_win_t *f = gui_window_new(with_replace ? "Replace" : "Find", icon_notepad16, FD_W, h, GUI_WIN_DIALOG);
    if (!f) return;
    fd_t *d = gui_alloc(sizeof *d);
    if (!d) { gui_window_close(f); return; }
    memset(d, 0, sizeof *d);
    d->np = w;
    f->data = d;
    gw_form_init(&d->form, f);
    d->form.bg = GUI_C_FACE;
    int y = 10;
    gw_add(&d->form, GW_LABEL, 10, y + 2, 80, 20, "Find what:");
    d->what = gw_add(&d->form, GW_TEXT, 92, y, 160, 22, find_text);
    y += 30;
    if (with_replace) {
        gw_add(&d->form, GW_LABEL, 10, y + 2, 80, 20, "Replace with:");
        d->with = gw_add(&d->form, GW_TEXT, 92, y, 160, 22, repl_text);
        y += 30;
    }
    d->b_case = gw_add(&d->form, GW_BUTTON, 10, y, 110, 20, "Match case");
    d->b_wrap = gw_add(&d->form, GW_BUTTON, 128, y, 120, 20, "Wrap around");
    d->status = gw_add(&d->form, GW_LABEL, 10, h - 28, FD_W - 20, 20, "");
    int bx = FD_W - 96;
    d->b_next = gw_add(&d->form, GW_BUTTON, bx, 10, 86, 24, "Find next");
    d->b_prev = gw_add(&d->form, GW_BUTTON, bx, 40, 86, 24, "Previous");
    if (with_replace) {
        d->b_repl = gw_add(&d->form, GW_BUTTON, bx, 70, 86, 24, "Replace");
        d->b_all = gw_add(&d->form, GW_BUTTON, bx, 100, 86, 24, "Replace all");
    }
    if (!d->what || !d->b_case || !d->b_wrap || !d->status || !d->b_next || !d->b_prev || (with_replace && (!d->with || !d->b_repl || !d->b_all))) {
        gui_window_close(f);
        return;
    }
    d->b_case->checkbox = d->b_wrap->checkbox = true;
    d->b_case->checked = find_case;
    d->b_wrap->checked = find_wrap;
    d->b_next->primary = true;
    d->b_next->on_click = fd_next;
    d->b_prev->on_click = fd_prev;
    if (with_replace) { d->b_repl->on_click = fd_replace; d->b_all->on_click = fd_all; }
    f->paint = fd_paint;
    f->event = fd_event;
    f->destroy = fd_destroy;
    n->find = f;
    gw_focus(d->what);
    d->what->anchor = 0;                            // (all selected: typing replaces it)
    d->what->cur = d->what->len;
    gui_window_repaint(f);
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
    n->u = gui_alloc(UNDO_MAX * sizeof(undo_t));             // (without room for it: no undo)
    n->upool = n->u ? gui_alloc(UNDO_POOL) : NULL;
    if (!n->upool) { gui_free(n->u); n->u = NULL; }
    n->want_col = -1;
    n->pending = -1;
    w->data = n;
    w->min_w = 240;
    w->min_h = 120;
    gw_form_init(&n->form, w);
    n->menubar = gw_add(&n->form, GW_MENUBAR, 0, 0, NP_W, MENU_H, NULL);
    if (!n->menubar) { gui_window_close(w); return; }
    n->menubar->menus = menus;
    n->menubar->nmenus = 3;
    n->menubar->on_menubar = open_menu;
    n->form.focus = NULL;
    w->paint = np_paint;
    w->event = np_event;
    w->destroy = np_destroy;
    if (wrap_on) n->wrap_cols = cols_shown(w) - 1;
    index_lines(n);
    if (path) load(w, path);
    gui_window_repaint(w);
    title_update(w);
}
