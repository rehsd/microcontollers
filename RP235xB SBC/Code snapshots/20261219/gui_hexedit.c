// shredx Hex editor: the bytes of a file, the EEPROM, or memory, in hex and
// as text side by side, 16 to a row.
//
// What it opens:
//   - a file (File > Open, or Files: right-click > Open in Hex editor), up to
//     2 MB, kept in PSRAM while it's edited; Save writes it back.
//   - the EEPROM: the whole chip, whatever its size (eebackup_capacity), read
//     once into PSRAM. Save writes only the bytes that changed, after asking
//     (it holds the passwords, keys and settings), then reads them back to
//     check; each write goes in the security log.
//   - memory, read-only and live (it's read again about twice a second):
//     the boot ROM, flash, PSRAM and SRAM, at their real addresses.
//
// Editing overwrites; nothing is inserted or deleted, so offsets never move
// (what patching a ROM or a saved game needs). Type hex digits in the hex
// column or characters in the text column; Tab moves between them. Changed
// bytes show in red until they're saved. Undo and redo (Ctrl+Z, Ctrl+Y)
// keep the last 4096 byte changes.
//
// Also: select with Shift or the mouse; Copy (Ctrl+C) gives hex text from
// the hex column ("4E 45 53 1A") or the characters from the text column, and
// Paste (Ctrl+V) overwrites from the cursor the same way; Find (Ctrl+F) bytes
// in hex or "text" in quotes, then F3 / Shift+F3; Go to (Ctrl+G) an offset,
// or an address in memory; Save selection as... writes the selected bytes
// to a file (a piece of flash or memory, say). The status bar shows the
// byte at the cursor as a number and the 16- and 32-bit values starting
// there (little-endian), and how many bytes are selected.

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
#include "eeprom.h"
#include "eebackup.h"
#include "psramctl.h"
#include "seclog.h"

#define HX_PSRAM    __uninitialized_psram("gui_hexedit")  // internal RAM is scarce

#define HX_W        486                 // inside width: 76 columns of text, the scroll bar, margins
#define HX_H        340
#define MENU_H      22
#define STATUS_H    20
#define CW          6                   // font_term: 6 x 12
#define CH          12
#define PER_ROW     16
#define FILE_MAX    (2u * 1024 * 1024)
#define UNDO_MAX    4096
#define FIND_MAX    64

// Columns (in characters) of a row: address, two spaces, 16 bytes as "XX "
// with an extra space after the eighth, a space, then the 16 characters
#define COL_HEX     10
#define COL_TEXT    (COL_HEX + PER_ROW * 3 + 2)
#define ROW_CHARS   (COL_TEXT + PER_ROW)
#define LEFT_PAD    4

enum { SRC_NONE, SRC_FILE, SRC_EEPROM, SRC_MEM };

typedef struct {
    uint32_t off;
    uint8_t  old, val;
    uint8_t  was_marked;                // the byte's red mark before this change
    uint16_t group;                     // one undo step: all the changes with this number
} hx_undo_t;

typedef struct {
    gw_form_t form;
    gw_t     *menubar;
    int       src;
    uint8_t  *buf;                      // a file's or the EEPROM's bytes (PSRAM); NULL for memory
    const volatile uint8_t *mem;        // memory: read straight from here
    uint32_t  base;                     // the address shown for byte 0
    uint32_t  size;
    uint8_t  *mark;                     // a bit per byte: changed since loaded or saved
    char      name[40];                 // for the title: the file's name, "EEPROM", "Flash"...
    char      path[256];
    uint32_t  cur, anchor;              // cursor and the other end of the selection
    bool      sel;                      // anchor..cur is selected
    bool      low;                      // typing the low nibble of the byte at cur
    bool      text_col;                 // the cursor is in the text column
    bool      selecting, thumb_drag;
    int       thumb_off;
    uint32_t  top;                      // first row shown
    hx_undo_t *u;
    int       nu, uhead;                // changes kept; how many are applied
    int       saved_at;                 // uhead when last saved (-1: not reachable)
    uint16_t  group;
    bool      group_open;               // typing the two nibbles of one byte: one step
    int       pending;                  // after "Save changes?": 0 close, 1 open a file, 2 EEPROM, 3+ memory
    int       ticks;
} hx_t;

static uint8_t HX_PSRAM find_pat[FIND_MAX];
static int     find_len;
static char    HX_PSRAM find_text[96];

static const char *const menus[] = { "File", "Edit" };
static const char *const file_items[] = {
    "Open file...\tCtrl+O", "Open the EEPROM", "-",
    "View boot ROM", "View flash", "View PSRAM", "View SRAM", "-",
    "Save\tCtrl+S", "Save as...", "Save selection as...", "-", "Close\tAlt+F4" };
#define N_FILE_ITEMS 13
enum { F_OPEN, F_EEPROM, F_ROM = 3, F_FLASH, F_PSRAM, F_SRAM, F_SAVE = 8, F_SAVEAS, F_SAVESEL, F_CLOSE = 12 };
static const char *const edit_items[] = {
    "Undo\tCtrl+Z", "Redo\tCtrl+Y", "-", "Copy\tCtrl+C", "Paste\tCtrl+V", "-",
    "Find...\tCtrl+F", "Find next\tF3", "Find previous\tShift+F3", "Go to...\tCtrl+G", "-", "Select all\tCtrl+A" };
#define N_EDIT_ITEMS 12
enum { E_UNDO, E_REDO, E_COPY = 3, E_PASTE, E_FIND = 6, E_NEXT, E_PREV, E_GOTO, E_ALL = 11 };

// The memory it can show
static const struct { const char *name; uint32_t base, size; } regions[] = {
    { "Boot ROM", 0x00000000, 0x8000 },
    { "Flash",    0x10000000, PICO_FLASH_SIZE_BYTES },
    { "PSRAM",    0x11000000, 0 },                      // (its size from psramctl)
    { "SRAM",     0x20000000, 0x82000 },                // 520 KB, scratch X and Y included
};

// ---------------------------------------------------------------------------
// Bytes
// ---------------------------------------------------------------------------

