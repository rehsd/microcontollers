// shredx Paint: draw in the screen's 256 colors. Pencil, brush, line,
// rectangle, ellipse (outline or filled), fill, eraser and color picker;
// left button draws in the first color, right button in the second. Undo,
// zoom (1x, 2x, 4x, 8x) with scroll bars. Saves 8-bit BMP or PNG files (by
// the name's ending; BMP otherwise); opens BMP, PNG and JPEG (bigger
// pictures are shrunk to fit 1024 x 768).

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

#define PW_W        580
#define PW_H        400
#define MENU_H      22
#define TOOLS_W     62
#define PAL_H       72
#define STATUS_H    20
#define MAX_W       1024
#define MAX_H       768
#define UNDO_MAX    8
#define C_BACK      VIDEO_RGB(146, 146, 170)
#define TB          28              // tool button size

enum { T_PENCIL, T_BRUSH, T_LINE, T_RECT, T_ELLIPSE, T_FILL, T_ERASER, T_PICKER, TOOLS };
static const uint8_t *const tool_icons[TOOLS] = { icon_pencil16, icon_brush16, icon_line16, icon_rect16,
                                                  icon_ellipse16, icon_fill16, icon_eraser16, icon_picker16 };
static const char *const tool_names[TOOLS] = { "Pencil", "Brush", "Line", "Rectangle", "Ellipse", "Fill", "Eraser", "Pick a color" };

typedef struct {
    gw_form_t form;
    gw_t *menubar;
    uint8_t *px;                    // the picture
    int w, h;
    uint8_t *undo[UNDO_MAX];        // snapshots, oldest first
    int nundo, undo_cap;
    int tool, size;                 // size: brush/eraser 1-3 (small, medium, large)
    bool filled;
    uint8_t c1, c2;                 // left and right button colors
    int zoom, sx, sy;               // zoom; first canvas pixel shown
    bool down;
    uint8_t down_color;
    int x0, y0, lx, ly;             // drag start, last point (canvas)
    gfx_rect_t shape;               // the shape drawn so far while dragging (to restore)
    int vthumb, hthumb;             // scroll bar thumb drags (-1: none)
    bool modified;
    char path[256];
    int pending;                    // after "Save changes?": 0 close, 1 new, 2 open
    int mx, my;                     // pointer over the canvas (-1: not)
} pt_t;

static gui_win_t *menu_win;

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

static gfx_rect_t view_rect(gui_win_t *w) {
    return gfx_rect(TOOLS_W, MENU_H, w->client.w - TOOLS_W - GW_SCROLL_W, w->client.h - MENU_H - PAL_H - STATUS_H - GW_SCROLL_W);
}

static void clamp_scroll(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    int vw = v.w / p->zoom, vh = v.h / p->zoom;
    if (p->sx > p->w - vw) p->sx = p->w - vw;
    if (p->sy > p->h - vh) p->sy = p->h - vh;
    if (p->sx < 0) p->sx = 0;
    if (p->sy < 0) p->sy = 0;
}

// Where the canvas sits in the view (centered when it's smaller)
static void canvas_origin(gui_win_t *w, int *ox, int *oy) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    int cw = p->w * p->zoom, ch = p->h * p->zoom;
    *ox = v.x + (cw < v.w ? (v.w - cw) / 2 : -p->sx * p->zoom);
    *oy = v.y + (ch < v.h ? (v.h - ch) / 2 : -p->sy * p->zoom);
}

static bool to_canvas(gui_win_t *w, int x, int y, int *cx, int *cy) {
    pt_t *p = w->data;
    int ox, oy;
    canvas_origin(w, &ox, &oy);
    *cx = (x - ox) >= 0 ? (x - ox) / p->zoom : -1 - (ox - x - 1) / p->zoom;
    *cy = (y - oy) >= 0 ? (y - oy) / p->zoom : -1 - (oy - y - 1) / p->zoom;
    return *cx >= 0 && *cy >= 0 && *cx < p->w && *cy < p->h;
}

// ---------------------------------------------------------------------------
// Drawing the window
// ---------------------------------------------------------------------------

// Show part of the canvas (canvas coordinates)
static void show(gui_win_t *w, gfx_rect_t r) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    if (!gfx_rect_clip(&r, gfx_rect(0, 0, p->w, p->h))) return;
    int ox, oy;
    canvas_origin(w, &ox, &oy);
    gfx_rect_t sr = gfx_rect(ox + r.x * p->zoom, oy + r.y * p->zoom, r.w * p->zoom, r.h * p->zoom);
    if (!gfx_rect_clip(&sr, v)) return;
    gfx_surf_t *s = &w->client;
    int z = p->zoom;
    for (int y = sr.y; y < sr.y + sr.h; y++) {
        const uint8_t *src = p->px + (size_t)((y - oy) / z) * p->w;
        uint8_t *dst = s->px + y * s->stride;
        if (z == 1) { memcpy(dst + sr.x, src + (sr.x - ox), (size_t)sr.w); continue; }
        for (int x = sr.x; x < sr.x + sr.w; x++) dst[x] = src[(x - ox) / z];
    }
    gui_dirty(w, sr);
}

