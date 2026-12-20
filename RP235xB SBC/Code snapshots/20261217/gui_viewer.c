// shredx Image viewer: PNG, JPEG and BMP pictures, shrunk to fit the window
// (or at their real size, dragged around with the mouse), and the others in
// the same folder with Previous / Next.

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

#define VW_W        520
#define VW_H        400
#define TOOL_H      30
#define STATUS_H    20
#define REAL_MAX    (1200 * 1024)   // real size: pictures up to this many pixels (else as big as fits in it)
#define C_BACK      VIDEO_RGB(36, 36, 85)
#define PATTERN     "*.png;*.jpg;*.jpeg;*.bmp;*.gif"

typedef struct {
    gw_form_t form;
    gw_t *open, *prev, *next, *zoom, *edit;
    char path[256];
    gui_pic_t pic;
    bool real;                      // real size (else fit the window)
    int ox, oy;                     // real size: the picture's top-left in the view
    bool dragging;
    int drag_x, drag_y;
    char status[120];
    char err[96];
    uint32_t ms;
} vw_t;

static gfx_rect_t view_rect(gui_win_t *w) { return gfx_rect(0, TOOL_H, w->client.w, w->client.h - TOOL_H - STATUS_H); }

static void paint_status(gui_win_t *w) {
    vw_t *v = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    gfx_text(&s, 8, (s.h - font_ui.h) / 2, &font_ui, v->status, GUI_C_TEXT, GFX_NONE, s.w - 16);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void paint_view(gui_win_t *w) {
    vw_t *v = w->data;
    gfx_rect_t vr = view_rect(w);
    gfx_surf_t s = gfx_sub(&w->client, vr.x, vr.y, vr.w, vr.h);
    gfx_fill(&s, 0, 0, s.w, s.h, C_BACK);
    if (v->pic.px) {
        gfx_surf_t p = { v->pic.px, v->pic.w, v->pic.h, v->pic.w };
        int x = v->real ? v->ox : (s.w - p.w) / 2, y = v->real ? v->oy : (s.h - p.h) / 2;
        if (v->real && p.w <= s.w) x = (s.w - p.w) / 2;
        if (v->real && p.h <= s.h) y = (s.h - p.h) / 2;
        gfx_blit(&s, x, y, &p, 0, 0, p.w, p.h);
    } else {
        const char *t = v->err[0] ? v->err : "Open a picture (PNG, JPEG or BMP)";
        int tw = gfx_text_width(&font_ui, t);
        gfx_text(&s, (s.w - tw) / 2, (s.h - font_ui.h) / 2, &font_ui, t, 0xFF, GFX_NONE, s.w - 16);
    }
    gui_dirty(w, vr);
}

static void vw_paint(gui_win_t *w) {
    vw_t *v = w->data;
    int x = 6;
    gw_t *b[] = { v->open, v->prev, v->next, v->zoom, v->edit };
    for (int i = 0; i < 5; i++) {
        int bw = gfx_text_width(&font_ui, b[i]->text) + 20 + 12;
        b[i]->r = gfx_rect(x, 3, bw, TOOL_H - 6);
        x += bw + 2;
    }
    gfx_fill(&w->client, 0, 0, w->client.w, TOOL_H, GUI_C_FACE);
    gw_form_paint(&v->form);
    paint_view(w);
    paint_status(w);
}

static bool progress(int pct, void *ctx) {
    gui_win_t *w = ctx;
    vw_t *v = w->data;
    snprintf(v->status, sizeof v->status, "Opening... %d%%   (Esc cancels)", pct);
    paint_status(w);
    return !gui_busy();                                     // Esc cancels
}

static void clamp_pan(gui_win_t *w) {
    vw_t *v = w->data;
    gfx_rect_t vr = view_rect(w);
    if (v->ox > 0) v->ox = 0;
    if (v->oy > 0) v->oy = 0;
    if (v->ox < vr.w - v->pic.w) v->ox = vr.w - v->pic.w;
    if (v->oy < vr.h - v->pic.h) v->oy = vr.h - v->pic.h;
}

// Decode the picture again for the window's size (or real size)
static void decode(gui_win_t *w) {
    vw_t *v = w->data;
    gui_pic_free(&v->pic);
    v->err[0] = '\0';
    if (!v->path[0]) { strcpy(v->status, ""); vw_paint(w); return; }
    gfx_rect_t vr = view_rect(w);
    int mw = vr.w, mh = vr.h;
    if (v->real) {                                          // real size, if that isn't too big
        mw = 8192;
        mh = 8192;
    }
    absolute_time_t t0 = get_absolute_time();
    const char *e;
    if (v->real) {
        // First find the size (a fit to a tiny box is quick for JPEG; PNG and BMP
        // have it in the header, so try the full size and fall back)
        e = gui_image_load(v->path, mw, mh, &v->pic, progress, w);
        if (e && (strstr(e, "memory") || strstr(e, "wide"))) e = gui_image_load(v->path, 1280, 960, &v->pic, progress, w);
        if (!e && (uint32_t)v->pic.w * (uint32_t)v->pic.h > REAL_MAX) {
            gui_pic_free(&v->pic);
            e = gui_image_load(v->path, 1280, 960, &v->pic, progress, w);
        }
    } else {
        e = gui_image_load(v->path, mw, mh, &v->pic, progress, w);
    }
    v->ms = (uint32_t)(absolute_time_diff_us(t0, get_absolute_time()) / 1000);
    char shown[260];
    gui_path_show(shown, sizeof shown, v->path);
    const char *name = strrchr(v->path, '/') + 1;
    char title[64];
    snprintf(title, sizeof title, "%s - Image viewer", name);
    gui_window_title(w, title);
    if (e) {
        strncpy(v->err, e, sizeof v->err - 1);
        snprintf(v->status, sizeof v->status, "%s", name);
    } else {
        int pct = (int)((int64_t)v->pic.w * 100 / v->pic.src_w);
        snprintf(v->status, sizeof v->status, "%s   %d x %d %s   shown at %d%%   (%lu.%lu s)", name, v->pic.src_w, v->pic.src_h,
                 v->pic.kind, pct, (unsigned long)(v->ms / 1000), (unsigned long)(v->ms % 1000 / 100));
        v->ox = (vr.w - v->pic.w) / 2;
        v->oy = (vr.h - v->pic.h) / 2;
        clamp_pan(w);
    }
    gw_set_text(v->zoom, v->real ? "Fit" : "Real size");
    vw_paint(w);
}

static void show_path(gui_win_t *w, const char *path) {
    vw_t *v = w->data;
    strncpy(v->path, path, sizeof v->path - 1);
    decode(w);
}

// The previous / next picture in the folder (by name)
static void step(gui_win_t *w, int by) {
    vw_t *v = w->data;
    if (!v->path[0]) return;
    char folder[256];
    strcpy(folder, v->path);
    gui_path_up(folder);
    gui_dir_t d = { 0 };
    if (!gui_dir_load(&d, folder, PATTERN, GUI_SORT_NAME, false)) return;
    const char *name = strrchr(v->path, '/') + 1;
    int cur = -1, files = 0;
    for (int i = 0; i < d.n; i++) if (!(d.e[i].attr & AM_DIR)) { files++; if (!strcasecmp(gui_dir_name(&d, i), name)) cur = i; }
    if (files) {
        int i = cur < 0 ? 0 : cur;
        for (int k = 0; k < d.n; k++) {
            i = (i + by + d.n) % d.n;
            if (!(d.e[i].attr & AM_DIR)) break;
        }
        char p[256];
        if (gui_path_join(p, sizeof p, folder, gui_dir_name(&d, i))) { gui_dir_free(&d); show_path(w, p); return; }
    }
    gui_dir_free(&d);
}

static void open_done(const char *path, void *ctx) { if (path) show_path(ctx, path); }

static void b_open(gw_t *g) {
    gui_win_t *w = g->form->win;
    vw_t *v = w->data;
    char folder[256] = "";
    if (v->path[0]) { strcpy(folder, v->path); gui_path_up(folder); }
    gui_file_dialog(w, false, folder[0] ? folder : NULL, NULL, PATTERN, open_done, w);
}
static void b_prev(gw_t *g) { step(g->form->win, -1); }
static void b_next(gw_t *g) { step(g->form->win, 1); }
static void b_zoom(gw_t *g) {
    vw_t *v = g->form->win->data;
    v->real = !v->real;
    decode(g->form->win);
}
static void b_edit(gw_t *g) {
    vw_t *v = g->form->win->data;
    if (v->path[0]) gui_paint_open(v->path);
}

static bool vw_event(gui_win_t *w, const gui_event_t *e) {
    vw_t *v = w->data;
    gfx_rect_t vr = view_rect(w);
    switch (e->type) {
        case GUI_EV_RESIZE:
            if (v->path[0] && !v->real) decode(w);
            else if (v->pic.px) clamp_pan(w);
            return true;
        case GUI_EV_KEY:
            switch (e->key) {
                case HID_KEY_ARROW_LEFT: case HID_KEY_PAGE_UP: case HID_KEY_BACKSPACE: step(w, -1); return true;
                case HID_KEY_ARROW_RIGHT: case HID_KEY_PAGE_DOWN: case HID_KEY_SPACE: step(w, 1); return true;
                case HID_KEY_Z: case HID_KEY_ENTER: b_zoom(v->zoom); return true;
            }
            if ((e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL)) && e->key == HID_KEY_O) { b_open(v->open); return true; }
            return gw_form_event(&v->form, e);
        case GUI_EV_MOUSE_DOWN:
            if (gfx_rect_has(vr, e->x, e->y)) {
                if (e->dbl) { b_zoom(v->zoom); return true; }
                if (v->real && v->pic.px) { v->dragging = true; v->drag_x = e->x - v->ox; v->drag_y = e->y - v->oy; }
                return true;
            }
            return gw_form_event(&v->form, e);
        case GUI_EV_MOUSE_MOVE:
            if (v->dragging) {
                v->ox = e->x - v->drag_x;
                v->oy = e->y - v->drag_y;
                clamp_pan(w);
                paint_view(w);
                return true;
            }
            return gw_form_event(&v->form, e);
        case GUI_EV_MOUSE_UP:
            v->dragging = false;
            return gw_form_event(&v->form, e);
        case GUI_EV_WHEEL:
            if (v->real && v->pic.px) { v->oy += e->wheel * 40; clamp_pan(w); paint_view(w); }
            else step(w, e->wheel > 0 ? -1 : 1);
            return true;
    }
    return gw_form_event(&v->form, e);
}