static uint8_t get(hx_t *h, uint32_t i) { return h->buf ? h->buf[i] : h->mem[i]; }
static bool marked(hx_t *h, uint32_t i) { return h->mark && (h->mark[i >> 3] & (1u << (i & 7))); }
static void set_mark(hx_t *h, uint32_t i, bool on) {
    if (!h->mark) return;
    if (on) h->mark[i >> 3] |= (uint8_t)(1u << (i & 7));
    else h->mark[i >> 3] &= (uint8_t)~(1u << (i & 7));
}
static bool read_only(hx_t *h) { return !h->buf; }
static bool modified(hx_t *h) { return h->buf && h->uhead != h->saved_at; }
static uint32_t sel_a(hx_t *h) { return h->anchor < h->cur ? h->anchor : h->cur; }
static uint32_t sel_b(hx_t *h) { return h->anchor < h->cur ? h->cur : h->anchor; }    // (inclusive)
static uint32_t rows_total(hx_t *h) { return (h->size + PER_ROW - 1) / PER_ROW; }

static void undo_clear(hx_t *h) { h->nu = h->uhead = 0; h->saved_at = 0; h->group_open = false; }

// Change one byte, as one step of undo (or part of the step being made)
static void put(hx_t *h, uint32_t i, uint8_t v) {
    if (read_only(h) || i >= h->size) return;
    uint8_t old = h->buf[i];
    if (old == v) return;
    if (h->u) {
        if (h->uhead < h->nu) {                             // a new change: what could be redone is gone
            h->nu = h->uhead;
            if (h->saved_at > h->uhead) h->saved_at = -1;
        }
        if (h->nu == UNDO_MAX) {                            // full: the oldest goes
            memmove(h->u, h->u + 1, (UNDO_MAX - 1) * sizeof *h->u);
            h->nu--; h->uhead--;
            if (h->saved_at >= 0) h->saved_at--;
        }
        hx_undo_t *e = &h->u[h->nu++];
        e->off = i; e->old = old; e->val = v; e->was_marked = marked(h, i); e->group = h->group;
        h->uhead = h->nu;
    } else h->saved_at = -1;                                // (no undo: always counts as changed)
    h->buf[i] = v;
    set_mark(h, i, true);
}

static void new_step(hx_t *h) { h->group++; h->group_open = false; }

static bool undo(hx_t *h) {
    if (!h->u || !h->uhead) return false;
    uint16_t g = h->u[h->uhead - 1].group;
    uint32_t at = 0;
    while (h->uhead && h->u[h->uhead - 1].group == g) {
        hx_undo_t *e = &h->u[--h->uhead];
        h->buf[e->off] = e->old;
        set_mark(h, e->off, e->was_marked);
        at = e->off;
    }
    h->cur = h->anchor = at;
    h->sel = h->low = false;
    h->group_open = false;
    return true;
}

static bool redo(hx_t *h) {
    if (!h->u || h->uhead >= h->nu) return false;
    uint16_t g = h->u[h->uhead].group;
    uint32_t at = 0;
    while (h->uhead < h->nu && h->u[h->uhead].group == g) {
        hx_undo_t *e = &h->u[h->uhead++];
        h->buf[e->off] = e->val;
        set_mark(h, e->off, true);
        at = e->off;
    }
    h->cur = h->anchor = at;
    h->sel = h->low = false;
    h->group_open = false;
    return true;
}

