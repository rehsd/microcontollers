// shredx Calculator: ordinary arithmetic in decimal (with fractions), and
// whole numbers in hex and binary as 32-bit values (negative ones as two's
// complement), with AND, OR, XOR, NOT, shifts and MOD. The value always shows
// in all three bases; click one of them (or F6 / F5 / F8) to work in that base.
//
// Keys: digits, A-F (hex), + - * / = Enter, . , Backspace, Esc (clear all),
// Delete (clear entry), & | ^ ~ < > %, Ctrl+C / Ctrl+V. F6 decimal, F5 hex,
// F8 binary (as in Windows' calculator). Right-click the display for a menu.
//
// (It began as calc.binx in the program kit and moved into shredx in v0.19.)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "gui.h"
#include "shredos.h"

#define W           336
#define H           388
#define MARGIN      8
#define DISP_H      112
#define COLS        6
#define ROWS        6
#define GAP         4
#define BTN_W       ((W - 2 * MARGIN - (COLS - 1) * GAP) / COLS)
#define BTN_H       ((H - DISP_H - 3 * MARGIN - (ROWS - 1) * GAP) / ROWS)
#define BTN_Y0      (MARGIN + DISP_H + MARGIN)
#define ROW_Y0      (MARGIN + 50)           // the DEC / HEX / BIN rows in the display
#define ROW_H       19

static gui_win_t *cw;                       // the window (one Calculator at a time)

enum { DEC, HEX, BIN };
static const int radix[3] = { 10, 16, 2 };

// Buttons
enum {
    K_AND, K_OR, K_XOR, K_NOT, K_SHL, K_SHR,
    K_A, K_B, K_CE, K_AC, K_BACK, K_DIV,
    K_C, K_D, K_7, K_8, K_9, K_MUL,
    K_E, K_F, K_4, K_5, K_6, K_SUB,
    K_NEG, K_MOD, K_1, K_2, K_3, K_ADD,
    K_DOT, K_0, K_EQ,                       // the last row: "." , "0" twice as wide, "=" three times
    K_COUNT
};
static const char *const label[K_COUNT] = {
    "AND", "OR", "XOR", "NOT", "<<", ">>",
    "A", "B", "CE", "AC", "Back", "/",
    "C", "D", "7", "8", "9", "*",
    "E", "F", "4", "5", "6", "-",
    "+/-", "Mod", "1", "2", "3", "+",
    ".", "0", "=",
};

static int base = DEC;
static double acc, value;           // what's stored / what shows
static int pending = -1;            // operator waiting for its second number (K_ADD ...), or -1
static char entry[40];              // digits being typed ("" = showing 'value')
static bool typing;
static char expr[128];               // the line above the number: "12 +"
static const char *error;           // "Can't divide by zero" until the next key
static int hot = -1, down = -1;

// ---------------------------------------------------------------------------
// Numbers
// ---------------------------------------------------------------------------

static bool is_int(double v) { return v == floor(v) && fabs(v) < 9.0e15; }

// As a 32-bit whole number (for hex, binary and the bit operations)
static bool fits32(double v) { return v >= -2147483648.0 && v <= 4294967295.0; }
static int32_t to32(double v) {
    double t = trunc(v);
    if (t < 0) return (int32_t)(int64_t)t;
    return (int32_t)(uint32_t)(uint64_t)t;
}

static void digits_base(char *out, int n, uint32_t u, int r) {
    char t[40];
    int k = 0;
    do { int d = (int)(u % (uint32_t)r); t[k++] = (char)(d < 10 ? '0' + d : 'A' + d - 10); u /= (uint32_t)r; } while (u);
    int j = 0;
    while (k && j < n - 1) out[j++] = t[--k];
    out[j] = '\0';
}