static void vw_destroy(gui_win_t *w) {
    vw_t *v = w->data;
    gui_pic_free(&v->pic);
    for (int i = 0; i < v->form.n; i++) gui_free(v->form.g[i]);
    gui_free(v);
}

void gui_viewer_open(const char *path) {
    gui_win_t *w = gui_window_new("Image viewer", icon_image16, VW_W, VW_H, GUI_WIN_NORMAL);
    if (!w) return;
    vw_t *v = gui_alloc(sizeof *v);
    if (!v) { gui_window_close(w); return; }
    memset(v, 0, sizeof *v);
    w->data = v;
    w->min_w = 300;
    w->min_h = 200;
    gw_form_init(&v->form, w);
    const char *names[5] = { "Open", "Previous", "Next", "Real size", "Edit in Paint" };
    const uint8_t *icons[5] = { icon_folder16, icon_prev16, icon_next16, icon_zoom16, icon_paint16 };
    void (*fns[5])(gw_t *) = { b_open, b_prev, b_next, b_zoom, b_edit };
    gw_t **slots[5] = { &v->open, &v->prev, &v->next, &v->zoom, &v->edit };
    for (int i = 0; i < 5; i++) {
        *slots[i] = gw_add(&v->form, GW_BUTTON, 0, 0, 10, 10, names[i]);
        if (!*slots[i]) { gui_window_close(w); return; }
        (*slots[i])->flat = true;
        (*slots[i])->icon16 = icons[i];
        (*slots[i])->on_click = fns[i];
    }
    v->form.focus = NULL;
    w->paint = vw_paint;
    w->event = vw_event;
    w->destroy = vw_destroy;
    vw_paint(w);
    if (path) show_path(w, path);
    gui_window_repaint(w);
}