// Saved: nothing is red any more, and undoing past this point makes a byte
// differ from what was saved, so it should go red again
static void saved(hx_t *h) {
    if (h->mark) memset(h->mark, 0, (h->size + 7) / 8);
    for (int i = 0; i < h->nu; i++) h->u[i].was_marked = 1;
    h->saved_at = h->uhead;
    h->group_open = false;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static gfx_rect_t data_area(gui_win_t *w) {
    return gfx_rect(0, MENU_H, w->client.w - GW_SCROLL_W, w->client.h - MENU_H - STATUS_H);
}
static int rows_shown(gui_win_t *w) { int r = data_area(w).h / CH; return r < 1 ? 1 : r; }

static void title_update(gui_win_t *w) {
    hx_t *h = w->data;
    char t[64];
    if (h->src == SRC_NONE) snprintf(t, sizeof t, "Hex editor");
    else snprintf(t, sizeof t, "%s%s - Hex editor", modified(h) ? "*" : "", h->name);
    gui_window_title(w, t);
}

static int hex_x(int b) { return LEFT_PAD + (COL_HEX + b * 3 + (b >= 8)) * CW; }
static int text_x(int b) { return LEFT_PAD + (COL_TEXT + b) * CW; }

static void draw_data(gui_win_t *w) {
    hx_t *h = w->data;
    gfx_rect_t da = data_area(w);
    gfx_surf_t s = gfx_sub(&w->client, da.x, da.y, da.w, da.h);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    bool active = gui_window_active(w);
    if (h->src == SRC_NONE) {
        gfx_text(&s, 12, 12, &font_ui, "Open a file (Ctrl+O), the EEPROM, or a view of memory", GUI_C_TEXT_DIM, GFX_NONE, 0);
        gfx_text(&s, 12, 28, &font_ui, "from the File menu.", GUI_C_TEXT_DIM, GFX_NONE, 0);
    } else {
        // The divider between the hex and the text
        gfx_vline(&s, LEFT_PAD + (COL_TEXT - 1) * CW + CW / 2, 0, s.h, VIDEO_RGB(219, 219, 219));
        int rows = rows_shown(w);
        uint32_t a = sel_a(h), b = sel_b(h);
        uint8_t sel_c = active ? GUI_C_SELECT : VIDEO_RGB(219, 219, 255);
        for (int r = 0; r <= rows; r++) {
            uint32_t row = h->top + (uint32_t)r;
            if (row >= rows_total(h)) break;
            int y = r * CH;
            char t[12];
            snprintf(t, sizeof t, "%08lX", (unsigned long)(h->base + row * PER_ROW));
            gfx_text(&s, LEFT_PAD, y, &font_term, t, GUI_C_TEXT_DIM, GFX_NONE, 0);
            for (int k = 0; k < PER_ROW; k++) {
                uint32_t i = row * PER_ROW + (uint32_t)k;
                if (i >= h->size) break;
                uint8_t v = get(h, i);
                bool in_sel = h->sel && i >= a && i <= b;
                uint8_t fg = marked(h, i) ? VIDEO_RGB(219, 0, 0) : GUI_C_TEXT;
                int hx = hex_x(k), tx = text_x(k);
                if (in_sel) {
                    gfx_fill(&s, hx, y, 2 * CW + (k != 7 && k != 15 ? CW : 0), CH, sel_c);
                    gfx_fill(&s, tx, y, CW, CH, sel_c);
                }
                if (i == h->cur) {                          // the cursor: solid in its column, an outline in the other
                    uint8_t cc = active ? GUI_C_ACCENT : GUI_C_INACTIVE;
                    if (h->text_col) { gfx_fill(&s, tx, y, CW, CH, cc); gfx_frame(&s, hx - 1, y, 2 * CW + 2, CH, cc); }
                    else {
                        gfx_fill(&s, hx + (h->low ? CW : 0), y, CW, CH, cc);
                        gfx_frame(&s, hx - 1, y, 2 * CW + 2, CH, cc);
                        gfx_frame(&s, tx, y, CW, CH, cc);
                    }
                }
                static const char hexd[] = "0123456789ABCDEF";
                char hi[2] = { hexd[v >> 4], 0 }, lo[2] = { hexd[v & 15], 0 };
                char ch[2] = { (v >= 32 && v < 127) ? (char)v : '.', 0 };
                bool cur = i == h->cur;
                uint8_t white = 0xFF;
                gfx_text(&s, hx, y, &font_term, hi, cur && !h->text_col && !h->low ? white : fg, GFX_NONE, 0);
                gfx_text(&s, hx + CW, y, &font_term, lo, cur && !h->text_col && h->low ? white : fg, GFX_NONE, 0);
                gfx_text(&s, tx, y, &font_term, ch, cur && h->text_col ? white
                         : (v >= 32 && v < 127) ? fg : (marked(h, i) ? fg : GUI_C_TEXT_DIM), GFX_NONE, 0);
            }
        }
    }
    gfx_surf_t sb = gfx_sub(&w->client, w->client.w - GW_SCROLL_W, da.y, GW_SCROLL_W, da.h);
    uint32_t total = h->src == SRC_NONE ? 1 : rows_total(h);
    gw_vscroll_paint(&sb, 0, 0, sb.h, (int)total, rows_shown(w), (int)h->top);
    gui_dirty(w, gfx_rect(0, da.y, w->client.w, da.h));
}

static void draw_status(gui_win_t *w) {
    hx_t *h = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    char t[160] = "";
    if (h->src != SRC_NONE && h->size) {
        uint32_t i = h->cur;
        uint8_t v = get(h, i);
        int n = snprintf(t, sizeof t, "%08lX:  %02X = %u", (unsigned long)(h->base + i), v, v);
        if (v >= 32 && v < 127) n += snprintf(t + n, sizeof t - n, " '%c'", v);
        if (i + 1 < h->size) n += snprintf(t + n, sizeof t - n, "   16-bit %04X", get(h, i) | get(h, i + 1) << 8);
        if (i + 3 < h->size)
            n += snprintf(t + n, sizeof t - n, "   32-bit %08lX", (unsigned long)(get(h, i) | get(h, i + 1) << 8 |
                          (uint32_t)get(h, i + 2) << 16 | (uint32_t)get(h, i + 3) << 24));
        if (h->sel) snprintf(t + n, sizeof t - n, "   %lu sel.", (unsigned long)(sel_b(h) - sel_a(h) + 1));
    }
    const char *right = h->src == SRC_NONE ? "" : read_only(h) ? "Read-only" : modified(h) ? "Changed" : "";
    int rw = gfx_text_width(&font_ui, right);
    gfx_text(&s, 6, (s.h - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT, GFX_NONE, s.w - rw - 20);
    gfx_text(&s, s.w - rw - 8, (s.h - font_ui.h) / 2, &font_ui, right, GUI_C_TEXT_DIM, GFX_NONE, 0);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void hx_paint(gui_win_t *w) {
    hx_t *h = w->data;
    h->menubar->r = gfx_rect(0, 0, w->client.w, MENU_H);
    gw_form_paint(&h->form);
    draw_data(w);
    draw_status(w);
}

static void clamp_top(gui_win_t *w) {
    hx_t *h = w->data;
    uint32_t rows = (uint32_t)rows_shown(w), total = rows_total(h);
    if (h->top + rows > total) h->top = total > rows ? total - rows : 0;
}

// Scroll so the cursor shows, then draw
static void show_cursor(gui_win_t *w) {
    hx_t *h = w->data;
    uint32_t row = h->cur / PER_ROW, rows = (uint32_t)rows_shown(w);
    if (row < h->top) h->top = row;
    if (row >= h->top + rows) h->top = row - rows + 1;
    clamp_top(w);
    title_update(w);
    draw_data(w);
    draw_status(w);
}

// ---------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------

static void release(hx_t *h) {
    gui_free(h->buf);
    gui_free(h->mark);
    h->buf = h->mark = NULL;
    h->mem = NULL;
    h->src = SRC_NONE;
    h->size = h->base = 0;
    h->path[0] = h->name[0] = '\0';
}

static void opened(gui_win_t *w) {
    hx_t *h = w->data;
    h->cur = h->anchor = h->top = 0;
    h->sel = h->low = h->text_col = false;
    undo_clear(h);
    w->ticks = (h->src == SRC_MEM);
    show_cursor(w);
}

static bool alloc_bytes(hx_t *h, uint32_t size) {
    h->buf = gui_alloc(size ? size : 1);
    h->mark = gui_alloc((size + 7) / 8 + 1);
    if (!h->buf || !h->mark) {
        gui_free(h->buf); gui_free(h->mark);
        h->buf = h->mark = NULL;
        return false;
    }
    memset(h->mark, 0, (size + 7) / 8 + 1);
    return true;
}

static void load_file(gui_win_t *w, const char *path) {
    hx_t *h = w->data;
    static FIL HX_PSRAM f;                                  // (not on the stack, nor in SRAM)
    if (f_open(&f, path, FA_READ) != FR_OK) { gui_message("Hex editor", "That file couldn't be opened."); return; }
    FSIZE_t sz = f_size(&f);
    if (sz > FILE_MAX) {
        f_close(&f);
        gui_message("Hex editor", "That file is too big to edit here (2 MB at most).");
        return;
    }
    release(h);
    if (!alloc_bytes(h, (uint32_t)sz)) {
        f_close(&f);
        gui_message("Hex editor", "Not enough memory for that file.");
        opened(w);
        return;
    }
    uint32_t got = 0;
    FRESULT r = FR_OK;
    while (got < sz && r == FR_OK) {
        UINT n = 0, want = (UINT)((sz - got) > 32768 ? 32768 : (sz - got));
        r = f_read(&f, h->buf + got, want, &n);
        if (!n) break;
        got += n;
        gui_busy();
    }
    f_close(&f);
    if (r != FR_OK || got != sz) {
        release(h);
        gui_message("Hex editor", "That file couldn't be read.");
        opened(w);
        return;
    }
    h->src = SRC_FILE;
    h->size = (uint32_t)sz;
    strncpy(h->path, path, sizeof h->path - 1);
    const char *nm = strrchr(path, '/');
    snprintf(h->name, sizeof h->name, "%s", nm ? nm + 1 : path);
    opened(w);
}

static void load_eeprom(gui_win_t *w) {
    hx_t *h = w->data;
    if (!eeprom_present()) { gui_message("Hex editor", "There's no EEPROM on the I2C bus."); return; }
    uint32_t size = eebackup_capacity();
    release(h);
    if (!size || !alloc_bytes(h, size)) { gui_message("Hex editor", "Not enough memory to read the EEPROM."); opened(w); return; }
    for (uint32_t a = 0; a < size; a += 256) {
        if (!eeprom_read_any(a, h->buf + a, 256)) {
            release(h);
            gui_message("Hex editor", "The EEPROM couldn't be read.");
            opened(w);
            return;
        }
        gui_busy();
    }
    h->src = SRC_EEPROM;
    h->size = size;
    snprintf(h->name, sizeof h->name, "EEPROM (%lu KB)", (unsigned long)(size / 1024));
    opened(w);
}

static void view_memory(gui_win_t *w, int region) {
    hx_t *h = w->data;
    uint32_t size = regions[region].size;
    if (region == 2) {
        if (!psramctl_ready()) { gui_message("Hex editor", "There's no PSRAM."); return; }
        size = (uint32_t)psramctl_size();
    }
    release(h);
    h->src = SRC_MEM;
    h->mem = (const volatile uint8_t *)(uintptr_t)regions[region].base;
    h->base = regions[region].base;
    h->size = size;
    snprintf(h->name, sizeof h->name, "%s", regions[region].name);
    opened(w);
}

// ---------------------------------------------------------------------------
// Saving
// ---------------------------------------------------------------------------

static bool write_file(const char *path, hx_t *h, uint32_t from, uint32_t len) {
    static FIL HX_PSRAM f;
    static uint8_t HX_PSRAM chunk[4096];                    // (memory is read a piece at a time)
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { gui_message("Hex editor", "The file couldn't be saved there."); return false; }
    FRESULT r = FR_OK;
    for (uint32_t done = 0; done < len && r == FR_OK; ) {
        uint32_t n = len - done > sizeof chunk ? sizeof chunk : len - done;
        const uint8_t *src = h->buf ? h->buf + from + done : chunk;
        if (!h->buf) for (uint32_t k = 0; k < n; k++) chunk[k] = h->mem[from + done + k];
        UINT put_n;
        r = f_write(&f, src, (UINT)n, &put_n);
        if (r == FR_OK && put_n != n) r = FR_DENIED;
        done += n;
        gui_busy();
    }
    if (f_close(&f) != FR_OK) r = FR_DISK_ERR;
    if (r != FR_OK) { gui_message("Hex editor", "Saving failed (is the card full?)"); return false; }
    return true;
}

static void after_save(gui_win_t *w);

// The EEPROM: the changed bytes only, in runs, each read back
static bool write_eeprom(gui_win_t *w) {
    hx_t *h = w->data;
    uint32_t count = 0, bad = 0;
    static uint8_t HX_PSRAM back[64];
    for (uint32_t i = 0; i < h->size; ) {
        if (!marked(h, i)) { i++; continue; }
        uint32_t j = i;
        while (j < h->size && marked(h, j) && j - i < sizeof back) j++;
        uint32_t n = j - i;
        if (!eeprom_write_any(i, h->buf + i, n) || !eeprom_read_any(i, back, n) || memcmp(back, h->buf + i, n)) bad++;
        count += n;
        i = j;
        gui_busy();
    }
    if (bad) {
        seclog(SEC_FAIL, "EEPROM edited in the Hex editor: %lu bytes, %lu writes didn't read back", (unsigned long)count, (unsigned long)bad);
        gui_message("Hex editor", "Some bytes didn't read back as written.\nThe EEPROM may be write-protected or failing.");
        return false;
    }
    seclog(SEC_CHANGE, "EEPROM edited in the Hex editor: %lu byte%s changed", (unsigned long)count, count == 1 ? "" : "s");
    saved(h);
    title_update(w);
    draw_data(w);
    draw_status(w);
    return true;
}

static void eeprom_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    hx_t *h = w->data;
    if (b == 0 && write_eeprom(w)) after_save(w);
    else h->pending = -1;
}

static void saveas_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    hx_t *h = w->data;
    if (path && write_file(path, h, 0, h->size)) {
        if (h->src == SRC_FILE) {                           // the file is now that one
            strncpy(h->path, path, sizeof h->path - 1);
            const char *nm = strrchr(path, '/');
            snprintf(h->name, sizeof h->name, "%s", nm ? nm + 1 : path);
            saved(h);
            title_update(w);
            draw_data(w);
            draw_status(w);
            after_save(w);
        }
        return;
    }
    h->pending = -1;
}

static void save_as(gui_win_t *w) {
    hx_t *h = w->data;
    if (h->src != SRC_FILE && h->src != SRC_EEPROM) return;
    char folder[256] = "", name[64];
    if (h->src == SRC_FILE) {
        strcpy(folder, h->path);
        gui_path_up(folder);
        snprintf(name, sizeof name, "%s", h->name);
    } else snprintf(name, sizeof name, "EEPROM.BIN");
    gui_file_dialog(w, true, folder[0] ? folder : NULL, name, NULL, saveas_done, w);
}

static void save(gui_win_t *w) {
    hx_t *h = w->data;
    if (h->src == SRC_FILE) {
        if (write_file(h->path, h, 0, h->size)) {
            saved(h);
            title_update(w);
            draw_data(w);
            draw_status(w);
            after_save(w);
        } else h->pending = -1;
    } else if (h->src == SRC_EEPROM) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < h->size; i++) n += marked(h, i);
        if (!n) { h->pending = -1; after_save(w); return; }
        char q[240];
        snprintf(q, sizeof q, "Write %lu changed byte%s to the EEPROM?\n"
                 "It holds the passwords, keys and settings: a wrong byte\n"
                 "can lock you out until an 'eeprom restore'.", (unsigned long)n, n == 1 ? "" : "s");
        static const char *const b[] = { "Write", "Cancel" };
        gui_ask(w, "Hex editor", q, b, 2, eeprom_answer, w);
    }
}

