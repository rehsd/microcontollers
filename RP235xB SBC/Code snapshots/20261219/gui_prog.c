// shredx windows for programs from the SD card (program interface version 8):
// the win_*, draw_* and clip_* entries of shred_api_t (shredos.h).
//
// Programs take turns (app.c): while one waits in win_event() the others,
// shredx and the rest of shred OS run. Each program window has a slot here,
// with the program it belongs to; its events queue up for that program until
// it reads them.

#include <string.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "gui_prog.h"
#include "keyboard.h"
#include "cpuload.h"
#include "app.h"

#define PW_MAX      16              // program windows open at once (all programs)
#define PQ_SIZE     64              // events waiting, for each program

typedef struct {
    gui_win_t *w;                   // NULL: free
    bool       closed;              // shredx stopped: the window is gone
    int8_t     owner;               // the program's number (app.c)
} pw_t;

static pw_t pw[PW_MAX];
typedef struct { shred_wevent_t ev[PQ_SIZE]; int head, tail; uint32_t generation; } queue_t;
static queue_t __uninitialized_psram("gui_prog") q[APP_TASKS];     // each program's events (PSRAM: internal RAM is scarce)
static void (*idle)(void);

extern const uint8_t icon_app16[];

void gui_prog_set_idle(void (*fn)(void)) { idle = fn; }

static void push(int t, const shred_wevent_t *e) {
    if (t < 0 || t >= APP_TASKS) return;
    queue_t *Q = &q[t];
    // A mouse move straight after another one (same window, same buttons held)
    // replaces it: a USB mouse reports 125+ times a second, and a program that
    // redraws for each move would fall further and further behind the pointer
    if (e->type == SHRED_WEV_MOUSE_MOVE && Q->head != Q->tail) {
        shred_wevent_t *last = &Q->ev[(Q->head + PQ_SIZE - 1) % PQ_SIZE];
        if (last->type == SHRED_WEV_MOUSE_MOVE && last->win == e->win && last->buttons == e->buttons && last->mods == e->mods) {
            *last = *e;
            return;
        }
    }
    int next = (Q->head + 1) % PQ_SIZE;
    if (next == Q->tail) {                                  // full: a mouse move can go
        if (e->type == SHRED_WEV_MOUSE_MOVE) return;
        Q->tail = (Q->tail + 1) % PQ_SIZE;
    }
    Q->ev[Q->head] = *e;
    Q->head = next;
}

static int slot_of(gui_win_t *w) {
    for (int i = 0; i < PW_MAX; i++) if (pw[i].w == w && !pw[i].closed) return i;
    return -1;
}

// A window of the program running now
static gui_win_t *win_of(int win) {
    if (win < 0 || win >= PW_MAX || pw[win].closed || !pw[win].w || pw[win].owner != app_current()) return NULL;
    return pw[win].w;
}

static bool pw_event(gui_win_t *w, const gui_event_t *e) {
    int i = slot_of(w);
    if (i < 0) return false;
    shred_wevent_t ev = { .win = (int16_t)i, .x = (int16_t)e->x, .y = (int16_t)e->y,
                          .button = e->button, .buttons = e->buttons, .dbl = e->dbl };
    switch (e->type) {
        case GUI_EV_MOUSE_DOWN: ev.type = SHRED_WEV_MOUSE_DOWN; break;
        case GUI_EV_MOUSE_UP:   ev.type = SHRED_WEV_MOUSE_UP; break;
        case GUI_EV_MOUSE_MOVE: ev.type = SHRED_WEV_MOUSE_MOVE; break;
        case GUI_EV_WHEEL:      ev.type = SHRED_WEV_WHEEL; ev.wheel = (int8_t)e->wheel; break;
        case GUI_EV_KEY:
            ev.type = SHRED_WEV_KEY;
            ev.key = e->key;
            ev.mods = e->mods;
            ev.ch = gui_key_char(e->key, e->mods);
            break;
        case GUI_EV_FOCUS:      ev.type = SHRED_WEV_FOCUS; break;
        case GUI_EV_BLUR:       ev.type = SHRED_WEV_BLUR; break;
        case GUI_EV_CLOSE:      ev.type = SHRED_WEV_CLOSE; push(pw[i].owner, &ev); return true;     // the program closes it
        case GUI_EV_RESIZE:
            ev.type = SHRED_WEV_RESIZE;
            ev.x = (int16_t)w->client.w;
            ev.y = (int16_t)w->client.h;
            break;
        default: return false;
    }
    push(pw[i].owner, &ev);
    return true;
}