// Groups for reading: 1,234,567 / FF FF / 1111 0000
static void group(char *out, int n, const char *s, int b) {
    const char *dot = strchr(s, '.');
    const char *e = strpbrk(s, "eE");
    int start = (s[0] == '-') ? 1 : 0;
    int end = dot ? (int)(dot - s) : e ? (int)(e - s) : (int)strlen(s);
    int len = end - start, every = b == DEC ? 3 : 4;
    char sep = b == DEC ? ',' : ' ';
    int j = 0;
    if (start && j < n - 1) out[j++] = '-';
    for (int i = 0; i < len && j < n - 2; i++) {
        if (i && (len - i) % every == 0) out[j++] = sep;
        out[j++] = s[start + i];
    }
    snprintf(out + j, (size_t)(n - j), "%s", s + end);
}

static void format(char *out, int n, double v, int b) {
    if (b == DEC) {
        if (is_int(v)) snprintf(out, (size_t)n, "%.0f", v);
        else {
            snprintf(out, (size_t)n, "%.12g", v);
            if (strchr(out, '.') && !strpbrk(out, "eE")) {          // 0.1000 -> 0.1
                char *z = out + strlen(out) - 1;
                while (*z == '0') *z-- = '\0';
                if (*z == '.') *z = '\0';
            }
        }
        if (!strcmp(out, "-0")) strcpy(out, "0");
    } else {
        if (!fits32(v)) { snprintf(out, (size_t)n, "too big for 32 bits"); return; }
        int32_t i = to32(v);
        digits_base(out, n, (uint32_t)i, radix[b]);
    }
}

static double parse(const char *s, int b) {
    if (!s[0]) return 0;
    if (b == DEC) return atof(s);
    uint32_t u = 0;
    for (; *s; s++) {
        int d = *s >= 'A' ? *s - 'A' + 10 : *s - '0';
        u = u * (uint32_t)radix[b] + (uint32_t)d;
    }
    return (double)(int32_t)u;
}

static double wrap(double v) {                              // whole-number bases: 32-bit
    return base == DEC ? v : (double)to32(v);
}

static double apply(double a, int op, double b) {
    int32_t x = to32(a), y = to32(b);
    switch (op) {
        case K_ADD: return wrap(a + b);
        case K_SUB: return wrap(a - b);
        case K_MUL: return wrap(a * b);
        case K_DIV:
            if (b == 0) { error = "Can't divide by zero"; return 0; }
            return base == DEC ? a / b : wrap(trunc(a / b));
        case K_MOD:
            if (b == 0) { error = "Can't divide by zero"; return 0; }
            return base == DEC ? fmod(a, b) : (double)(x % y);
        case K_AND: return (double)(x & y);
        case K_OR:  return (double)(x | y);
        case K_XOR: return (double)(x ^ y);
        case K_SHL: return (double)(int32_t)((uint32_t)x << (y & 31));
        case K_SHR: return (double)(x >> (y & 31));            // keeps the sign, as Windows does
    }
    return b;
}

static const char *op_text(int op) {
    switch (op) {
        case K_ADD: return "+";  case K_SUB: return "-";  case K_MUL: return "*";  case K_DIV: return "/";
        case K_MOD: return "Mod"; case K_AND: return "AND"; case K_OR: return "OR"; case K_XOR: return "XOR";
        case K_SHL: return "<<"; case K_SHR: return ">>";
    }
    return "";
}

static bool digit_ok(int d) { return d < radix[base]; }

static void key_rect(int k, int *x, int *y, int *w, int *h) {
    int r = k / COLS, c = k % COLS;
    *w = BTN_W;
    *h = BTN_H;
    if (k >= K_DOT) {                                       // last row: . | 0 0 | = = =
        r = ROWS - 1;
        int span[3] = { 1, 2, 3 }, at[3] = { 0, 1, 3 };
        c = at[k - K_DOT];
        *w = span[k - K_DOT] * BTN_W + (span[k - K_DOT] - 1) * GAP;
    }
    *x = MARGIN + c * (BTN_W + GAP);
    *y = BTN_Y0 + r * (BTN_H + GAP);
}