static void savesel_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    hx_t *h = w->data;
    if (path) write_file(path, h, sel_a(h), sel_b(h) - sel_a(h) + 1);
}

static void save_selection(gui_win_t *w) {
    hx_t *h = w->data;
    if (h->src == SRC_NONE || !h->sel) return;
    char name[32];
    snprintf(name, sizeof name, "%08lX.BIN", (unsigned long)(h->base + sel_a(h)));
    gui_file_dialog(w, true, NULL, name, NULL, savesel_done, w);
}

// What was waiting on saving: close, or open something else
static void open_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (path) load_file(w, path);
}

static void open_file_dialog(gui_win_t *w) {
    hx_t *h = w->data;
    char folder[256] = "";
    if (h->src == SRC_FILE) { strcpy(folder, h->path); gui_path_up(folder); }
    gui_file_dialog(w, false, folder[0] ? folder : NULL, NULL, NULL, open_done, w);
}

static void after_save(gui_win_t *w) {
    hx_t *h = w->data;
    int p = h->pending;
    h->pending = -1;
    if (p == 0) gui_window_close(w);
    else if (p == 1) open_file_dialog(w);
    else if (p == 2) load_eeprom(w);
    else if (p >= 3) view_memory(w, p - 3);
}

static void ask_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    hx_t *h = w->data;
    if (b == 0) save(w);
    else if (b == 1) { h->saved_at = h->uhead; after_save(w); }
    else h->pending = -1;
}

