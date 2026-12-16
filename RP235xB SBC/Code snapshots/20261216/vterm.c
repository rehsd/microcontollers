#include <string.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include <stdlib.h>
#include "pico/mutex.h"
#include "pico/critical_section.h"
#include "pico/stdio/driver.h"
#include "video.h"
#include "vfont.h"
#include "vterm.h"
#include "psramctl.h"
#include "gfx.h"

#define COLS_MAX    (640 / VFONT_W)
#define ROWS_MAX    (480 / VFONT_H)

typedef struct {
    char    ch;
    uint8_t fg, bg;                 // RGB332
} cell_t;

static cell_t cells[ROWS_MAX][COLS_MAX];   // the text, so the screen can be redrawn
static int    cols, rows;
static int    cx, cy;                       // cursor (cx can be == cols: wrap pending)
static bool   ready = false;
static int    pause_depth = 1;              // starts paused (boot screen stays up)
static mutex_t lock;                        // printf can come from either core

// Scrollback: a ring of lines that scrolled off the top
typedef cell_t sb_line_t[COLS_MAX];
static sb_line_t __uninitialized_psram("vterm") sb_psram[VTERM_SCROLLBACK_LINES];
static sb_line_t *sb = NULL;                // sb_psram, or a heap buffer without PSRAM
static int    sb_cap = 0;                   // lines
static int    sb_head = 0;                  // slot the next line goes into
static int    sb_count = 0;                 // lines stored
static bool   sb_in_psram = false;
static int    view = 0;                     // lines scrolled back (0 = live screen)

// Scroll requests (from the keyboard on core 1), carried out by vterm_task
static critical_section_t req_cs;
static int    req_delta = 0;

// Current attributes
static int     fg_index = 7, bg_index = -1; // 0-15 = ANSI palette, -1 = fg_rgb / default bg
static uint8_t fg_rgb, bg_rgb;
static bool    bold = false, inverse = false;

// Escape sequence parser
static enum { ST_NORMAL, ST_ESC, ST_CSI } st = ST_NORMAL;
static int  params[8];
static int  nparams;
static bool csi_private;

// Cursor
static bool cursor_drawn = false;
static bool cursor_phase = true;
static absolute_time_t next_blink;

// 16 ANSI colors, chosen to read well on the dark gray background
static const uint8_t ansi16[16] = {
    VIDEO_RGB(0, 0, 0),       VIDEO_RGB(200, 40, 40),   VIDEO_RGB(40, 190, 40),   VIDEO_RGB(200, 180, 0),
    VIDEO_RGB(40, 100, 255),  VIDEO_RGB(190, 40, 190),  VIDEO_RGB(40, 190, 190),  VIDEO_RGB(200, 200, 200),
    VIDEO_RGB(110, 110, 110), VIDEO_RGB(255, 90, 90),   VIDEO_RGB(90, 255, 90),   VIDEO_RGB(255, 255, 90),
    VIDEO_RGB(100, 140, 255), VIDEO_RGB(255, 90, 255),  VIDEO_RGB(90, 255, 255),  VIDEO_RGB(255, 255, 255),
};

// xterm 256-color index to RGB332
static uint8_t color256(int n) {
    if (n < 0 || n > 255) return ansi16[7];
    if (n < 16) return ansi16[n];
    if (n >= 232) {                                       // gray ramp
        int v = 8 + (n - 232) * 10;
        return VIDEO_RGB(v, v, v);
    }
    static const uint8_t lvl[6] = { 0, 95, 135, 175, 215, 255 };
    n -= 16;
    return VIDEO_RGB(lvl[n / 36], lvl[(n / 6) % 6], lvl[n % 6]);
}

static uint8_t eff_fg(void) {
    if (fg_index >= 0) return ansi16[(bold && fg_index < 8) ? fg_index + 8 : fg_index];
    return fg_rgb;
}

static uint8_t eff_bg(void) {
    if (bg_index >= 0) return ansi16[bg_index];
    return bg_rgb;
}