static void paint_scrollbars(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    gw_vscroll_paint(&w->client, v.x + v.w, v.y, v.h, p->h * p->zoom, v.h, p->sy * p->zoom);
    gw_hscroll_paint(&w->client, v.x, v.y + v.h, v.w, p->w * p->zoom, v.w, p->sx * p->zoom);
    gfx_fill(&w->client, v.x + v.w, v.y + v.h, GW_SCROLL_W, GW_SCROLL_W, GUI_C_FACE);
    gui_dirty(w, gfx_rect(v.x, v.y, v.w + GW_SCROLL_W, v.h + GW_SCROLL_W));
}

static void paint_view(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    clamp_scroll(w);
    gfx_fill(&w->client, v.x, v.y, v.w, v.h, C_BACK);
    show(w, gfx_rect(0, 0, p->w, p->h));
    paint_scrollbars(w);
}

static gfx_rect_t tool_rect(int i) { return gfx_rect(4 + (i % 2) * (TB + 2), MENU_H + 4 + (i / 2) * (TB + 2), TB, TB); }
static gfx_rect_t size_rect(int i) { return gfx_rect(4, MENU_H + 4 + 4 * (TB + 2) + 6 + i * 20, TOOLS_W - 8, 18); }
static gfx_rect_t fill_rect(int i) { return gfx_rect(4, MENU_H + 4 + 4 * (TB + 2) + 6 + 3 * 20 + 6 + i * 20, TOOLS_W - 8, 18); }

static void paint_tools(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_surf_t *s = &w->client;
    gfx_rect_t a = gfx_rect(0, MENU_H, TOOLS_W, s->h - MENU_H - PAL_H - STATUS_H);
    gfx_fill(s, a.x, a.y, a.w, a.h, GUI_C_FACE);
    for (int i = 0; i < TOOLS; i++) {
        gfx_rect_t r = tool_rect(i);
        bool on = i == p->tool;
        gfx_fill(s, r.x, r.y, r.w, r.h, on ? GUI_C_SELECT : 0xFF);
        gfx_frame(s, r.x, r.y, r.w, r.h, on ? GUI_C_ACCENT : VIDEO_RGB(146, 146, 170));
        gfx_icon(s, r.x + (TB - 16) / 2, r.y + (TB - 16) / 2, tool_icons[i], 16);
    }
    for (int i = 0; i < 3; i++) {                           // brush sizes
        gfx_rect_t r = size_rect(i);
        bool on = i + 1 == p->size;
        gfx_fill(s, r.x, r.y, r.w, r.h, on ? GUI_C_SELECT : 0xFF);
        gfx_frame(s, r.x, r.y, r.w, r.h, on ? GUI_C_ACCENT : VIDEO_RGB(146, 146, 170));
        int t = i * 2 + 1;
        gfx_fill(s, r.x + 6, r.y + r.h / 2 - t / 2, r.w - 12, t, GUI_C_TEXT);
    }
    for (int i = 0; i < 2; i++) {                           // outline / filled shapes
        gfx_rect_t r = fill_rect(i);
        bool on = (i == 1) == p->filled;
        gfx_fill(s, r.x, r.y, r.w, r.h, on ? GUI_C_SELECT : 0xFF);
        gfx_frame(s, r.x, r.y, r.w, r.h, on ? GUI_C_ACCENT : VIDEO_RGB(146, 146, 170));
        if (i) gfx_fill(s, r.x + 12, r.y + 4, r.w - 24, r.h - 8, GUI_C_TEXT);
        else gfx_frame(s, r.x + 12, r.y + 4, r.w - 24, r.h - 8, GUI_C_TEXT);
    }
    gui_dirty(w, a);
}

#define PAL_CW  12
#define PAL_CH  8

static gfx_rect_t pal_area(gui_win_t *w) { return gfx_rect(76, w->client.h - STATUS_H - PAL_H + 4, 32 * PAL_CW, 8 * PAL_CH); }