// Before closing or opening something else: offer to save the changes
static void guard(gui_win_t *w, int what) {
    hx_t *h = w->data;
    h->pending = what;
    if (!modified(h)) { after_save(w); return; }
    char q[160];
    snprintf(q, sizeof q, h->src == SRC_EEPROM ? "Write the changes to the EEPROM?" : "Save the changes to %s?", h->name);
    static const char *const b[] = { "Save", "Don't save", "Cancel" };
    gui_ask(w, "Hex editor", q, b, 3, ask_answer, w);
}

// ---------------------------------------------------------------------------
// Copy, paste, find, go to
// ---------------------------------------------------------------------------

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static void copy_sel(gui_win_t *w) {
    hx_t *h = w->data;
    if (h->src == SRC_NONE) return;
    uint32_t a = h->sel ? sel_a(h) : h->cur, b = h->sel ? sel_b(h) : h->cur, n = b - a + 1;
    uint32_t cap = h->text_col ? 65536 : 65536 / 3;
    if (n > cap) n = cap;
    char *t = gui_alloc(n * 3 + 1);
    if (!t) return;
    int k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t v = get(h, a + i);
        if (h->text_col) t[k++] = (v >= 32 && v < 127) ? (char)v : '.';
        else k += snprintf(t + k, 4, i + 1 < n ? "%02X " : "%02X", v);
    }
    gui_clip_set(t, k);
    gui_free(t);
}

static void paste(gui_win_t *w) {
    hx_t *h = w->data;
    if (read_only(h)) return;
    int len;
    const char *c = gui_clip_get(&len);
    if (!c) return;
    uint32_t at = h->sel ? sel_a(h) : h->cur;
    new_step(h);
    if (h->text_col) {
        for (int i = 0; i < len && at < h->size; i++) put(h, at++, (uint8_t)c[i]);
    } else {
        int hi = -1;
        for (int i = 0; i < len && at < h->size; i++) {
            int v = hexval(c[i]);
            if (v < 0) continue;                            // spaces, commas, "0x"'s x... skipped
            if (c[i] == '0' && i + 1 < len && (c[i + 1] == 'x' || c[i + 1] == 'X') && hi < 0) { i++; continue; }
            if (hi < 0) hi = v;
            else { put(h, at++, (uint8_t)(hi << 4 | v)); hi = -1; }
        }
    }
    new_step(h);
    h->cur = h->anchor = at >= h->size ? h->size - 1 : at;
    h->sel = h->low = false;
    show_cursor(w);
}

// "4E 45 53 1A", "4e45531a", or "text" in quotes (or anything that isn't hex)
static bool parse_find(const char *t) {
    find_len = 0;
    while (*t == ' ') t++;
    if (*t == '"') {
        t++;
        while (*t && *t != '"' && find_len < FIND_MAX) find_pat[find_len++] = (uint8_t)*t++;
        return find_len > 0;
    }
    int hi = -1;
    for (const char *p = t; *p; p++) {
        if (*p == ' ' || *p == ',') continue;
        int v = hexval(*p);
        if (v < 0 || find_len >= FIND_MAX) { hi = -2; break; }
        if (hi < 0) hi = v; else { find_pat[find_len++] = (uint8_t)(hi << 4 | v); hi = -1; }
    }
    if (hi == -1 && find_len) return true;
    find_len = 0;                                           // not whole hex bytes: the text itself
    while (*t && find_len < FIND_MAX) find_pat[find_len++] = (uint8_t)*t++;
    return find_len > 0;
}