static void attr_reset(void) {
    fg_index = 7;
    bg_index = -1;
    bg_rgb   = VTERM_BG;
    bold     = false;
    inverse  = false;
}

// Where the text is drawn: the HDMI screen in the 8x16 font, or (while the
// GUI is up) the Terminal window's picture, in its own font
static uint8_t *t_px;                       // NULL: the screen
static int      t_stride;
static const gfx_font_t *t_font;            // NULL: vfont 8x16
static int      t_gw = VFONT_W, t_gh = VFONT_H;
static volatile uint32_t dirty_rows;        // rows drawn since vterm_take_dirty() (the GUI's copy)

static inline uint8_t *target(void) { return t_px ? t_px : video_fb(); }
static inline int target_stride(void) { return t_px ? t_stride : VIDEO_WIDTH; }

// The console owns the screen (not paused for a video demo)
static inline bool owns_screen(void) {
    return ready && pause_depth == 0 && target() != NULL;
}

// Live text can be drawn: owns the screen and not looking at scrollback
static inline bool drawing(void) {
    return owns_screen() && view == 0;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void draw_glyph(int r, int c, const cell_t *k, bool invert) {
    uint8_t fg = invert ? k->bg : k->fg;
    uint8_t bg = invert ? k->fg : k->bg;
    char ch = (k->ch >= VFONT_FIRST && k->ch < VFONT_FIRST + VFONT_COUNT) ? k->ch : '?';
    int stride = target_stride();
    uint8_t *p = target() + (r * t_gh) * stride + c * t_gw;
    dirty_rows |= 1u << r;
    if (t_font) {
        const uint16_t *g = t_font->rows + (ch - t_font->first) * t_font->h;
        for (int y = 0; y < t_gh; y++, p += stride) {
            uint16_t bits = g[y];
            for (int x = 0; x < t_gw; x++) p[x] = (bits & (0x8000u >> x)) ? fg : bg;
        }
        return;
    }
    const uint8_t *g = vfont_8x16[ch - VFONT_FIRST];
    for (int y = 0; y < VFONT_H; y++, p += stride) {
        uint8_t bits = g[y];
        for (int x = 0; x < VFONT_W; x++) p[x] = (bits & (0x80 >> x)) ? fg : bg;
    }
}

static void draw_cell(int r, int c, bool invert) {
    draw_glyph(r, c, &cells[r][c], invert);
}

static void redraw_all(void) {
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) draw_cell(r, c, false);
    // Any strip below the last text row (none at 640x480 or 320x240)
    int used = rows * VFONT_H;
    if (!t_px && used < VIDEO_HEIGHT) video_fill_rect(0, used, VIDEO_WIDTH, VIDEO_HEIGHT - used, VTERM_BG);
}

// Scrollback line i (0 = oldest)
static const cell_t *sb_line(int i) {
    return sb[(sb_head - sb_count + i + sb_cap) % sb_cap];
}

static bool alt_on;                         // the alternate screen is showing (ESC[?1049h)

static void sb_push(const cell_t *line) {
    if (!sb || alt_on) return;                              // the alternate screen keeps no scrollback
    memcpy(sb[sb_head], line, sizeof(cell_t) * (size_t)cols);
    sb_head = (sb_head + 1) % sb_cap;
    if (sb_count < sb_cap) sb_count++;
}

// Draw the screen 'view' lines back, with a marker at the top right
static void draw_view(void) {
    int top = sb_count - view;                              // first line shown (history, then live)
    for (int r = 0; r < rows; r++) {
        int n = top + r;
        const cell_t *line = n < sb_count ? sb_line(n) : cells[n - sb_count];
        for (int c = 0; c < cols; c++) draw_glyph(r, c, &line[c], false);
    }
    char tag[32];
    int len = snprintf(tag, sizeof(tag), " -%d of %d ", view, sb_count);
    if (len > cols) len = cols;
    for (int i = 0; i < len; i++) {
        cell_t k = { tag[i], VIDEO_RGB(0, 0, 0), ansi16[11] };   // black on yellow
        draw_glyph(0, cols - len + i, &k, false);
    }
}

