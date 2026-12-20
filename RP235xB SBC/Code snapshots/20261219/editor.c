#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "fs.h"
#include "psramctl.h"
#include "vterm.h"
#include "console.h"
#include "editor.h"
#include "ppool.h"

#define ED_CAP      (1024 * 1024)           // text buffer: largest file 1 MB
#define CLIP_CAP    (64 * 1024)             // cut/paste buffer
#define MAX_ROWS    60                      // terminal sizes handled
#define MAX_COLS    200
#define TAB_W       4

static char *ebuf;                          // ED_CAP, from the PSRAM pool while 'edit' runs (ppool.c)
static char __uninitialized_psram("editor") clip[CLIP_CAP];
static char __uninitialized_psram("editor") shadow[MAX_ROWS][MAX_COLS * 2 + 32];   // what each row shows

// Gap buffer: text is ebuf[0, gs) + ebuf[ge, ED_CAP); the cursor is at gs
static size_t gs, ge;
static int    cur_line, lines_total;        // 0-based cursor line, number of lines
static int    top_line;                     // first line on screen
static int    hoff;                         // first column on screen
static int    want_col;                     // column to keep when moving up/down
static bool   modified, crlf, last_cut;
static size_t clip_len;
static int    rows, cols, text_rows;
static char   fname[128];
static char   message[128];
static char   find_text[64];
#define ED_PSRAM    __uninitialized_psram("editor")     // the editor needs PSRAM anyway, for the text
static FIL    ED_PSRAM file;                // not on the 4 KB stack: a FIL is ~560 bytes
static char   ED_PSRAM chunk[512];          // save: output buffer

// Output, gathered and sent in one go
static char   ED_PSRAM obuf[4096];
static int    olen;

static void oflush(void) { if (olen) { console_raw_write(obuf, olen); olen = 0; } }
static void oput(const char *s, int n) {
    while (n > 0) {
        int k = (int)sizeof obuf - olen;
        if (k > n) k = n;
        memcpy(obuf + olen, s, (size_t)k);
        olen += k; s += k; n -= k;
        if (olen == (int)sizeof obuf) oflush();
    }
}
static void ostr(const char *s) { oput(s, (int)strlen(s)); }
static void ofmt(const char *fmt, ...) {
    char tmp[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof tmp - 1) n = (int)sizeof tmp - 1;
    if (n > 0) oput(tmp, n);
}

// ---------------------------------------------------------------------------
// Gap buffer
// ---------------------------------------------------------------------------

static inline size_t tlen(void) { return ED_CAP - (ge - gs); }
static inline char at(size_t i) { return i < gs ? ebuf[i] : ebuf[i + (ge - gs)]; }

static void move_gap(size_t pos) {
    if (pos < gs) {
        size_t n = gs - pos;
        memmove(ebuf + ge - n, ebuf + pos, n);
        gs -= n; ge -= n;
    } else if (pos > gs) {
        size_t n = pos - gs;
        memmove(ebuf + gs, ebuf + ge, n);
        gs += n; ge += n;
    }
}

static bool insert_char(char c) {
    if (gs == ge) { strcpy(message, "File is full (1 MB)"); return false; }
    ebuf[gs++] = c;
    if (c == '\n') { cur_line++; lines_total++; }
    modified = true;
    return true;
}

static size_t line_start(size_t p) { while (p > 0 && at(p - 1) != '\n') p--; return p; }
static size_t line_end(size_t p)   { size_t n = tlen(); while (p < n && at(p) != '\n') p++; return p; }

static int col_of(size_t p) {                // display column of position p
    int c = 0;
    for (size_t i = line_start(p); i < p; i++) c = (at(i) == '\t') ? (c / TAB_W + 1) * TAB_W : c + 1;
    return c;
}

static size_t pos_for_col(size_t ls, int col) {
    size_t n = tlen(), p = ls;
    int c = 0;
    while (p < n && at(p) != '\n') {
        int nc = (at(p) == '\t') ? (c / TAB_W + 1) * TAB_W : c + 1;
        if (nc > col) break;
        c = nc;
        p++;
    }
    return p;
}