static bool match_at(hx_t *h, uint32_t i) {
    if (i + (uint32_t)find_len > h->size) return false;
    for (int k = 0; k < find_len; k++) if (get(h, i + (uint32_t)k) != find_pat[k]) return false;
    return true;
}

static void find_next(gui_win_t *w, bool back) {
    hx_t *h = w->data;
    if (h->src == SRC_NONE) return;
    if (!find_len) { gui_message("Hex editor", "Find something first (Ctrl+F)."); return; }
    uint32_t n = h->size, start = h->cur;
    for (uint32_t step = 1; step <= n; step++) {
        uint32_t i = back ? (start + n - step) % n : (start + step) % n;
        if ((step & 0xFFFF) == 0 && gui_busy()) return;     // Esc
        if (match_at(h, i)) {
            h->cur = i;                                     // the cursor at the start, the match selected
            h->anchor = i + (uint32_t)find_len - 1;
            h->sel = true;
            h->low = false;
            new_step(h);
            uint32_t row = i / PER_ROW, rows = (uint32_t)rows_shown(w);
            if (row < h->top || row >= h->top + rows) h->top = row > rows / 3 ? row - rows / 3 : 0;   // (some context above)
            show_cursor(w);
            return;
        }
    }
    char m[140];
    snprintf(m, sizeof m, "\"%s\" wasn't found.", find_text);
    gui_message("Hex editor", m);
}

static void find_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    if (!text || !*text) return;
    snprintf(find_text, sizeof find_text, "%s", text);
    if (!parse_find(text)) return;
    find_next(w, false);
}

static void goto_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    hx_t *h = w->data;
    if (!text || h->src == SRC_NONE) return;
    while (*text == ' ') text++;
    char *end;
    unsigned long v;
    if (*text == '#') v = strtoul(text + 1, &end, 10);
    else v = strtoul(text, &end, 16);
    while (*end == ' ') end++;
    if (end == text || *end) { gui_message("Hex editor", "Give an offset in hex (1F00 or 0x1F00),\nor in decimal after # (#7936)."); return; }
    if (h->src == SRC_MEM && v >= h->base) v -= h->base;   // an address
    if (v >= h->size) { gui_message("Hex editor", "That's past the end."); return; }
    h->cur = h->anchor = (uint32_t)v;
    h->sel = h->low = false;
    uint32_t rows = (uint32_t)rows_shown(w);
    h->top = h->cur / PER_ROW > rows / 3 ? h->cur / PER_ROW - rows / 3 : 0;   // (a little context above)
    show_cursor(w);
}

static void edit_cmd(gui_win_t *w, int i) {
    hx_t *h = w->data;
    switch (i) {
        case E_UNDO: if (undo(h)) show_cursor(w); break;
        case E_REDO: if (redo(h)) show_cursor(w); break;
        case E_COPY: copy_sel(w); break;
        case E_PASTE: paste(w); break;
        case E_FIND:
            if (h->src != SRC_NONE)
                gui_input(w, "Find", "Bytes in hex (4E 45 53 1A), or text in quotes (\"NES\"):", find_text, find_done, w);
            break;
        case E_NEXT: find_next(w, false); break;
        case E_PREV: find_next(w, true); break;
        case E_GOTO:
            if (h->src != SRC_NONE)
                gui_input(w, "Go to", h->src == SRC_MEM ? "Address or offset, in hex:" : "Offset, in hex (# for decimal):", "", goto_done, w);
            break;
        case E_ALL:
            if (h->size) { h->anchor = 0; h->cur = h->size - 1; h->sel = true; h->low = false; show_cursor(w); }
            break;
    }
}

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------

static gui_win_t *menu_win;

static void menu_chosen(int i, void *ctx) {
    int which = (int)(intptr_t)ctx;
    gui_win_t *w = menu_win;
    if (!w) return;
    hx_t *h = w->data;
    h->menubar->menu_open = -1;
    gw_redraw(h->menubar);
    if (i < 0) return;
    if (which == 1) { edit_cmd(w, i); return; }
    switch (i) {
        case F_OPEN: guard(w, 1); break;
        case F_EEPROM: guard(w, 2); break;
        case F_ROM: case F_FLASH: case F_PSRAM: case F_SRAM: guard(w, 3 + (i - F_ROM)); break;
        case F_SAVE: h->pending = -1; save(w); break;
        case F_SAVEAS: h->pending = -1; save_as(w); break;
        case F_SAVESEL: save_selection(w); break;
        case F_CLOSE: guard(w, 0); break;
    }
}