static bool key_enabled(int k) {
    if (k >= K_A && k <= K_F) {
        static const int hexd[] = { K_A, K_B, K_C, K_D, K_E, K_F };
        for (int i = 0; i < 6; i++) if (hexd[i] == k) return base == HEX;
    }
    switch (k) {
        case K_2: case K_3: case K_4: case K_5: case K_6: case K_7: case K_8: case K_9: return base != BIN;
        case K_DOT: return base == DEC;
    }
    return true;
}

static int key_digit(int k) {
    switch (k) {
        case K_0: return 0; case K_1: return 1; case K_2: return 2; case K_3: return 3; case K_4: return 4;
        case K_5: return 5; case K_6: return 6; case K_7: return 7; case K_8: return 8; case K_9: return 9;
        case K_A: return 10; case K_B: return 11; case K_C: return 12; case K_D: return 13; case K_E: return 14; case K_F: return 15;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void button(int x, int y, int w, int h, const char *text, bool disabled, bool hot_, bool pressed, bool primary) {
    gfx_surf_t s = gfx_sub(&cw->client, x, y, w, h);
    uint8_t line = VIDEO_RGB(146, 146, 170);
    uint8_t face = primary ? (pressed ? GUI_C_ACCENT : hot_ ? GUI_C_ACCENT_HI : GUI_C_ACCENT)
                           : (pressed ? GUI_C_SELECT : hot_ ? VIDEO_RGB(182, 219, 255) : 0xFF);
    gfx_fill(&s, 0, 0, s.w, s.h, face);
    gfx_frame(&s, 0, 0, s.w, s.h, primary ? GUI_C_ACCENT : line);
    uint8_t fg = disabled ? line : primary ? 0xFF : GUI_C_TEXT;
    int tw = gfx_text_width(&font_ui, text);
    gfx_text(&s, (s.w - tw) / 2, (s.h - font_ui.h) / 2, &font_ui, text, fg, GFX_NONE, s.w - 4);
}

static void draw_key(int k) {
    int x, y, w, h;
    key_rect(k, &x, &y, &w, &h);
    bool en = key_enabled(k);
    button(x, y, w, h, label[k], !en, en && k == hot, en && k == down && k == hot, k == K_EQ);
}

// Text at twice the size: drawn small, then spread out
static void big_text(int right, int y, int max_w, const char *t, uint8_t color, uint8_t bg) {
    gfx_surf_t *s = &cw->client;
    int tw = gfx_text_width(&font_ui_bold, t), th = font_ui_bold.h;
    if (tw * 2 > max_w) {                                   // too long: normal size
        gfx_text(s, right - tw, y + th / 2, &font_ui_bold, t, color, GFX_NONE, max_w);
        return;
    }
    int x0 = right - 2 * tw;
    gfx_fill(s, x0, y, 2 * tw, 2 * th, bg);
    gfx_text(s, x0, y, &font_ui_bold, t, color, GFX_NONE, 0);
    // Spread it out in place, from the bottom right: each pixel goes to where
    // nothing still to be read is (no buffer, so no SRAM taken)
    for (int r = th - 1; r >= 0; r--)
        for (int c = tw - 1; c >= 0; c--) {
            uint8_t v = s->px[(y + r) * s->stride + x0 + c];
            uint8_t *p = s->px + (y + 2 * r) * s->stride + x0 + 2 * c;
            p[0] = p[1] = p[s->stride] = p[s->stride + 1] = v;
        }
}

static void draw_display(void) {
    gfx_surf_t *s = &cw->client;
    const uint8_t white = 0xFF, dim = GUI_C_TEXT_DIM;
    gfx_fill(s, MARGIN, MARGIN, W - 2 * MARGIN, DISP_H, white);
    gfx_frame(s, MARGIN, MARGIN, W - 2 * MARGIN, DISP_H, VIDEO_RGB(146, 146, 170));
    int right = W - MARGIN - 8;
    gfx_text(s, right - gfx_text_width(&font_ui, expr), MARGIN + 4, &font_ui, expr, dim, GFX_NONE, 0);
    char shown[80], raw[48];
    if (error) snprintf(shown, sizeof shown, "%s", error);
    else if (typing) group(shown, sizeof shown, entry[0] ? entry : "0", base);
    else { format(raw, sizeof raw, value, base); group(shown, sizeof shown, raw, base); }
    big_text(right, MARGIN + 20, W - 2 * MARGIN - 16, shown, 0x00, white);

    static const char *const names[3] = { "DEC", "HEX", "BIN" };
    double v = typing ? parse(entry, base) : value;
    for (int b = 0; b < 3; b++) {
        int y = ROW_Y0 + b * ROW_H;
        if (b == base) gfx_fill(s, MARGIN + 2, y, W - 2 * MARGIN - 4, ROW_H - 1, GUI_C_SELECT);
        gfx_text(s, MARGIN + 8, y + 3, &font_ui_bold, names[b], b == base ? GUI_C_ACCENT : dim, GFX_NONE, 0);
        if (error) continue;
        format(raw, sizeof raw, v, b);
        if (!strncmp(raw, "too", 3)) strcpy(shown, raw);
        else group(shown, sizeof shown, raw, b);
        if (b != DEC && !is_int(v) && fits32(v)) strcat(shown, "  (whole part)");
        gfx_text(s, MARGIN + 46, y + 4, &font_term, shown, 0x00, GFX_NONE, W - 2 * MARGIN - 54);
    }
    gui_dirty(cw, gfx_rect(MARGIN, MARGIN, W - 2 * MARGIN, DISP_H));
}

static void draw_all(void) {
    gfx_fill(&cw->client, 0, 0, W, H, GUI_C_FACE);
    draw_display();
    for (int k = 0; k < K_COUNT; k++) draw_key(k);
    gui_dirty(cw, gfx_rect(0, 0, W, H));
}

static void redraw_key(int k) {
    if (k < 0) return;
    int x, y, w, h;
    draw_key(k);
    key_rect(k, &x, &y, &w, &h);
    gui_dirty(cw, gfx_rect(x, y, w, h));
}

// ---------------------------------------------------------------------------
// What the keys do
// ---------------------------------------------------------------------------

static double current(void) { return typing ? parse(entry, base) : value; }

static void set_base(int b) {
    if (b == base) return;
    value = current();
    if (b != DEC) value = fits32(value) ? (double)to32(value) : 0;
    if (b != DEC && pending >= 0) acc = fits32(acc) ? (double)to32(acc) : 0;
    typing = false;
    entry[0] = '\0';
    base = b;
    if (pending >= 0) {
        char a[48];
        format(a, sizeof a, acc, base);
        snprintf(expr, sizeof expr, "%s %s", a, op_text(pending));
    }
    draw_all();
}

static void press(int k) {
    if (!key_enabled(k)) return;
    if (error) { error = NULL; acc = value = 0; pending = -1; typing = false; entry[0] = '\0'; expr[0] = '\0';
                 if (k == K_AC || k == K_CE) { draw_display(); return; } }
    int d = key_digit(k);
    if (d >= 0 || k == K_DOT) {
        if (!typing) { entry[0] = '\0'; typing = true; }
        size_t n = strlen(entry);
        int maxd = base == DEC ? 16 : base == HEX ? 8 : 32;
        int digits = 0;
        for (size_t i = 0; i < n; i++) if (entry[i] != '.' && entry[i] != '-') digits++;
        if (k == K_DOT) {
            if (strchr(entry, '.')) return;
            if (n == 0) { strcpy(entry, "0"); n = 1; }
            entry[n] = '.'; entry[n + 1] = '\0';
        } else {
            if (!digit_ok(d) || digits >= maxd || n + 2 >= sizeof entry) return;
            if (!strcmp(entry, "0")) n = 0;
            entry[n] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
            entry[n + 1] = '\0';
        }
        draw_display();
        return;
    }
    switch (k) {
        case K_BACK:
            if (typing && entry[0]) entry[strlen(entry) - 1] = '\0';
            break;
        case K_CE:
            typing = true;
            entry[0] = '\0';
            break;
        case K_AC:
            acc = value = 0;
            pending = -1;
            typing = false;
            entry[0] = '\0';
            expr[0] = '\0';
            break;
        case K_NEG:
            if (typing && entry[0]) {
                if (base == DEC) {
                    if (entry[0] == '-') memmove(entry, entry + 1, strlen(entry));
                    else if (strlen(entry) + 1 < sizeof entry) { memmove(entry + 1, entry, strlen(entry) + 1); entry[0] = '-'; }
                } else { value = wrap(-parse(entry, base)); typing = false; }
            } else { value = wrap(-current()); typing = false; }
            break;
        case K_NOT:
            value = (double)~to32(current());
            typing = false;
            break;
        case K_EQ:
            if (pending >= 0) {
                double b = current();
                char a1[48], a2[48];
                format(a1, sizeof a1, acc, base);
                format(a2, sizeof a2, b, base);
                snprintf(expr, sizeof expr, "%s %s %s =", a1, op_text(pending), a2);
                value = apply(acc, pending, b);
                pending = -1;
                typing = false;
            }
            break;
        default: {                                          // a two-number operator
            double b = current();
            if (pending >= 0 && typing) value = apply(acc, pending, b);
            else value = b;
            acc = value;
            pending = k;
            typing = false;
            entry[0] = '\0';
            char a[48];
            format(a, sizeof a, acc, base);
            snprintf(expr, sizeof expr, "%s %s", a, op_text(k));
            break;
        }
    }
    draw_display();
}

static void copy(void) {
    char t[48];
    if (typing) snprintf(t, sizeof t, "%s", entry[0] ? entry : "0");
    else format(t, sizeof t, value, base);
    gui_clip_set(t, (int)strlen(t));
}

static void paste(void) {
    char t[64];
    int n = 0;
    const char *cl = gui_clip_get(&n);
    if (!cl) return;
    if (n > (int)sizeof t - 1) n = (int)sizeof t - 1;
    memcpy(t, cl, (size_t)n);
    t[n] = '\0';
    char *p = t;
    while (*p == ' ') p++;
    int b = base;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { b = HEX; p += 2; }
    else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) { b = BIN; p += 2; }
    char clean[40];
    int j = 0;
    for (; *p && j < (int)sizeof clean - 1; p++) {
        char c = (*p >= 'a' && *p <= 'f') ? (char)(*p - 32) : *p;
        if (c == ',' || c == ' ' || c == '_') continue;
        bool ok = (c >= '0' && c <= '9' && c - '0' < radix[b]) || (b == HEX && c >= 'A' && c <= 'F') ||
                  (b == DEC && (c == '.' || (c == '-' && j == 0)));
        if (!ok) break;
        clean[j++] = c;
    }
    clean[j] = '\0';
    if (!n || !j) return;
    value = parse(clean, b);
    if (base != DEC) value = fits32(value) ? (double)to32(value) : 0;
    typing = false;
    draw_display();
}

static int key_at(int x, int y) {
    for (int k = 0; k < K_COUNT; k++) {
        int kx, ky, kw, kh;
        key_rect(k, &kx, &ky, &kw, &kh);
        if (x >= kx && x < kx + kw && y >= ky && y < ky + kh) return k;
    }
    return -1;
}

static void keyboard(const gui_event_t *e) {
    bool ctrl = e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
    char ch = gui_key_char(e->key, e->mods);
    if (ctrl && (ch == 'c' || ch == 'C' || e->key == HID_KEY_C)) { copy(); return; }
    if (ctrl && (ch == 'v' || ch == 'V' || e->key == HID_KEY_V)) { paste(); return; }
    switch (e->key) {
        case 0x3E: set_base(HEX); return;               // F5
        case 0x3F: set_base(DEC); return;               // F6
        case 0x41: set_base(BIN); return;               // F8
        case HID_KEY_ENTER: case 0x58: press(K_EQ); return;          // Enter, keypad Enter
        case HID_KEY_BACKSPACE: press(K_BACK); return;
        case HID_KEY_ESCAPE: press(K_AC); return;
        case 0x4C: press(K_CE); return;                 // Delete
    }
    char c = ch;
    if (c >= 'a' && c <= 'f') c = (char)(c - 32);
    static const char *const map = "0123456789ABCDEF";
    const char *p = c ? strchr(map, c) : NULL;
    if (p) {
        static const int dk[16] = { K_0, K_1, K_2, K_3, K_4, K_5, K_6, K_7, K_8, K_9, K_A, K_B, K_C, K_D, K_E, K_F };
        press(dk[p - map]);
        return;
    }
    switch (c) {
        case '+': press(K_ADD); break;  case '-': press(K_SUB); break;
        case '*': press(K_MUL); break;  case '/': press(K_DIV); break;
        case '=': press(K_EQ); break;   case '.': case ',': press(K_DOT); break;
        case '%': press(K_MOD); break;  case '&': press(K_AND); break;
        case '|': press(K_OR); break;   case '^': press(K_XOR); break;
        case '~': press(K_NOT); break;  case '<': press(K_SHL); break;
        case '>': press(K_SHR); break;
    }
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

static void menu_chosen(int item, void *ctx) {
    (void)ctx;
    if (!cw) return;
    if (item == 0) copy();
    else if (item == 1) paste();
    else if (item == 3) set_base(DEC);
    else if (item == 4) set_base(HEX);
    else if (item == 5) set_base(BIN);
}

static void calc_paint(gui_win_t *w) { (void)w; draw_all(); }

static bool calc_event(gui_win_t *w, const gui_event_t *e) {
    static const char *const menu[] = { "Copy\tCtrl+C", "Paste\tCtrl+V", "-", "Decimal\tF6", "Hex\tF5", "Binary\tF8" };
    switch (e->type) {
        case GUI_EV_KEY:
            keyboard(e);
            return true;
        case GUI_EV_MOUSE_MOVE: {
            int k = key_at(e->x, e->y);
            if (k != hot) { int was = hot; hot = k; redraw_key(was); redraw_key(k); }
            return true;
        }
        case GUI_EV_MOUSE_DOWN:
            if (e->button == SHRED_MOUSE_RIGHT) {
                if (e->y < MARGIN + DISP_H) {
                    int sx, sy;
                    gui_client_to_screen(w, e->x, e->y, &sx, &sy);
                    gui_menu(w, sx, sy, menu, 6, menu_chosen, NULL);
                }
                return true;
            }
            if (e->button != SHRED_MOUSE_LEFT) return true;
            if (e->y >= ROW_Y0 && e->y < ROW_Y0 + 3 * ROW_H) { set_base((e->y - ROW_Y0) / ROW_H); return true; }
            down = key_at(e->x, e->y);
            hot = down;
            redraw_key(down);
            return true;
        case GUI_EV_MOUSE_UP:
            if (e->button == SHRED_MOUSE_LEFT && down >= 0) {
                int k = down;
                down = -1;
                redraw_key(k);
                if (key_at(e->x, e->y) == k) press(k);
            }
            return true;
        case GUI_EV_BLUR:
            if (hot >= 0) { int was = hot; hot = -1; redraw_key(was); }
            return true;
    }
    return false;
}

static void calc_destroy(gui_win_t *w) { if (cw == w) cw = NULL; }

void gui_calc_open(void) {
    if (cw) { gui_window_show(cw); return; }
    gui_win_t *w = gui_window_new("Calculator", icon_calc16, W, H, GUI_WIN_MINIMIZE);
    if (!w) return;
    cw = w;
    hot = down = -1;
    w->paint = calc_paint;
    w->event = calc_event;
    w->destroy = calc_destroy;
    gui_window_repaint(w);
}