static void pw_destroy(gui_win_t *w) {
    int i = slot_of(w);
    if (i < 0) return;
    pw[i].closed = true;                                    // shredx closed it (stopping): tell the program
    shred_wevent_t ev = { .type = SHRED_WEV_CLOSE, .win = (int16_t)i };
    push(pw[i].owner, &ev);
}

// ---------------------------------------------------------------------------
// The API
// ---------------------------------------------------------------------------

bool gui_prog_owns(const gui_win_t *w) { return w && w->event == pw_event; }

bool gprog_gui_running(void) { return gui_running(); }

int gprog_win_open(const char *title, int width, int height, uint32_t flags) {
    int t = app_current();
    if (!gui_running() || t < 0) return -1;
    int i = 0;
    while (i < PW_MAX && pw[i].w) i++;
    if (i == PW_MAX) return -1;
    if (width < 40) width = 40;
    if (height < 20) height = 20;
    const uint8_t *own = gui_program_icon(app_task_path(t), 16);        // (its NAME.icn, if it has one)
    gui_win_t *w = gui_window_new(title ? title : "", own ? own : icon_app16, width, height, (uint8_t)(flags & 0x07));
    if (!w) return -1;
    w->event = pw_event;
    w->destroy = pw_destroy;
    w->min_w = 80;
    w->min_h = 20;
    pw[i].w = w;
    pw[i].closed = false;
    pw[i].owner = (int8_t)t;
    return i;
}

void gprog_win_close(int win) {
    if (win < 0 || win >= PW_MAX || !pw[win].w || pw[win].owner != app_current()) return;
    gui_win_t *w = pw[win].w;
    bool closed = pw[win].closed;
    pw[win].w = NULL;
    pw[win].closed = false;
    if (!closed) { w->destroy = NULL; gui_window_close(w); }
}

void gprog_win_title(int win, const char *title) {
    gui_win_t *w = win_of(win);
    if (w && title) gui_window_title(w, title);
}

void gprog_win_icon(int win, const uint8_t *icon16) {
    gui_win_t *w = win_of(win);
    if (!w) return;
    const uint8_t *own = icon16 ? NULL : gui_program_icon(app_task_path(app_current()), 16);
    w->icon16 = icon16 ? icon16 : own ? own : icon_app16;
    gui_window_title(w, w->title);                          // repaints the frame and the taskbar
}

bool gprog_win_surface(int win, shred_gfx_t *s) {
    gui_win_t *w = win_of(win);
    if (!w || !s) return false;
    s->pixels = w->client.px;
    s->width = (uint16_t)w->client.w;
    s->height = (uint16_t)w->client.h;
    s->stride = (uint16_t)w->client.stride;
    s->format = SHRED_GFX_RGB332;
    return true;
}

void gprog_win_update(int win, int x, int y, int width, int height) {
    gui_win_t *w = win_of(win);
    if (!w) return;
    if (width <= 0 || height <= 0) { x = y = 0; width = w->client.w; height = w->client.h; }
    gui_dirty(w, gfx_rect(x, y, width, height));
}

bool gprog_win_event(shred_wevent_t *ev, int timeout_ms) {
    int t = app_current();
    if (t < 0) { memset(ev, 0, sizeof *ev); return false; }
    queue_t *Q = &q[t];
    absolute_time_t until = make_timeout_time_ms(timeout_ms < 0 ? 0 : (uint32_t)timeout_ms);
    for (;;) {
        if (Q->tail != Q->head) {
            *ev = Q->ev[Q->tail];
            Q->tail = (Q->tail + 1) % PQ_SIZE;
            return true;
        }
        if (timeout_ms == 0 || (timeout_ms > 0 && time_reached(until))) {
            memset(ev, 0, sizeof *ev);
            return false;
        }
        app_wait(false);                                    // the other programs, shredx, the network, music...
    }
}

void gprog_win_resize(int win, int width, int height) {
    gui_win_t *w = win_of(win);
    if (w && width > 0 && height > 0) gui_window_resize(w, width, height);
}

typedef struct { uint32_t gen; int16_t win; int8_t task; } menu_ctx_t;
static menu_ctx_t menu_ctx[APP_TASKS];

static void menu_chosen(int item, void *ctx) {
    menu_ctx_t *m = ctx;
    if (m->task < 0 || m->task >= APP_TASKS || m->gen != q[m->task].generation) return;     // that program has ended
    shred_wevent_t ev = { .type = SHRED_WEV_MENU, .win = m->win, .item = (int16_t)item };
    push(m->task, &ev);
}

void gprog_win_menu(int win, int x, int y, const char *const items[], int n) {
    gui_win_t *w = win_of(win);
    int t = app_current();
    if (!w || !items || n <= 0 || t < 0) return;
    int sx, sy;
    gui_client_to_screen(w, x, y, &sx, &sy);
    menu_ctx[t].gen = q[t].generation;
    menu_ctx[t].win = (int16_t)win;
    menu_ctx[t].task = (int8_t)t;
    gui_menu(w, sx, sy, items, n, menu_chosen, &menu_ctx[t]);
}