static void paint_palette(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_surf_t *s = &w->client;
    int y0 = s->h - STATUS_H - PAL_H;
    gfx_fill(s, 0, y0, s->w, PAL_H, GUI_C_FACE);
    gfx_hline(s, 0, y0, s->w, VIDEO_RGB(146, 146, 170));
    // The two colors: second behind, first in front
    gfx_fill(s, 26, y0 + 22, 30, 30, p->c2);
    gfx_frame(s, 26, y0 + 22, 30, 30, GUI_C_TEXT);
    gfx_fill(s, 10, y0 + 8, 30, 30, p->c1);
    gfx_frame(s, 10, y0 + 8, 30, 30, GUI_C_TEXT);
    gfx_frame(s, 9, y0 + 7, 32, 32, 0xFF);
    gfx_rect_t a = pal_area(w);
    for (int i = 0; i < 256; i++) {                         // rows: red; columns: green, then blue
        int x = a.x + (i & 31) * PAL_CW, y = a.y + (i >> 5) * PAL_CH;
        gfx_fill(s, x, y, PAL_CW, PAL_CH, (uint8_t)i);
    }
    gfx_frame(s, a.x - 1, a.y - 1, a.w + 2, a.h + 2, GUI_C_TEXT);
    gui_dirty(w, gfx_rect(0, y0, s->w, PAL_H));
}

static void paint_status(gui_win_t *w) {
    pt_t *p = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    char t[96];
    int k = snprintf(t, sizeof t, "%s   %d x %d   %d%%", tool_names[p->tool], p->w, p->h, p->zoom * 100);
    if (p->mx >= 0) snprintf(t + k, sizeof t - (size_t)k, "   %d, %d", p->mx, p->my);
    gfx_text(&s, 8, (s.h - font_ui.h) / 2, &font_ui, t, GUI_C_TEXT, GFX_NONE, s.w - 16);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void pt_paint(gui_win_t *w) {
    pt_t *p = w->data;
    p->menubar->r = gfx_rect(0, 0, w->client.w, MENU_H);
    gw_form_paint(&p->form);
    paint_tools(w);
    paint_view(w);
    paint_palette(w);
    paint_status(w);
}

static void title_update(gui_win_t *w) {
    pt_t *p = w->data;
    char t[64];
    snprintf(t, sizeof t, "%s%s - Paint", p->modified ? "*" : "", p->path[0] ? strrchr(p->path, '/') + 1 : "Untitled");
    if (strcmp(t, w->title) != 0) gui_window_title(w, t);
}

// ---------------------------------------------------------------------------
// Drawing on the canvas
// ---------------------------------------------------------------------------

static inline void put(pt_t *p, int x, int y, uint8_t c) {
    if ((unsigned)x < (unsigned)p->w && (unsigned)y < (unsigned)p->h) p->px[y * p->w + x] = c;
}

static void dot(pt_t *p, int x, int y, int r, uint8_t c) {      // a round dot of radius r
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r + r) put(p, x + dx, y + dy, c);
}

static int brush_r(pt_t *p) {
    if (p->tool == T_PENCIL) return 0;
    if (p->tool == T_ERASER) return p->size * 3;
    return p->size == 1 ? 1 : p->size == 2 ? 2 : 4;
}