// Put the cursor at pos, keeping cur_line right
static void set_cursor(size_t pos) {
    if (pos < gs) { for (size_t i = pos; i < gs; i++) if (at(i) == '\n') cur_line--; }
    else          { for (size_t i = gs; i < pos; i++) if (at(i) == '\n') cur_line++; }
    move_gap(pos);
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

static const char *load(void) {
    gs = 0; ge = ED_CAP;
    cur_line = top_line = hoff = want_col = 0;
    lines_total = 1;
    modified = crlf = last_cut = false;

    FRESULT r = f_open(&file, fname, FA_READ);
    if (r == FR_NO_FILE) { strcpy(message, "New file"); return NULL; }
    if (r != FR_OK) return "can't open it";
    FSIZE_t size = f_size(&file);
    if (size > ED_CAP - 65536) { f_close(&file); return "too big (1 MB at most)"; }

    UINT got = 0;
    r = f_read(&file, ebuf, (UINT)size, &got);
    f_close(&file);
    if (r != FR_OK || got != size) return "read error";

    // Drop the CR of each CRLF (put back on saving); refuse binary files
    size_t n = 0;
    bool first_nl = true;
    for (size_t i = 0; i < got; i++) {
        char c = ebuf[i];
        if (c == '\0') return "looks like a binary file";
        if (c == '\r' && i + 1 < got && ebuf[i + 1] == '\n') {
            if (first_nl) crlf = true;
            continue;
        }
        if (c == '\n') { first_nl = false; lines_total++; }
        ebuf[n++] = c;
    }
    memmove(ebuf + ED_CAP - n, ebuf, n);        // text after the gap, cursor at the start
    ge = ED_CAP - n;
    snprintf(message, sizeof message, "%d lines%s", lines_total, crlf ? " (Windows line endings)" : "");
    return NULL;
}

static bool save(void) {
    // Write a temporary file next to it, then replace the original
    char tmp[sizeof fname + 16];
    const char *slash = strrchr(fname, '/');
    size_t dir = slash ? (size_t)(slash - fname + 1) : 0;
    memcpy(tmp, fname, dir);
    strcpy(tmp + dir, "~edit.tmp");

    FRESULT r = f_open(&file, tmp, FA_WRITE | FA_CREATE_ALWAYS);
    if (r == FR_OK) {
        size_t n = tlen(), k = 0;
        UINT put;
        for (size_t i = 0; i < n && r == FR_OK; i++) {
            char c = at(i);
            if (c == '\n' && crlf) chunk[k++] = '\r';
            chunk[k++] = c;
            if (k >= sizeof chunk - 2) {
                r = f_write(&file, chunk, (UINT)k, &put);
                if (r == FR_OK && put < k) r = FR_DENIED;
                k = 0;
            }
        }
        if (r == FR_OK && k) {
            r = f_write(&file, chunk, (UINT)k, &put);
            if (r == FR_OK && put < k) r = FR_DENIED;
        }
        FRESULT rc = f_close(&file);
        if (r == FR_OK) r = rc;
    }
    if (r == FR_OK) {
        FRESULT ru = f_unlink(fname);
        if (ru != FR_OK && ru != FR_NO_FILE) r = ru;
        else r = f_rename(tmp, fname);
    }
    if (r != FR_OK) {
        f_unlink(tmp);
        snprintf(message, sizeof message, "Save failed (error %d)", (int)r);
        return false;
    }
    modified = false;
    snprintf(message, sizeof message, "Saved %d lines", lines_total);
    return true;
}

// ---------------------------------------------------------------------------
// Screen
// ---------------------------------------------------------------------------

static void invalidate(void) { for (int r = 0; r < MAX_ROWS; r++) shadow[r][0] = '\x7f'; }

// Send row r (0-based) if it changed
static void put_row(int r, const char *text) {
    if (strcmp(shadow[r], text) == 0) return;
    strcpy(shadow[r], text);
    ofmt("\x1b[%d;1H", r + 1);
    ostr(text);
    ostr("\x1b[0m\x1b[K");
}

static void render(void) {
    // Keep the cursor on screen
    if (cur_line < top_line) top_line = cur_line;
    if (cur_line >= top_line + text_rows) top_line = cur_line - text_rows + 1;
    int cc = col_of(gs);
    if (cc < hoff) hoff = cc > 8 ? cc - 8 : 0;
    if (cc >= hoff + cols - 1) hoff = cc - cols + 9;

    // First line on screen: walk back from the cursor's line
    size_t p = line_start(gs);
    for (int l = cur_line; l > top_line; l--) p = line_start(p - 1);

    char row[MAX_COLS * 2 + 32];
    ostr("\x1b[?25l");                          // hide the cursor while drawing (Tera Term)

    // Status bar
    char right[48];
    snprintf(right, sizeof right, "Ln %d/%d  Col %d ", cur_line + 1, lines_total, cc + 1);
    int rl = (int)strlen(right);
    int name_w = cols - rl - 20;
    if (name_w < 8) name_w = 8;
    int k = snprintf(row, sizeof row, "\x1b[7m edit: %.*s%s", name_w, fname, modified ? " *" : "");
    int vis = k - 4;                            // visible characters so far
    while (vis < cols - 1 - rl && k < (int)sizeof row - 1) { row[k++] = ' '; vis++; }
    row[k] = '\0';
    strncat(row, right, sizeof row - strlen(row) - 1);
    put_row(0, row);

    // Text: rows stop one column short of the edge (a full row would leave
    // the terminal waiting to wrap, and clearing to the end would erase the
    // last character)
    size_t n = tlen();
    bool more = true;
    for (int r = 0; r < text_rows; r++) {
        k = 0;
        if (more) {
            int c = 0;
            while (p < n && at(p) != '\n') {
                char ch = at(p++);
                int w = (ch == '\t') ? (c / TAB_W + 1) * TAB_W - c : 1;
                for (int i = 0; i < w; i++, c++) {
                    if (c >= hoff && c < hoff + cols - 1 && k < MAX_COLS)
                        row[k++] = (ch == '\t') ? ' ' : (ch >= 0x20 && ch < 0x7F) ? ch : '?';
                }
            }
            if (p < n) p++;                     // past the newline: another line follows
            else more = false;                  // that was the last line
        }
        row[k] = '\0';
        put_row(r + 1, row);
    }

    // Message line and help bar
    snprintf(row, sizeof row, "%.*s", cols - 1, message);
    put_row(rows - 2, row);
    const char *help = "^S Save  ^X Exit  ^F Find  ^G Go to line  ^K Cut line  ^U Paste  ^L Redraw";
    snprintf(row, sizeof row, "\x1b[7m%.*s", cols - 1, help);
    put_row(rows - 1, row);

    ofmt("\x1b[%d;%dH\x1b[?25h", cur_line - top_line + 2, cc - hoff + 1);
    oflush();
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

enum {
    K_UP = 0x100, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL,
    K_TOP, K_BOTTOM, K_ESC, K_NONE
};

static bool last_cr;

static int read_key(void) {
    for (;;) {
        int c = console_raw_getc(-1);
        if (c == '\n' && last_cr) { last_cr = false; continue; }   // CR LF from the terminal
        last_cr = (c == '\r');
        if (c != 0x1B) return c;

        int c2 = console_raw_getc(40);
        if (c2 < 0) return K_ESC;                 // Esc by itself
        if (c2 != '[' && c2 != 'O') return K_NONE;
        int p[3] = { 0, 0, 0 }, np = 0;
        int fin;
        for (;;) {
            fin = console_raw_getc(40);
            if (fin < 0) return K_NONE;
            if (fin >= '0' && fin <= '9') { if (np == 0) np = 1; p[np - 1] = p[np - 1] * 10 + (fin - '0'); }
            else if (fin == ';') { if (np < 3) np++; }
            else break;
        }
        bool ctrl = (np >= 2 && p[1] == 5);
        switch (fin) {
            case 'A': return K_UP;
            case 'B': return K_DOWN;
            case 'C': return K_RIGHT;
            case 'D': return K_LEFT;
            case 'H': return ctrl ? K_TOP : K_HOME;
            case 'F': return ctrl ? K_BOTTOM : K_END;
            case '~':
                switch (p[0]) {
                    case 1: case 7: return ctrl ? K_TOP : K_HOME;
                    case 4: case 8: return ctrl ? K_BOTTOM : K_END;
                    case 3: return K_DEL;
                    case 5: return K_PGUP;
                    case 6: return K_PGDN;
                }
                return K_NONE;
        }
        return K_NONE;
    }
}

// One line of input on the message line. False if cancelled (Esc, ^C).
static bool prompt(const char *label, char *out, size_t max) {
    size_t n = strlen(out);
    for (;;) {
        snprintf(message, sizeof message, "%s%s", label, out);
        render();
        ofmt("\x1b[%d;%dH", rows - 1, (int)(strlen(label) + n + 1));
        oflush();
        int k = read_key();
        if (k == '\r' || k == '\n') { message[0] = '\0'; return true; }
        if (k == K_ESC || k == 3)   { strcpy(message, "Cancelled"); return false; }
        if ((k == 8 || k == 0x7F) && n > 0) out[--n] = '\0';
        else if (k >= 0x20 && k < 0x7F && n < max - 1) { out[n++] = (char)k; out[n] = '\0'; }
    }
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

static void cmd_find(void) {
    char in[sizeof find_text] = "";
    if (!prompt("Find (Enter: find again): ", in, sizeof in)) return;
    if (in[0]) strcpy(find_text, in);
    if (!find_text[0]) return;
    size_t n = tlen(), fl = strlen(find_text);
    for (size_t step = 1; step <= n; step++) {
        size_t s = (gs + step) % (n + 1);
        if (s + fl > n) continue;
        size_t i = 0;
        while (i < fl && tolower((unsigned char)at(s + i)) == tolower((unsigned char)find_text[i])) i++;
        if (i == fl) {
            bool wrapped = s < gs;
            set_cursor(s);
            want_col = col_of(gs);
            strcpy(message, wrapped ? "Found (search wrapped to the start)" : "Found");
            return;
        }
    }
    snprintf(message, sizeof message, "Not found: %s", find_text);
}

static void cmd_goto(void) {
    char in[12] = "";
    if (!prompt("Go to line: ", in, sizeof in)) return;
    int target = atoi(in);
    if (target < 1) return;
    if (target > lines_total) target = lines_total;
    size_t p = 0, n = tlen();
    for (int l = 1; l < target && p < n; p++) if (at(p) == '\n') l++;
    move_gap(p);
    cur_line = target - 1;
    want_col = 0;
}

static void cmd_cut(void) {
    size_t ls = line_start(gs), le = line_end(gs), n = tlen();
    size_t end = le < n ? le + 1 : le;
    size_t len = end - ls;
    if (len == 0) return;                       // the last line, already empty
    if (!last_cut) clip_len = 0;
    if (clip_len + len > CLIP_CAP) { strcpy(message, "Cut buffer full (64 KB)"); return; }
    for (size_t i = 0; i < len; i++) clip[clip_len + i] = at(ls + i);
    clip_len += len;
    move_gap(ls);
    ge += len;
    if (le < n) lines_total--;
    modified = true;
    want_col = 0;
    snprintf(message, sizeof message, "Cut (%u bytes in the cut buffer)", (unsigned)clip_len);
}

static void cmd_paste(void) {
    if (clip_len == 0) { strcpy(message, "Cut buffer is empty"); return; }
    for (size_t i = 0; i < clip_len; i++) if (!insert_char(clip[i])) break;
    want_col = col_of(gs);
}

static void move_up(void) {
    if (cur_line == 0) return;
    size_t prev = line_start(line_start(gs) - 1);
    move_gap(pos_for_col(prev, want_col));
    cur_line--;
}

static void move_down(void) {
    size_t le = line_end(gs);
    if (le >= tlen()) return;
    move_gap(pos_for_col(le + 1, want_col));
    cur_line++;
}

// Ask whether to save; false means stay in the editor
static bool confirm_exit(void) {
    if (!modified) return true;
    for (;;) {
        snprintf(message, sizeof message, "Save changes to %s? (y/n, Esc cancels)", fname);
        render();
        int k = read_key();
        if (k == 'y' || k == 'Y') return save();
        if (k == 'n' || k == 'N') return true;
        if (k == K_ESC || k == 3) { strcpy(message, "Cancelled"); return false; }
    }
}

// Ask a serial terminal for its size; 80x24 if it doesn't answer
static void serial_size(void) {
    rows = 24; cols = 80;
    console_raw_write("\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8", 16);
    char resp[16];
    int n = 0;
    absolute_time_t end = make_timeout_time_ms(300);
    while (!time_reached(end) && n < (int)sizeof resp - 1) {
        int c = console_raw_getc(20);
        if (c < 0) continue;
        resp[n++] = (char)c;
        if (c == 'R') break;
    }
    resp[n] = '\0';
    int r, c;
    char *e = strchr(resp, '\x1b');
    if (e && sscanf(e, "\x1b[%d;%dR", &r, &c) == 2 && r >= 10 && c >= 40) { rows = r; cols = c; }
}

static void run(void) {
    bool serial = (console_raw_session() != CONSOLE_LOCAL);     // serial or telnet: a real terminal
    if (serial) {
        serial_size();
        console_raw_write("\x1b[?1049h", 8);    // Tera Term: alternate screen, restored on exit
    } else {
        vterm_size(&cols, &rows);
    }
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    if (cols > MAX_COLS) cols = MAX_COLS;
    text_rows = rows - 3;

    console_raw_write("\x1b[0m\x1b[2J", 8);
    invalidate();
    last_cr = false;

    for (;;) {
        if (!console_raw_pending()) render();  // pasted text: draw once it has all arrived
        int k = read_key();
        if (k != 11) last_cut = false;
        if (k != K_ESC) message[0] = '\0';
        switch (k) {
            case K_UP:    move_up(); break;
            case K_DOWN:  move_down(); break;
            case K_LEFT:
                if (gs > 0) { if (at(gs - 1) == '\n') cur_line--; move_gap(gs - 1); }
                want_col = col_of(gs);
                break;
            case K_RIGHT:
                if (gs < tlen()) { if (at(gs) == '\n') cur_line++; move_gap(gs + 1); }
                want_col = col_of(gs);
                break;
            case K_HOME:  move_gap(line_start(gs)); want_col = 0; break;
            case K_END:   move_gap(line_end(gs)); want_col = col_of(gs); break;
            case K_PGUP:  for (int i = 0; i < text_rows - 1; i++) move_up();   top_line -= text_rows - 1;
                          if (top_line < 0) top_line = 0; break;
            case K_PGDN:  for (int i = 0; i < text_rows - 1; i++) move_down(); top_line += text_rows - 1;
                          if (top_line > cur_line) top_line = cur_line; break;
            case K_TOP:   set_cursor(0); cur_line = 0; want_col = 0; break;
            case K_BOTTOM: set_cursor(tlen()); want_col = col_of(gs); break;
            case 8: case 0x7F:                  // Backspace
                if (gs > 0) {
                    char c = at(gs - 1);
                    gs--;
                    if (c == '\n') { cur_line--; lines_total--; }
                    modified = true;
                }
                want_col = col_of(gs);
                break;
            case K_DEL:
                if (gs < tlen()) {
                    if (at(gs) == '\n') lines_total--;
                    ge++;
                    modified = true;
                }
                break;
            case '\r': case '\n': insert_char('\n'); want_col = 0; break;
            case '\t':            insert_char('\t'); want_col = col_of(gs); break;
            case 19: save(); break;                                 // ^S
            case 24: if (confirm_exit()) return; break;             // ^X
            case 6:  cmd_find(); break;                             // ^F
            case 7:  cmd_goto(); break;                             // ^G
            case 11: cmd_cut(); last_cut = true; break;             // ^K
            case 21: cmd_paste(); break;                            // ^U
            case 12: console_raw_write("\x1b[0m\x1b[2J", 8); invalidate(); break;   // ^L
            default:
                if (k >= 0x20 && k < 0x7F) { insert_char((char)k); want_col = col_of(gs); }
                break;
        }
    }
}

bool editor_handle(const char *line) {
    if (strncmp(line, "edit", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return false;
    const char *a = line + 4;
    while (*a == ' ') a++;
    size_t n = 0;
    if (*a == '"') a++;
    while (*a && *a != '"' && n < sizeof fname - 1) fname[n++] = *a++;
    while (n && fname[n - 1] == ' ') n--;
    fname[n] = '\0';

    if (!fname[0]) { printf("Usage: edit FILE\n"); return true; }
    if (!psramctl_ready()) { printf(ANSI_RED "edit: needs PSRAM" ANSI_RESET "\n"); return true; }
    if (!fs_mounted()) { printf(ANSI_RED "edit: no file system mounted" ANSI_RESET " (SD card in?)\n"); return true; }

    ebuf = ppool_alloc(ED_CAP, PP_SYS);
    ppool_label(ebuf, "edit");
    if (!ebuf) { printf(ANSI_RED "edit: not enough free PSRAM (1 MB): close a window or a program" ANSI_RESET "\n"); return true; }
    message[0] = '\0';
    const char *err = load();
    if (err) { printf(ANSI_RED "edit %s: %s" ANSI_RESET "\n", fname, err); ppool_free(ebuf); ebuf = NULL; return true; }

    if (!console_raw_begin()) { printf(ANSI_RED "edit: no terminal" ANSI_RESET "\n"); ppool_free(ebuf); ebuf = NULL; return true; }
    bool serial = (console_raw_session() != CONSOLE_LOCAL);     // serial or telnet: a real terminal
    run();
    console_raw_write("\x1b[0m", 4);
    if (serial) console_raw_write("\x1b[?1049l", 8);       // back to the screen as it was
    else        console_raw_write("\x1b[2J\x1b[H", 7);     // HDMI console: clear
    console_raw_end();
    ppool_free(ebuf);
    ebuf = NULL;
    return true;
}