static void cursor_hide(void) {
    if (cursor_drawn && drawing()) draw_cell(cy, cx < cols ? cx : cols - 1, false);
    cursor_drawn = false;
}

static void cursor_show(void) {
    if (!drawing()) return;
    draw_cell(cy, cx < cols ? cx : cols - 1, true);
    cursor_drawn = true;
}

// ---------------------------------------------------------------------------
// Text operations
// ---------------------------------------------------------------------------

static void erase_cells(int r, int c0, int c1) {          // inclusive
    if (c0 < 0) c0 = 0;
    if (c1 >= cols) c1 = cols - 1;
    for (int c = c0; c <= c1; c++) {
        cells[r][c] = (cell_t){ ' ', eff_fg(), eff_bg() };
        if (drawing()) draw_cell(r, c, false);
    }
}

static void scroll_up(void) {
    sb_push(cells[0]);                                      // keep the top line for scrollback
    memmove(&cells[0][0], &cells[1][0], sizeof(cells[0]) * (size_t)(rows - 1));
    for (int c = 0; c < cols; c++) cells[rows - 1][c] = (cell_t){ ' ', ansi16[7], VTERM_BG };
    if (drawing()) {
        // A line at a time: the Terminal window's text sits inside a wider picture
        int stride = target_stride();
        uint8_t *base = target();
        size_t line = (size_t)cols * (size_t)t_gw;
        int lines = rows * t_gh;
        for (int y = 0; y < lines - t_gh; y++) memcpy(base + y * stride, base + (y + t_gh) * stride, line);
        for (int y = lines - t_gh; y < lines; y++) memset(base + y * stride, VTERM_BG, line);
        dirty_rows = 0xFFFFFFFFu;
    }
}

static void line_feed(void) {
    if (++cy >= rows) {
        cy = rows - 1;
        scroll_up();
    }
}

// True from a clear until the first character: newlines are dropped then, so
// the screen doesn't start with blank lines (the banner begins with two, which
// suit the serial console, not an empty screen)
static bool fresh = true;

static void put_char(char ch) {
    fresh = false;
    if (cx >= cols) {                                       // wrap
        cx = 0;
        line_feed();
    }
    uint8_t fg = eff_fg(), bg = eff_bg();
    cells[cy][cx] = inverse ? (cell_t){ ch, bg, fg } : (cell_t){ ch, fg, bg };
    if (drawing()) draw_cell(cy, cx, false);
    cx++;
}

static void clear_all(void) {
    fresh = true;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) cells[r][c] = (cell_t){ ' ', ansi16[7], VTERM_BG };
    if (drawing()) {
        int stride = target_stride();
        for (int y = 0; y < rows * t_gh; y++) memset(target() + y * stride, VTERM_BG, (size_t)cols * (size_t)t_gw);
        if (!t_px) memset(video_fb(), VTERM_BG, (size_t)VIDEO_WIDTH * VIDEO_HEIGHT);
        dirty_rows = 0xFFFFFFFFu;
    }
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void do_sgr(void) {
    if (nparams == 0) { attr_reset(); return; }
    for (int i = 0; i < nparams; i++) {
        int p = params[i];
        if (p == 0) attr_reset();
        else if (p == 1) bold = true;
        else if (p == 22) bold = false;
        else if (p == 7) inverse = true;
        else if (p == 27) inverse = false;
        else if (p >= 30 && p <= 37) fg_index = p - 30;
        else if (p >= 90 && p <= 97) fg_index = p - 90 + 8;
        else if (p == 39) fg_index = 7;
        else if (p >= 40 && p <= 47) bg_index = p - 40;
        else if (p >= 100 && p <= 107) bg_index = p - 100 + 8;
        else if (p == 49) { bg_index = -1; bg_rgb = VTERM_BG; }
        else if ((p == 38 || p == 48) && i + 1 < nparams) {
            uint8_t col;
            if (params[i + 1] == 5 && i + 2 < nparams) {
                col = color256(params[i + 2]);
                i += 2;
            } else if (params[i + 1] == 2 && i + 4 < nparams) {
                col = VIDEO_RGB(params[i + 2] & 0xFF, params[i + 3] & 0xFF, params[i + 4] & 0xFF);
                i += 4;
            } else {
                break;
            }
            if (p == 38) { fg_index = -1; fg_rgb = col; }
            else         { bg_index = -1; bg_rgb = col; }
        }
    }
}