static void open_menu(gw_t *g, int menu, int sx, int sy) {
    menu_win = g->form->win;
    hx_t *h = menu_win->data;
    static const char *items[N_FILE_ITEMS > N_EDIT_ITEMS ? N_FILE_ITEMS : N_EDIT_ITEMS];
    if (menu == 0) {
        memcpy(items, file_items, sizeof file_items);
        static char save_dim[] = "!Save\tCtrl+S", saveas_dim[] = "!Save as...", savesel_dim[] = "!Save selection as...",
                    psram_dim[] = "!View PSRAM";
        if (read_only(h) || !modified(h)) items[F_SAVE] = save_dim;
        if (h->src != SRC_FILE && h->src != SRC_EEPROM) items[F_SAVEAS] = saveas_dim;
        if (!h->sel) items[F_SAVESEL] = savesel_dim;
        if (!psramctl_ready()) items[F_PSRAM] = psram_dim;
        gui_menu(menu_win, sx, sy, items, N_FILE_ITEMS, menu_chosen, (void *)0);
    } else {
        memcpy(items, edit_items, sizeof edit_items);
        static char undo_dim[] = "!Undo\tCtrl+Z", redo_dim[] = "!Redo\tCtrl+Y", paste_dim[] = "!Paste\tCtrl+V",
                    find_dim[] = "!Find...\tCtrl+F", next_dim[] = "!Find next\tF3", prev_dim[] = "!Find previous\tShift+F3",
                    goto_dim[] = "!Go to...\tCtrl+G", copy_dim[] = "!Copy\tCtrl+C", all_dim[] = "!Select all\tCtrl+A";
        int len;
        if (!h->u || !h->uhead) items[E_UNDO] = undo_dim;
        if (!h->u || h->uhead >= h->nu) items[E_REDO] = redo_dim;
        if (read_only(h) || !gui_clip_get(&len)) items[E_PASTE] = paste_dim;
        if (h->src == SRC_NONE) {
            items[E_FIND] = find_dim; items[E_GOTO] = goto_dim; items[E_COPY] = copy_dim; items[E_ALL] = all_dim;
        }
        if (h->src == SRC_NONE || !find_len) { items[E_NEXT] = next_dim; items[E_PREV] = prev_dim; }
        gui_menu(menu_win, sx, sy, items, N_EDIT_ITEMS, menu_chosen, (void *)1);
    }
}

// ---------------------------------------------------------------------------
// Keys and mouse
// ---------------------------------------------------------------------------

static void move_to(gui_win_t *w, int64_t pos, bool shift) {
    hx_t *h = w->data;
    if (!h->size) return;
    if (pos < 0) pos = 0;
    if (pos >= (int64_t)h->size) pos = h->size - 1;
    if (shift) {
        if (!h->sel) { h->anchor = h->cur; h->sel = true; }
    } else h->sel = false;
    h->cur = (uint32_t)pos;
    if (!shift) h->anchor = h->cur;
    h->low = false;
    new_step(h);
    show_cursor(w);
}

static bool hx_key(gui_win_t *w, uint8_t key, uint8_t mods) {
    hx_t *h = w->data;
    bool shift = mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
    bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
    int rows = rows_shown(w);
    if (ctrl) {
        switch (key) {
            case HID_KEY_O: guard(w, 1); return true;
            case HID_KEY_S: h->pending = -1; if (modified(h)) save(w); return true;
            case HID_KEY_Z: edit_cmd(w, shift ? E_REDO : E_UNDO); return true;
            case HID_KEY_Y: edit_cmd(w, E_REDO); return true;
            case HID_KEY_C: edit_cmd(w, E_COPY); return true;
            case HID_KEY_V: edit_cmd(w, E_PASTE); return true;
            case HID_KEY_F: edit_cmd(w, E_FIND); return true;
            case HID_KEY_G: edit_cmd(w, E_GOTO); return true;
            case HID_KEY_A: edit_cmd(w, E_ALL); return true;
            case HID_KEY_HOME: move_to(w, 0, shift); return true;
            case HID_KEY_END: move_to(w, (int64_t)h->size - 1, shift); return true;
        }
        return false;
    }
    if (h->src == SRC_NONE) return false;
    int64_t c = h->cur;
    switch (key) {
        case HID_KEY_F3: find_next(w, shift); return true;
        case HID_KEY_TAB: h->text_col = !h->text_col; h->low = false; new_step(h); show_cursor(w); return true;
        case HID_KEY_ARROW_LEFT:
            if (!shift && !h->text_col && h->low) { h->low = false; show_cursor(w); return true; }
            move_to(w, c - 1, shift); return true;
        case HID_KEY_ARROW_RIGHT: move_to(w, c + 1, shift); return true;
        case HID_KEY_ARROW_UP:    move_to(w, c >= PER_ROW ? c - PER_ROW : c, shift); return true;
        case HID_KEY_ARROW_DOWN:  move_to(w, c + PER_ROW < (int64_t)h->size ? c + PER_ROW : c, shift); return true;
        case HID_KEY_PAGE_UP:
            h->top = h->top > (uint32_t)(rows - 1) ? h->top - (uint32_t)(rows - 1) : 0;
            move_to(w, c - (int64_t)PER_ROW * (rows - 1), shift); return true;
        case HID_KEY_PAGE_DOWN:
            h->top += (uint32_t)(rows - 1);
            clamp_top(w);
            move_to(w, c + (int64_t)PER_ROW * (rows - 1), shift); return true;
        case HID_KEY_HOME: move_to(w, c - c % PER_ROW, shift); return true;
        case HID_KEY_END:  move_to(w, c - c % PER_ROW + PER_ROW - 1, shift); return true;
        case HID_KEY_ESCAPE: if (h->sel) { h->sel = false; show_cursor(w); } return true;
    }
    char ch = gui_key_char(key, mods);
    if (!ch) return false;
    if (read_only(h)) { draw_status(w); return true; }
    if (h->sel) { h->cur = h->anchor = sel_a(h); h->sel = false; }
    if (h->text_col) {
        new_step(h);
        put(h, h->cur, (uint8_t)ch);
        if (h->cur + 1 < h->size) h->cur++;
        h->anchor = h->cur;
        show_cursor(w);
        return true;
    }
    int v = hexval(ch);
    if (v < 0) return true;                                 // (only hex digits in the hex column)
    uint8_t old = h->buf[h->cur];
    if (!h->low) {
        if (!h->group_open) { new_step(h); h->group_open = true; }
        put(h, h->cur, (uint8_t)(v << 4 | (old & 0x0F)));
        h->low = true;
    } else {
        put(h, h->cur, (uint8_t)((old & 0xF0) | v));
        h->low = false;
        h->group_open = false;
        if (h->cur + 1 < h->size) h->cur++;
        h->anchor = h->cur;
    }
    show_cursor(w);
    return true;
}