static gfx_rect_t stroke(pt_t *p, int x0, int y0, int x1, int y1, int r, uint8_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    int ax = x0, ay = y0;
    for (;;) {
        dot(p, x0, y0, r, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    int lx = ax < x1 ? ax : x1, ly = ay < y1 ? ay : y1;
    return gfx_rect(lx - r, ly - r, abs(x1 - ax) + 2 * r + 1, abs(y1 - ay) + 2 * r + 1);
}

static gfx_rect_t rect_shape(pt_t *p, int x0, int y0, int x1, int y1, uint8_t c) {
    int a = x0 < x1 ? x0 : x1, b = y0 < y1 ? y0 : y1, w = abs(x1 - x0) + 1, h = abs(y1 - y0) + 1;
    int r = brush_r(p) - 1 < 0 ? 0 : brush_r(p) - 1;      // outline thickness follows the size
    for (int y = b; y < b + h; y++)
        for (int x = a; x < a + w; x++) {
            bool edge = x <= a + r || x >= a + w - 1 - r || y <= b + r || y >= b + h - 1 - r;
            if (p->filled || edge) put(p, x, y, c);
        }
    return gfx_rect(a, b, w, h);
}

static gfx_rect_t ellipse_shape(pt_t *p, int x0, int y0, int x1, int y1, uint8_t c) {
    int a = x0 < x1 ? x0 : x1, b = y0 < y1 ? y0 : y1, w = abs(x1 - x0) + 1, h = abs(y1 - y0) + 1;
    float cx = a + (w - 1) / 2.0f, cy = b + (h - 1) / 2.0f, rx = w / 2.0f, ry = h / 2.0f;
    float t = (float)(brush_r(p) > 0 ? brush_r(p) : 1);
    for (int y = b; y < b + h; y++)
        for (int x = a; x < a + w; x++) {
            float nx = (x - cx) / rx, ny = (y - cy) / ry, d = nx * nx + ny * ny;
            if (d > 1.0f) continue;
            if (!p->filled) {                               // outline: the ring near the edge
                float ix = (x - cx) / (rx - t > 0.5f ? rx - t : 0.5f), iy = (y - cy) / (ry - t > 0.5f ? ry - t : 0.5f);
                if (ix * ix + iy * iy < 1.0f) continue;
            }
            put(p, x, y, c);
        }
    return gfx_rect(a, b, w, h);
}

// Fill the area of one color around (x, y), a row at a time
static gfx_rect_t flood(pt_t *p, int x, int y, uint8_t c) {
    uint8_t from = p->px[y * p->w + x];
    if (from == c) return gfx_rect(0, 0, 0, 0);
    int cap = 8192;
    int32_t *stack = gui_alloc((uint32_t)cap * 4);
    if (!stack) return gfx_rect(0, 0, 0, 0);
    int n = 0;
    stack[n++] = y << 16 | x;
    while (n) {
        int v = stack[--n], sx = v & 0xFFFF, sy = v >> 16;
        uint8_t *row = p->px + sy * p->w;
        if (row[sx] != from) continue;
        int l = sx, r = sx;
        while (l > 0 && row[l - 1] == from) l--;
        while (r < p->w - 1 && row[r + 1] == from) r++;
        memset(row + l, c, (size_t)(r - l + 1));
        for (int dy = -1; dy <= 1; dy += 2) {               // the rows above and below
            int ny = sy + dy;
            if (ny < 0 || ny >= p->h) continue;
            uint8_t *nr = p->px + ny * p->w;
            for (int i = l; i <= r; i++) {
                if (nr[i] == from && (i == l || nr[i - 1] != from) && n < cap) stack[n++] = ny << 16 | i;
            }
        }
    }
    gui_free(stack);
    return gfx_rect(0, 0, p->w, p->h);
}

// ---------------------------------------------------------------------------
// Undo, new, open, save
// ---------------------------------------------------------------------------

static void undo_free(pt_t *p) {
    for (int i = 0; i < UNDO_MAX; i++) { gui_free(p->undo[i]); p->undo[i] = NULL; }
    p->nundo = p->undo_cap = 0;
}

static void undo_setup(pt_t *p) {
    undo_free(p);
    for (int i = 0; i < UNDO_MAX; i++) {                    // as many as there's room for (keeping 400 KB spare)
        if (gui_pool_size() - gui_pool_used() < (uint32_t)(p->w * p->h) + 400 * 1024) break;
        p->undo[i] = gui_alloc((uint32_t)(p->w * p->h));
        if (!p->undo[i]) break;
        p->undo_cap++;
    }
}

static void undo_push(pt_t *p) {
    if (!p->undo_cap) return;
    if (p->nundo == p->undo_cap) {                          // drop the oldest
        uint8_t *first = p->undo[0];
        memmove(&p->undo[0], &p->undo[1], sizeof(p->undo[0]) * (size_t)(p->undo_cap - 1));
        p->undo[p->undo_cap - 1] = first;
        p->nundo--;
    }
    memcpy(p->undo[p->nundo++], p->px, (size_t)(p->w * p->h));
}

static void undo(gui_win_t *w) {
    pt_t *p = w->data;
    if (!p->nundo) return;
    memcpy(p->px, p->undo[--p->nundo], (size_t)(p->w * p->h));
    p->modified = true;
    title_update(w);
    show(w, gfx_rect(0, 0, p->w, p->h));
}

static bool set_canvas(gui_win_t *w, int cw, int ch) {
    pt_t *p = w->data;
    undo_free(p);
    gui_free(p->px);
    p->px = gui_alloc((uint32_t)(cw * ch));
    if (!p->px) {
        p->px = gui_alloc(320 * 240);
        cw = 320;
        ch = 240;
        gui_message("Paint", "Not enough memory for that size.");
    }
    p->w = cw;
    p->h = ch;
    memset(p->px, 0xFF, (size_t)(cw * ch));
    undo_setup(p);
    p->sx = p->sy = 0;
    return p->px != NULL;
}

static void size_done(const char *text, void *ctx) {
    gui_win_t *w = ctx;
    pt_t *p = w->data;
    if (!text) return;
    int cw = 0, ch = 0;
    if (sscanf(text, "%d x %d", &cw, &ch) != 2 && sscanf(text, "%dx%d", &cw, &ch) != 2 && sscanf(text, "%d %d", &cw, &ch) != 2) {
        gui_message("Paint", "Type the size as width x height, such as 320 x 240.");
        return;
    }
    if (cw < 8 || ch < 8 || cw > MAX_W || ch > MAX_H) { gui_message("Paint", "The size can be 8 x 8 up to 1024 x 768."); return; }
    set_canvas(w, cw, ch);
    p->path[0] = '\0';
    p->modified = false;
    title_update(w);
    pt_paint(w);
}

static void new_doc(gui_win_t *w) {
    pt_t *p = w->data;
    char t[32];
    snprintf(t, sizeof t, "%d x %d", p->w, p->h);
    gui_input(w, "New picture", "Size (width x height):", t, size_done, w);
}

static bool progress(int pct, void *ctx) { (void)pct; (void)ctx; return !gui_busy(); }

static void load(gui_win_t *w, const char *path) {
    pt_t *p = w->data;
    gui_pic_t pic;
    const char *e = gui_image_load(path, MAX_W, MAX_H, &pic, progress, w);
    if (e) { gui_message("Paint", e); return; }
    undo_free(p);
    gui_free(p->px);
    p->px = pic.px;
    p->w = pic.w;
    p->h = pic.h;
    undo_setup(p);
    p->sx = p->sy = 0;
    p->modified = false;
    // BMP and PNG are saved; a JPEG gets "Save as" a .bmp of the same name
    strncpy(p->path, path, sizeof p->path - 1);
    if (strcasecmp(gui_path_ext(path), ".bmp") != 0 && strcasecmp(gui_path_ext(path), ".png") != 0) {
        char *dot = strrchr(p->path, '.');
        if (dot && strlen(p->path) + 4 < sizeof p->path) strcpy(dot, ".bmp");
        p->modified = true;
    }
    if (pic.w != pic.src_w) {
        char t[120];
        snprintf(t, sizeof t, "The picture (%d x %d) was shrunk to %d x %d to fit.", pic.src_w, pic.src_h, pic.w, pic.h);
        gui_message("Paint", t);
    }
    title_update(w);
    pt_paint(w);
}

static void after_save(gui_win_t *w);

static bool save_to(gui_win_t *w, const char *path) {
    pt_t *p = w->data;
    static char __uninitialized_psram("gui_paint") fixed[260];
    strncpy(fixed, path, sizeof fixed - 5);
    fixed[sizeof fixed - 5] = '\0';
    const char *x = gui_path_ext(fixed);
    bool png = !strcasecmp(x, ".png");
    if (!png && strcasecmp(x, ".bmp") != 0) strcat(fixed, ".bmp");          // anything else: a .bmp
    const char *e = png ? gui_png_save(fixed, p->px, p->w, p->h) : gui_bmp_save(fixed, p->px, p->w, p->h);
    if (e) { gui_message("Paint", e); return false; }
    strncpy(p->path, fixed, sizeof p->path - 1);
    p->modified = false;
    title_update(w);
    return true;
}

static void saveas_done(const char *path, void *ctx) {
    gui_win_t *w = ctx;
    if (path && save_to(w, path)) after_save(w);
    else ((pt_t *)w->data)->pending = -1;
}

static void save_as(gui_win_t *w) {
    pt_t *p = w->data;
    char folder[256] = "", name[64] = "Untitled.bmp";
    if (p->path[0]) { strcpy(folder, p->path); gui_path_up(folder); strncpy(name, strrchr(p->path, '/') + 1, sizeof name - 1); }
    gui_file_dialog_hint("Saves .bmp or .png (by the name's ending)");
    gui_file_dialog(w, true, folder[0] ? folder : NULL, name, "*.bmp;*.png", saveas_done, w);
}

static void save(gui_win_t *w) {
    pt_t *p = w->data;
    FILINFO fi;
    // A file opened from PNG/JPEG: ask where (it would make a new .bmp)
    if (!p->path[0] || f_stat(p->path, &fi) != FR_OK) { save_as(w); return; }
    if (save_to(w, p->path)) after_save(w);
}

static void open_done(const char *path, void *ctx) { if (path) load(ctx, path); }

static void open_doc(gui_win_t *w) {
    pt_t *p = w->data;
    char folder[256] = "";
    if (p->path[0]) { strcpy(folder, p->path); gui_path_up(folder); }
    gui_file_dialog(w, false, folder[0] ? folder : NULL, NULL, "*.bmp;*.png;*.jpg;*.jpeg;*.gif", open_done, w);
}

static void after_save(gui_win_t *w) {
    pt_t *p = w->data;
    int what = p->pending;
    p->pending = -1;
    if (what == 0) gui_window_close(w);
    else if (what == 1) new_doc(w);
    else if (what == 2) open_doc(w);
}

static void ask_answer(int b, void *ctx) {
    gui_win_t *w = ctx;
    pt_t *p = w->data;
    if (b == 0) save(w);
    else if (b == 1) { p->modified = false; after_save(w); }
    else p->pending = -1;
}

static void guard(gui_win_t *w, int what) {
    pt_t *p = w->data;
    p->pending = what;
    if (!p->modified) { after_save(w); return; }
    char q[160];
    snprintf(q, sizeof q, "Save the changes to %s?", p->path[0] ? strrchr(p->path, '/') + 1 : "Untitled");
    static const char *const b[] = { "Save", "Don't save", "Cancel" };
    gui_ask(w, "Paint", q, b, 3, ask_answer, w);
}

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------

static const char *const menus[] = { "File", "Edit", "View" };
static const char *const file_items[] = { "New...\tCtrl+N", "Open...\tCtrl+O", "Save\tCtrl+S", "Save as...", "-", "Close\tAlt+F4" };
static const char *const edit_items[] = { "Undo\tCtrl+Z", "-", "Clear to the second color" };
static const char *const view_items[] = { "Zoom 100%\t1", "Zoom 200%\t2", "Zoom 400%\t4", "Zoom 800%\t8" };

static void set_zoom(gui_win_t *w, int z) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    int cx = p->sx + v.w / p->zoom / 2, cy = p->sy + v.h / p->zoom / 2;   // keep the middle where it is
    p->zoom = z;
    p->sx = cx - v.w / z / 2;
    p->sy = cy - v.h / z / 2;
    paint_view(w);
    paint_status(w);
}

static void menu_chosen(int i, void *ctx) {
    gui_win_t *w = menu_win;
    if (!w) return;
    pt_t *p = w->data;
    int which = (int)(intptr_t)ctx;
    p->menubar->menu_open = -1;
    gw_redraw(p->menubar);
    if (i < 0) return;
    if (which == 0) {
        switch (i) {
            case 0: guard(w, 1); break;
            case 1: guard(w, 2); break;
            case 2: p->pending = -1; save(w); break;
            case 3: p->pending = -1; save_as(w); break;
            case 5: guard(w, 0); break;
        }
    } else if (which == 1) {
        if (i == 0) undo(w);
        if (i == 2) { undo_push(p); memset(p->px, p->c2, (size_t)(p->w * p->h)); p->modified = true; title_update(w); show(w, gfx_rect(0, 0, p->w, p->h)); }
    } else {
        set_zoom(w, 1 << i);
    }
}

static void open_menu(gw_t *g, int menu, int sx, int sy) {
    menu_win = g->form->win;
    if (menu == 0) gui_menu(menu_win, sx, sy, file_items, 6, menu_chosen, (void *)0);
    else if (menu == 1) gui_menu(menu_win, sx, sy, edit_items, 3, menu_chosen, (void *)1);
    else gui_menu(menu_win, sx, sy, view_items, 4, menu_chosen, (void *)2);
}

// ---------------------------------------------------------------------------
// Mouse and keys
// ---------------------------------------------------------------------------

static void set_tool(gui_win_t *w, int t) {
    pt_t *p = w->data;
    p->tool = t;
    paint_tools(w);
    paint_status(w);
}

static void restore(pt_t *p, gfx_rect_t r) {                // put back what a shape being dragged covered
    if (!p->nundo || !gfx_rect_clip(&r, gfx_rect(0, 0, p->w, p->h))) return;
    const uint8_t *u = p->undo[p->nundo - 1];
    for (int y = r.y; y < r.y + r.h; y++) memcpy(p->px + y * p->w + r.x, u + y * p->w + r.x, (size_t)r.w);
}

static void drag_to(gui_win_t *w, int cx, int cy) {
    pt_t *p = w->data;
    gfx_rect_t r = { 0, 0, 0, 0 };
    switch (p->tool) {
        case T_PENCIL: case T_BRUSH: case T_ERASER:
            r = stroke(p, p->lx, p->ly, cx, cy, brush_r(p), p->tool == T_ERASER ? p->c2 : p->down_color);
            break;
        case T_LINE: case T_RECT: case T_ELLIPSE: {
            gfx_rect_t old = p->shape;
            restore(p, old);
            if (p->tool == T_LINE) r = stroke(p, p->x0, p->y0, cx, cy, brush_r(p) - 1 < 0 ? 0 : brush_r(p) - 1, p->down_color);
            else if (p->tool == T_RECT) r = rect_shape(p, p->x0, p->y0, cx, cy, p->down_color);
            else r = ellipse_shape(p, p->x0, p->y0, cx, cy, p->down_color);
            p->shape = r;
            show(w, old);
            break;
        }
        default: return;
    }
    p->lx = cx;
    p->ly = cy;
    show(w, r);
}

static bool canvas_event(gui_win_t *w, const gui_event_t *e) {
    pt_t *p = w->data;
    int cx, cy;
    bool in = to_canvas(w, e->x, e->y, &cx, &cy);
    if (e->type == GUI_EV_MOUSE_DOWN) {
        if (!in && p->tool != T_LINE && p->tool != T_RECT && p->tool != T_ELLIPSE) return true;
        if (!in) return true;
        uint8_t color = e->button == SHRED_MOUSE_RIGHT ? p->c2 : p->c1;
        if (p->tool == T_PICKER) {
            if (e->button == SHRED_MOUSE_RIGHT) p->c2 = p->px[cy * p->w + cx]; else p->c1 = p->px[cy * p->w + cx];
            paint_palette(w);
            return true;
        }
        undo_push(p);
        p->modified = true;
        title_update(w);
        if (p->tool == T_FILL) { show(w, flood(p, cx, cy, color)); return true; }
        p->down = true;
        p->down_color = color;
        p->x0 = p->lx = cx;
        p->y0 = p->ly = cy;
        p->shape = gfx_rect(0, 0, 0, 0);
        drag_to(w, cx, cy);
        return true;
    }
    if (e->type == GUI_EV_MOUSE_MOVE) {
        if (in != (p->mx >= 0) || cx != p->mx || cy != p->my) {
            p->mx = in ? cx : -1;
            p->my = cy;
            paint_status(w);
        }
        if (p->down) {
            if (cx < -1000) cx = -1000;                     // (keeps a stroke off the edge sane)
            drag_to(w, cx, cy);
        }
        return true;
    }
    if (e->type == GUI_EV_MOUSE_UP) p->down = false;
    return true;
}

static bool pt_key(gui_win_t *w, uint8_t key, uint8_t mods) {
    pt_t *p = w->data;
    bool ctrl = mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
    if (ctrl) {
        switch (key) {
            case HID_KEY_Z: undo(w); return true;
            case HID_KEY_S: p->pending = -1; save(w); return true;
            case HID_KEY_O: guard(w, 2); return true;
            case HID_KEY_N: guard(w, 1); return true;
        }
        return false;
    }
    switch (key) {
        case HID_KEY_P: set_tool(w, T_PENCIL); return true;
        case HID_KEY_B: set_tool(w, T_BRUSH); return true;
        case HID_KEY_L: set_tool(w, T_LINE); return true;
        case HID_KEY_R: set_tool(w, T_RECT); return true;
        case HID_KEY_E: set_tool(w, T_ELLIPSE); return true;
        case HID_KEY_F: set_tool(w, T_FILL); return true;
        case HID_KEY_X: set_tool(w, T_ERASER); return true;
        case HID_KEY_I: set_tool(w, T_PICKER); return true;
        case HID_KEY_1: set_zoom(w, 1); return true;
        case HID_KEY_2: set_zoom(w, 2); return true;
        case HID_KEY_4: set_zoom(w, 4); return true;
        case HID_KEY_8: set_zoom(w, 8); return true;
        case HID_KEY_ARROW_LEFT:  p->sx -= 16; paint_view(w); return true;
        case HID_KEY_ARROW_RIGHT: p->sx += 16; paint_view(w); return true;
        case HID_KEY_ARROW_UP:    p->sy -= 16; paint_view(w); return true;
        case HID_KEY_ARROW_DOWN:  p->sy += 16; paint_view(w); return true;
    }
    return false;
}

static bool pt_event(gui_win_t *w, const gui_event_t *e) {
    pt_t *p = w->data;
    gfx_rect_t v = view_rect(w);
    switch (e->type) {
        case GUI_EV_KEY:
            if (gw_menubar_key(&p->form, e->key, e->mods)) return true;     // Alt+F, Alt+E, Alt+V
            return pt_key(w, e->key, e->mods);
        case GUI_EV_CLOSE:
            if (p->modified) { guard(w, 0); return true; }
            return false;
        case GUI_EV_RESIZE:
            return true;
        case GUI_EV_WHEEL: {
            bool shift = keyboard_modifiers() & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
            if (shift) p->sx -= e->wheel * 16; else p->sy -= e->wheel * 16;
            paint_view(w);
            return true;
        }
        case GUI_EV_MOUSE_DOWN: {
            if (e->y < MENU_H) return gw_form_event(&p->form, e);
            for (int i = 0; i < TOOLS; i++) if (gfx_rect_has(tool_rect(i), e->x, e->y)) { set_tool(w, i); return true; }
            for (int i = 0; i < 3; i++) if (gfx_rect_has(size_rect(i), e->x, e->y)) { p->size = i + 1; paint_tools(w); return true; }
            for (int i = 0; i < 2; i++) if (gfx_rect_has(fill_rect(i), e->x, e->y)) { p->filled = i == 1; paint_tools(w); return true; }
            gfx_rect_t pa = pal_area(w);
            if (gfx_rect_has(pa, e->x, e->y)) {
                uint8_t c = (uint8_t)(((e->y - pa.y) / PAL_CH) * 32 + (e->x - pa.x) / PAL_CW);
                if (e->button == SHRED_MOUSE_RIGHT) p->c2 = c; else p->c1 = c;
                paint_palette(w);
                return true;
            }
            int off = 0;
            if (e->x >= v.x + v.w && e->y >= v.y && e->y < v.y + v.h) {         // scroll bars
                int h = gw_vscroll_hit(e->y - v.y, v.h, p->h * p->zoom, v.h, p->sy * p->zoom, &off);
                if (h == 0) p->vthumb = off;
                else { p->sy += (h == -1 ? -8 : h == 1 ? 8 : h == -2 ? -v.h / p->zoom : v.h / p->zoom); paint_view(w); }
                return true;
            }
            if (e->y >= v.y + v.h && e->y < v.y + v.h + GW_SCROLL_W && e->x >= v.x && e->x < v.x + v.w) {
                int h = gw_hscroll_hit(e->x - v.x, v.w, p->w * p->zoom, v.w, p->sx * p->zoom, &off);
                if (h == 0) p->hthumb = off;
                else { p->sx += (h == -1 ? -8 : h == 1 ? 8 : h == -2 ? -v.w / p->zoom : v.w / p->zoom); paint_view(w); }
                return true;
            }
            if (gfx_rect_has(v, e->x, e->y)) return canvas_event(w, e);
            return true;
        }
        case GUI_EV_MOUSE_MOVE:
            if (p->vthumb >= 0) {
                p->sy = gw_vscroll_drag(e->y - v.y, v.h, p->h * p->zoom, v.h, p->vthumb) / p->zoom;
                paint_view(w);
                return true;
            }
            if (p->hthumb >= 0) {
                p->sx = gw_hscroll_drag(e->x - v.x, v.w, p->w * p->zoom, v.w, p->hthumb) / p->zoom;
                paint_view(w);
                return true;
            }
            if (p->down || gfx_rect_has(v, e->x, e->y)) return canvas_event(w, e);
            if (p->mx >= 0) { p->mx = -1; paint_status(w); }
            return gw_form_event(&p->form, e);
        case GUI_EV_MOUSE_UP:
            p->vthumb = p->hthumb = -1;
            if (p->down) return canvas_event(w, e);
            return gw_form_event(&p->form, e);
    }
    return false;
}

static void pt_destroy(gui_win_t *w) {
    pt_t *p = w->data;
    if (menu_win == w) menu_win = NULL;
    undo_free(p);
    gui_free(p->px);
    for (int i = 0; i < p->form.n; i++) gui_free(p->form.g[i]);
    gui_free(p);
}

void gui_paint_open(const char *path) {
    gui_win_t *w = gui_window_new("Untitled - Paint", icon_paint16, PW_W, PW_H, GUI_WIN_NORMAL);
    if (!w) return;
    pt_t *p = gui_alloc(sizeof *p);
    if (!p) { gui_window_close(w); return; }
    memset(p, 0, sizeof *p);
    w->data = p;
    w->min_w = 480;
    w->min_h = 300;
    p->zoom = 1;
    p->size = 2;
    p->c1 = 0x00;
    p->c2 = 0xFF;
    p->vthumb = p->hthumb = -1;
    p->pending = -1;
    p->mx = -1;
    gw_form_init(&p->form, w);
    p->menubar = gw_add(&p->form, GW_MENUBAR, 0, 0, PW_W, MENU_H, NULL);
    if (!p->menubar || !set_canvas(w, 320, 240)) { gui_window_close(w); return; }
    p->menubar->menus = menus;
    p->menubar->nmenus = 3;
    p->menubar->on_menubar = open_menu;
    p->form.focus = NULL;
    w->paint = pt_paint;
    w->event = pt_event;
    w->destroy = pt_destroy;
    pt_paint(w);
    if (path) load(w, path);
    gui_window_repaint(w);
}