// The alternate screen, as in xterm and Tera Term: ESC[?1049h saves the
// screen, the cursor and the colors and shows a blank screen; ESC[?1049l puts
// them all back. While it shows, the scrollback is hidden and nothing is added
// to it (the console's lock screen uses this, so the screen comes back after
// signing in and can't be scrolled back to while locked).
static cell_t __uninitialized_psram("vterm") alt_cells[ROWS_MAX][COLS_MAX];
static struct { int cx, cy, fg_index, bg_index, sb_count; uint8_t fg_rgb, bg_rgb; bool bold, inverse, fresh; } alt_saved;

static void alt_screen(bool show) {
    if (show) {
        if (!alt_on) {
            memcpy(alt_cells, cells, sizeof cells);
            alt_saved.cx = cx;                 alt_saved.cy = cy;
            alt_saved.fg_index = fg_index;     alt_saved.bg_index = bg_index;
            alt_saved.fg_rgb = fg_rgb;         alt_saved.bg_rgb = bg_rgb;
            alt_saved.bold = bold;             alt_saved.inverse = inverse;
            alt_saved.sb_count = sb_count;     alt_saved.fresh = fresh;
            alt_on = true;
        }
        sb_count = 0;                                       // hidden, and frozen (sb_push)
        view = 0;
        clear_all();
        cx = cy = 0;
    } else if (alt_on) {
        memcpy(cells, alt_cells, sizeof cells);
        cx = alt_saved.cx;                 cy = alt_saved.cy;
        fg_index = alt_saved.fg_index;     bg_index = alt_saved.bg_index;
        fg_rgb = alt_saved.fg_rgb;         bg_rgb = alt_saved.bg_rgb;
        bold = alt_saved.bold;             inverse = alt_saved.inverse;
        sb_count = alt_saved.sb_count;     fresh = alt_saved.fresh;
        alt_on = false;
        view = 0;
        if (drawing()) redraw_all();
    }
}

static void do_csi(char final) {
    int p0 = nparams > 0 ? params[0] : 0;
    int p1 = nparams > 1 ? params[1] : 0;
    if (csi_private) {                                      // ESC[?...: only the alternate screen is acted on
        if ((final == 'h' || final == 'l') && (p0 == 1049 || p0 == 1047 || p0 == 47)) alt_screen(final == 'h');
        return;                                             // others (ESC[?25l) are ignored
    }
    int ccol = cx < cols ? cx : cols - 1;
    switch (final) {
        case 'm': do_sgr(); break;
        case 'K':                                           // erase in line
            if (p0 == 0)      erase_cells(cy, ccol, cols - 1);
            else if (p0 == 1) erase_cells(cy, 0, ccol);
            else              erase_cells(cy, 0, cols - 1);
            break;
        case 'J':                                           // erase in display
            if (p0 == 2 || p0 == 3) {
                if (p0 == 3) { sb_count = 0; view = 0; }    // 3: the scrollback too (as xterm does)
                clear_all();
            } else if (p0 == 0) {
                erase_cells(cy, ccol, cols - 1);
                for (int r = cy + 1; r < rows; r++) erase_cells(r, 0, cols - 1);
            } else {
                for (int r = 0; r < cy; r++) erase_cells(r, 0, cols - 1);
                erase_cells(cy, 0, ccol);
            }
            break;
        case 'H': case 'f':
            cy = clampi((p0 ? p0 : 1) - 1, 0, rows - 1);
            cx = clampi((p1 ? p1 : 1) - 1, 0, cols - 1);
            break;
        case 'A': cy = clampi(cy - (p0 ? p0 : 1), 0, rows - 1); break;
        case 'B': cy = clampi(cy + (p0 ? p0 : 1), 0, rows - 1); break;
        case 'C': cx = clampi(ccol + (p0 ? p0 : 1), 0, cols - 1); break;
        case 'D': cx = clampi(ccol - (p0 ? p0 : 1), 0, cols - 1); break;
        case 'G': cx = clampi((p0 ? p0 : 1) - 1, 0, cols - 1); break;
        default: break;                                     // anything else is ignored
    }
}