void gprog_win_message(int win, const char *title, const char *text) {
    (void)win;
    if (gui_running()) gui_message(title ? title : "", text ? text : "");
}

static const gfx_font_t *font_of(int f) {
    static const gfx_font_t *const fonts[] = {
        &font_ui, &font_ui_bold, &font_term,
        &font_ui14, &font_ui14_bold, &font_mono14,
        &font_ui17, &font_ui17_bold, &font_mono17,
        &font_ui20, &font_ui20_bold, &font_mono20,
    };
    return f >= 0 && f < (int)(sizeof fonts / sizeof fonts[0]) ? fonts[f] : &font_ui;
}

void gprog_draw_fill(int win, int x, int y, int w, int h, uint8_t c) {
    gui_win_t *g = win_of(win);
    if (g) gfx_fill(&g->client, x, y, w, h, c);
}

void gprog_draw_frame(int win, int x, int y, int w, int h, uint8_t c) {
    gui_win_t *g = win_of(win);
    if (g) gfx_frame(&g->client, x, y, w, h, c);
}

void gprog_draw_line(int win, int x0, int y0, int x1, int y1, uint8_t c) {
    gui_win_t *g = win_of(win);
    if (g) gfx_line(&g->client, x0, y0, x1, y1, c);
}

int gprog_draw_text(int win, int x, int y, int font, const char *text, uint8_t color, int max_w) {
    gui_win_t *g = win_of(win);
    if (!g || !text) return 0;
    return gfx_text(&g->client, x, y, font_of(font), text, color, GFX_NONE, max_w > 0 ? max_w : 0);
}

int gprog_text_width(int font, const char *text) { return text ? gfx_text_width(font_of(font), text) : 0; }
int gprog_font_height(int font) { return font_of(font)->h; }

void gprog_draw_button(int win, int x, int y, int w, int h, const char *label, uint32_t look) {
    gui_win_t *g = win_of(win);
    if (!g) return;
    gfx_surf_t s = gfx_sub(&g->client, x, y, w, h);
    bool down = look & SHRED_BTN_PRESSED, hot = look & SHRED_BTN_HOT, primary = look & SHRED_BTN_PRIMARY;
    uint8_t line = VIDEO_RGB(146, 146, 170);
    uint8_t face = primary ? (down ? GUI_C_ACCENT : hot ? GUI_C_ACCENT_HI : GUI_C_ACCENT)
                           : (down ? GUI_C_SELECT : hot ? VIDEO_RGB(182, 219, 255) : 0xFF);
    gfx_fill(&s, 0, 0, s.w, s.h, face);
    gfx_frame(&s, 0, 0, s.w, s.h, primary ? GUI_C_ACCENT : line);
    if (!label) return;
    uint8_t fg = (look & SHRED_BTN_DISABLED) ? line : primary ? 0xFF : GUI_C_TEXT;
    int tw = gfx_text_width(&font_ui, label);
    gfx_text(&s, (s.w - tw) / 2, (s.h - font_ui.h) / 2, &font_ui, label, fg, GFX_NONE, s.w - 4);
}

void gprog_clip_set(const char *text, int len) {
    if (text && len > 0) gui_clip_set(text, len);
}

int gprog_clip_get(char *buf, int size) {
    int len;
    const char *c = gui_clip_get(&len);
    if (!buf || size <= 0) return 0;
    if (!c) len = 0;
    if (len > size - 1) len = size - 1;
    if (len) memcpy(buf, c, (size_t)len);
    buf[len] = '\0';
    return len;
}

void gui_prog_begin(int t) {
    if (t < 0 || t >= APP_TASKS) return;
    q[t].generation++;
    q[t].head = q[t].tail = 0;
}

void gui_prog_end(int t) {
    if (t < 0 || t >= APP_TASKS) return;
    q[t].generation++;                                      // a menu still open answers no one
    for (int i = 0; i < PW_MAX; i++) {
        if (!pw[i].w || pw[i].owner != t) continue;
        gui_win_t *w = pw[i].w;
        bool closed = pw[i].closed;
        pw[i].w = NULL;
        pw[i].closed = false;
        if (!closed) { w->destroy = NULL; gui_window_close(w); }
    }
    q[t].head = q[t].tail = 0;
}

// The program whose window this is (-1: not a program's)
int gui_prog_owner(const gui_win_t *w) {
    for (int i = 0; i < PW_MAX; i++) if (pw[i].w == w && !pw[i].closed) return pw[i].owner;
    return -1;
}