// The byte (and column) at a point inside the data area; false if none
static bool byte_at(gui_win_t *w, int x, int y, uint32_t *idx, bool *text, bool *low) {
    hx_t *h = w->data;
    gfx_rect_t da = data_area(w);
    if (h->src == SRC_NONE || !h->size) return false;
    int r = (y - da.y) / CH;
    if (y < da.y) r = 0;
    if (r < 0) r = 0;
    uint32_t row = h->top + (uint32_t)r;
    if (row >= rows_total(h)) row = rows_total(h) - 1;
    int col = (x - LEFT_PAD) / CW;
    int k;
    bool t;
    bool lo = false;
    if (col >= COL_TEXT - 1) { k = col - COL_TEXT; t = true; }
    else {
        int c = col - COL_HEX;
        if (c >= 25) c--;                                   // (the extra space after the eighth byte)
        k = c / 3;
        lo = (c % 3) >= 1;
        t = false;
    }
    if (k < 0) k = 0;
    if (k >= PER_ROW) k = PER_ROW - 1;
    uint32_t i = row * PER_ROW + (uint32_t)k;
    if (i >= h->size) i = h->size - 1;
    *idx = i;
    *text = t;
    *low = lo;
    return true;
}

static bool hx_event(gui_win_t *w, const gui_event_t *e) {
    hx_t *h = w->data;
    gfx_rect_t da = data_area(w);
    switch (e->type) {
        case GUI_EV_KEY:
            if (gw_menubar_key(&h->form, e->key, e->mods)) return true;
            return hx_key(w, e->key, e->mods);
        case GUI_EV_CLOSE:
            if (modified(h)) { guard(w, 0); return true; }
            return false;
        case GUI_EV_FOCUS: case GUI_EV_BLUR:
            draw_data(w);
            return false;
        case GUI_EV_RESIZE:
            clamp_top(w);
            return true;
        case GUI_EV_TICK:
            if (h->src == SRC_MEM && ++h->ticks >= 10) { h->ticks = 0; draw_data(w); draw_status(w); }   // live
            return true;
        case GUI_EV_WHEEL: {
            int64_t t = (int64_t)h->top - e->wheel * 3;
            h->top = t < 0 ? 0 : (uint32_t)t;
            clamp_top(w);
            draw_data(w);
            return true;
        }
        case GUI_EV_MOUSE_DOWN: {
            if (e->y < MENU_H) return gw_form_event(&h->form, e);
            int total = (int)rows_total(h), rows = rows_shown(w);
            if (e->x >= w->client.w - GW_SCROLL_W && e->y >= da.y && e->y < da.y + da.h) {
                if (h->src == SRC_NONE) return true;
                int off = 0;
                int hit = gw_vscroll_hit(e->y - da.y, da.h, total, rows, (int)h->top, &off);
                if (hit == 0) { h->thumb_drag = true; h->thumb_off = off; return true; }
                int64_t t = (int64_t)h->top + (hit == -1 ? -1 : hit == 1 ? 1 : hit == -2 ? -(rows - 1) : rows - 1);
                h->top = t < 0 ? 0 : (uint32_t)t;
                clamp_top(w);
                draw_data(w);
                return true;
            }
            uint32_t i;
            bool t, lo;
            if (e->button != SHRED_MOUSE_LEFT || e->y >= da.y + da.h || !byte_at(w, e->x, e->y, &i, &t, &lo)) return true;
            bool shift = keyboard_modifiers() & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
            if (shift) { if (!h->sel) { h->anchor = h->cur; h->sel = true; } }
            else { h->anchor = i; h->sel = false; }
            h->cur = i;
            h->text_col = t;
            h->low = !t && lo && !shift && !read_only(h);
            h->selecting = true;
            new_step(h);
            show_cursor(w);
            return true;
        }
        case GUI_EV_MOUSE_MOVE:
            if (h->thumb_drag) {
                int top = gw_vscroll_drag(e->y - da.y, da.h, (int)rows_total(h), rows_shown(w), h->thumb_off);
                if (top < 0) top = 0;
                if ((uint32_t)top != h->top) { h->top = (uint32_t)top; clamp_top(w); draw_data(w); }
                return true;
            }
            if (h->selecting && (e->buttons & SHRED_MOUSE_LEFT)) {
                uint32_t i;
                bool t, lo;
                if (byte_at(w, e->x, e->y, &i, &t, &lo) && i != h->cur) {
                    h->cur = i;
                    h->sel = true;
                    h->low = false;
                    show_cursor(w);
                }
                return true;
            }
            return gw_form_event(&h->form, e);
        case GUI_EV_MOUSE_UP:
            h->selecting = h->thumb_drag = false;
            return gw_form_event(&h->form, e);
    }
    return false;
}

static void hx_destroy(gui_win_t *w) {
    hx_t *h = w->data;
    if (menu_win == w) menu_win = NULL;
    release(h);
    gui_free(h->u);
    for (int i = 0; i < h->form.n; i++) gui_free(h->form.g[i]);
    gui_free(h);
}

// ---------------------------------------------------------------------------

void gui_hexedit_open(const char *path) {
    gui_win_t *w = gui_window_new("Hex editor", icon_hexedit16, HX_W, HX_H, GUI_WIN_NORMAL);
    if (!w) return;
    hx_t *h = gui_alloc(sizeof *h);
    if (!h) { gui_window_close(w); gui_message("Hex editor", "Not enough memory."); return; }
    memset(h, 0, sizeof *h);
    if (!find_len) find_text[0] = '\0';                     // (PSRAM isn't cleared at start-up)
    h->u = gui_alloc(UNDO_MAX * sizeof(hx_undo_t));         // (without room for it: no undo)
    h->pending = -1;
    w->data = h;
    w->min_w = HX_W;                                        // (the rows don't wrap)
    w->min_h = 140;
    gw_form_init(&h->form, w);
    h->menubar = gw_add(&h->form, GW_MENUBAR, 0, 0, HX_W, MENU_H, NULL);
    if (!h->menubar) { gui_window_close(w); return; }
    h->menubar->menus = menus;
    h->menubar->nmenus = 2;
    h->menubar->on_menubar = open_menu;
    h->form.focus = NULL;
    w->paint = hx_paint;
    w->event = hx_event;
    w->destroy = hx_destroy;
    gui_window_repaint(w);
    if (path) load_file(w, path);
    title_update(w);
}