static void feed(char ch) {
    if (st == ST_ESC) {
        if (ch == '[') {
            st = ST_CSI;
            nparams = 0;
            csi_private = false;
            memset(params, 0, sizeof(params));
        } else {
            st = ST_NORMAL;                                 // other ESC sequences ignored
        }
        return;
    }
    if (st == ST_CSI) {
        if (ch >= '0' && ch <= '9') {
            if (nparams == 0) nparams = 1;
            if (nparams <= 8) params[nparams - 1] = params[nparams - 1] * 10 + (ch - '0');
        } else if (ch == ';') {
            if (nparams == 0) nparams = 1;                  // empty first parameter
            if (nparams < 8) nparams++;
        } else if (ch == '?' || ch == '>' || ch == '=') {
            csi_private = true;
        } else if (ch >= 0x40 && ch <= 0x7E) {
            do_csi(ch);
            st = ST_NORMAL;
        } else {
            st = ST_NORMAL;                                 // malformed: give up on it
        }
        return;
    }

    switch (ch) {
        case 0x1B: st = ST_ESC; break;
        case '\r': cx = 0; break;
        case '\n': if (!fresh) { cx = 0; line_feed(); } break;   // newline (stdio CRLF translation is off)
        case '\b': if (cx > 0) cx = (cx >= cols ? cols - 1 : cx - 1); break;
        case '\t': cx = clampi((cx + 8) & ~7, 0, cols - 1); break;
        case '\a': break;                                   // bell: no sound here
        default:
            if ((unsigned char)ch >= 0x20) put_char(ch);
            break;
    }
}

// Show the view 'v' lines back (0 = live). Call with the lock held.
static void set_view(int v) {
    v = clampi(v, 0, sb_count);
    if (v == view) return;
    if (view == 0) cursor_hide();                           // leaving the live screen
    view = v;
    if (!owns_screen()) return;
    if (view == 0) {
        redraw_all();
        cursor_phase = true;
        next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
        cursor_show();
    } else {
        cursor_drawn = false;
        draw_view();
    }
}

// ---------------------------------------------------------------------------
// stdio driver and public functions
// ---------------------------------------------------------------------------

static void vterm_out_chars(const char *buf, int len) {
    if (!ready) return;
    mutex_enter_blocking(&lock);
    set_view(0);                                            // new text: back to the live screen
    cursor_hide();
    for (int i = 0; i < len; i++) feed(buf[i]);
    cursor_phase = true;                                    // keep the cursor solid while text flows
    next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
    cursor_show();
    mutex_exit(&lock);
}

static stdio_driver_t vterm_driver = {
    .out_chars = vterm_out_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = false,
#endif
};

void vterm_init(void) {
    if (ready) return;
    mutex_init(&lock);
    critical_section_init(&req_cs);
    if (psramctl_ready()) {
        sb = sb_psram;
        sb_cap = VTERM_SCROLLBACK_LINES;
        sb_in_psram = true;
    } else {
        sb = malloc(sizeof(sb_line_t) * VTERM_SCROLLBACK_SRAM_LINES);
        sb_cap = sb ? VTERM_SCROLLBACK_SRAM_LINES : 0;
    }
    cols = VIDEO_WIDTH / VFONT_W;
    rows = VIDEO_HEIGHT / VFONT_H;
    if (cols > COLS_MAX) cols = COLS_MAX;
    if (rows > ROWS_MAX) rows = ROWS_MAX;
    attr_reset();
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) cells[r][c] = (cell_t){ ' ', ansi16[7], VTERM_BG };
    cx = cy = 0;
    next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
    ready = true;
    stdio_set_driver_enabled(&vterm_driver, true);
}

stdio_driver_t *vterm_stdio_driver(void) { return &vterm_driver; }

bool vterm_active(void) { return owns_screen(); }

void vterm_size(int *c, int *r) {
    if (c) *c = cols;
    if (r) *r = rows;
}

void vterm_pause(void) {
    if (!ready) return;
    mutex_enter_blocking(&lock);
    cursor_hide();
    view = 0;                                               // the demo's screen replaces any scrollback view
    pause_depth++;
    mutex_exit(&lock);
}

void vterm_resume(void) {
    if (!ready) return;
    mutex_enter_blocking(&lock);
    if (pause_depth > 0) pause_depth--;
    if (drawing()) {
        redraw_all();
        cursor_phase = true;
        next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
        cursor_show();
    }
    mutex_exit(&lock);
}

void vterm_set_target(uint8_t *px, int stride, const gfx_font_t *font) {
    if (!ready) return;
    mutex_enter_blocking(&lock);
    cursor_hide();
    t_px = px;
    t_stride = stride;
    t_font = px ? font : NULL;
    t_gw = t_font ? (t_font->fixed ? t_font->fixed : 8) : VFONT_W;
    t_gh = t_font ? t_font->h : VFONT_H;
    if (owns_screen()) {
        if (view) draw_view(); else redraw_all();
        cursor_phase = true;
        next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
        cursor_show();
    }
    mutex_exit(&lock);
}

uint32_t vterm_take_dirty(void) {
    uint32_t d = dirty_rows;
    dirty_rows &= ~d;
    return d;
}

bool vterm_paused(void) { return ready && pause_depth > 0; }

void vterm_char_size(int *w, int *h) {
    if (w) *w = t_gw;
    if (h) *h = t_gh;
}

void vterm_clear(void) {
    if (!ready) return;
    mutex_enter_blocking(&lock);
    view = 0;
    cursor_drawn = false;
    clear_all();
    cx = cy = 0;
    cursor_show();
    mutex_exit(&lock);
}

void vterm_scroll_request(int lines) {
    if (!ready) return;
    critical_section_enter_blocking(&req_cs);
    req_delta = clampi(req_delta + clampi(lines, -VTERM_SCROLL_ALL, VTERM_SCROLL_ALL),
                       -VTERM_SCROLL_ALL, VTERM_SCROLL_ALL);
    critical_section_exit(&req_cs);
}

bool vterm_scrolled_back(void) { return view != 0; }

int vterm_scrollback_capacity(bool *in_psram) {
    if (in_psram) *in_psram = sb_in_psram;
    return sb_cap;
}

void vterm_task(void) {
    if (!ready) return;
    critical_section_enter_blocking(&req_cs);
    int d = req_delta;
    req_delta = 0;
    critical_section_exit(&req_cs);
    if (d != 0 && owns_screen()) {
        mutex_enter_blocking(&lock);
        set_view(view + d);
        mutex_exit(&lock);
    }

    if (!drawing() || !time_reached(next_blink)) return;
    if (!mutex_try_enter(&lock, NULL)) return;              // busy printing: try next time
    next_blink = make_timeout_time_ms(VTERM_CURSOR_MS);
    cursor_phase = !cursor_phase;
    if (cursor_phase) cursor_show();
    else              cursor_hide();
    mutex_exit(&lock);
}
