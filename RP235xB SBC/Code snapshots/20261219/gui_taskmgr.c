// shredx Task Manager: what's running now (a program, a console command,
// the servers, music or the radio, thumb drives, the windows), with a button
// that stops, ejects or closes the one picked. Updated every second. (The
// System monitor has the graphs: how busy each core is, and memory.)

#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "gui_widgets.h"
#include "tusb.h"
#include "console.h"
#include "app.h"
#include "gui_prog.h"
#include "cpuload.h"
#include "player.h"
#include "radio.h"
#include "telnetd.h"
#include "ftpd.h"
#include "httpd.h"
#include "sshd.h"
#include "usbdisk.h"

#define TM_W        480
#define TM_H        330
#define PAD         8
#define MAX_ROWS    40

int ff_vdrive_present(int vol);             // usbdisk.c: \thumbN is mounted
extern char __end__, __HeapLimit;

enum { R_PROG, R_CMD, R_SERVER, R_AUDIO, R_DRIVE, R_WIN };
static const char *const kind_name[] = { "Program", "Command", "Server", "Sound", "Drive", "Window" };

typedef struct {
    uint8_t kind;
    char name[48], detail[64];
    int arg;                                // the session, the server, the drive, the program's number
    int sess;                               // (a program started at a console: that console)
    gui_win_t *win;
} row_t;

typedef struct {
    gw_form_t form;
    gw_t *summary, *list, *b_switch, *b_act, *status;
    row_t rows[MAX_ROWS];
    int nrows, ticks;
} tm_t;

static gui_win_t *tm_win;



// ---------------------------------------------------------------------------
// What's running
// ---------------------------------------------------------------------------

static row_t *add(tm_t *t, int kind, const char *name, const char *detail) {
    if (t->nrows >= MAX_ROWS) return NULL;
    row_t *r = &t->rows[t->nrows++];
    memset(r, 0, sizeof *r);
    r->kind = (uint8_t)kind;
    snprintf(r->name, sizeof r->name, "%s", name);
    snprintf(r->detail, sizeof r->detail, "%s", detail ? detail : "");
    return r;
}

static void gather(tm_t *t) {
    t->nrows = 0;
    char cmd[40], d[64];
    int where = -1;
    bool busy = console_busy_info(cmd, sizeof cmd, &where);
    bool any_prog = false;
    for (int i = 0; i < APP_TASKS; i++) {               // the programs, each in its own memory
        const char *prog = app_task_path(i);
        if (!prog) continue;
        any_prog = true;
        const char *base = strrchr(prog, '/');
        if (app_task_detached(i)) snprintf(d, sizeof d, "desktop, %lu KB", (unsigned long)(app_task_memory(i) / 1024));
        else snprintf(d, sizeof d, "%s, %lu KB", busy ? console_session_name(where) : "console", (unsigned long)(app_task_memory(i) / 1024));
        row_t *r = add(t, R_PROG, base ? base + 1 : prog, d);
        if (r) { r->arg = i; r->sess = app_task_detached(i) ? -1 : where; }
    }
    if (!any_prog && busy) {
        row_t *r = add(t, R_CMD, cmd, console_session_name(where));
        if (r) r->arg = where;
    }
    static const char *const sv[4] = { "Telnet server", "FTP server", "Web server", "SSH server" };
    bool on[4] = { telnetd_running(), ftpd_running(), httpd_mode() != 0, sshd_running() };
    for (int i = 0; i < 4; i++) {
        if (!on[i]) continue;
        const char *how = i == 2 ? (httpd_mode() == WEB_HTTP ? "HTTP" : httpd_mode() == WEB_HTTPS ? "HTTPS" : "HTTP and HTTPS") : "on";
        row_t *r = add(t, R_SERVER, sv[i], how);
        if (r) r->arg = i;
    }
    if (radio_active()) {
        radio_status_t st;
        radio_get_status(&st);
        row_t *r = add(t, R_AUDIO, "Internet radio", st.station[0] ? st.station : st.url);
        if (r) r->arg = 1;
    } else if (player_active()) {
        player_info_t in;
        player_stream_info(&in);
        snprintf(d, sizeof d, "%s%s", in.name ? in.name : "", in.paused ? " (paused)" : "");
        row_t *r = add(t, R_AUDIO, "Music player", d);
        if (r) r->arg = 0;
    }
    for (int n = 1; n <= 2; n++) {
        if (!ff_vdrive_present(n)) continue;
        snprintf(cmd, sizeof cmd, "\\thumb%d", n);
        row_t *r = add(t, R_DRIVE, cmd, "USB thumb drive");
        if (r) r->arg = n;
    }
    for (int i = gui_window_count() - 1; i >= 0; i--) {         // top first
        gui_win_t *w = gui_window_at(i);
        if (!w || w == tm_win || w->owner || (!w->visible && !w->minimized)) continue;
        row_t *r = add(t, R_WIN, w->title, w->minimized ? "minimized" : gui_prog_owns(w) ? "the program's" : "");
        if (r) r->win = w;
    }
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

static const char *cell(gw_t *g, int row, int col, const uint8_t **icon) {
    tm_t *t = g->form->win->data;
    if (row < 0 || row >= t->nrows) return "";
    row_t *r = &t->rows[row];
    if (col == 0) {
        *icon = r->kind == R_WIN ? (r->win && r->win->icon16 ? r->win->icon16 : icon_taskmgr16)
              : r->kind == R_DRIVE ? icon_folder16 : r->kind == R_AUDIO ? icon_media16
              : r->kind == R_SERVER ? icon_settings16 : icon_terminal16;
        return r->name;
    }
    return col == 1 ? kind_name[r->kind] : r->detail;
}

static row_t *selected(tm_t *t) {
    int i = gw_list_selected(t->list);
    return i >= 0 && i < t->nrows ? &t->rows[i] : NULL;
}

static void buttons(tm_t *t) {
    row_t *r = selected(t);
    const char *act = !r ? "Stop" : r->kind == R_DRIVE ? "Eject" : r->kind == R_WIN ? "Close" : "Stop";
    gw_set_text(t->b_act, act);
    t->b_act->enabled = r != NULL;
    t->b_switch->enabled = r && r->kind == R_WIN;
    gw_redraw(t->b_act);
    gw_redraw(t->b_switch);
}

static void summary(tm_t *t) {
    uint16_t jobs[CPU_JOBS];
    unsigned c0 = cpuload_get(0, jobs), c1 = cpuload_get(1, jobs);
    struct mallinfo mi = mallinfo();
    uint32_t heap = (uint32_t)(&__HeapLimit - &__end__);
    char s[120];
    snprintf(s, sizeof s, "CPU  %u%% / %u%%      RAM free %lu KB      shredx free %lu KB",
             (c0 > 1000 ? 1000 : c0) / 10, (c1 > 1000 ? 1000 : c1) / 10,
             (unsigned long)((heap - (uint32_t)mi.uordblks) / 1024), (unsigned long)((gui_pool_size() - gui_pool_used()) / 1024));
    gw_set_text(t->summary, s);
    gw_redraw(t->summary);
}

static void refresh(tm_t *t) {
    row_t *r = selected(t);
    char keep[48] = "";
    int keep_kind = -1;
    if (r) { snprintf(keep, sizeof keep, "%s", r->name); keep_kind = r->kind; }
    gather(t);
    gw_list_set_rows(t->list, t->nrows);
    for (int i = 0; i < t->nrows; i++)
        if (t->rows[i].kind == keep_kind && !strcmp(t->rows[i].name, keep)) { gw_list_select(t->list, i, true); break; }
    gw_redraw(t->list);
    summary(t);
    buttons(t);
}

static void say(tm_t *t, const char *text) {
    char line[96];
    snprintf(line, sizeof line, "%s", text);
    line[strcspn(line, "\r\n")] = '\0';
    gw_set_text(t->status, line);
    gw_redraw(t->status);
}

// A console command, with its output caught: the first line is shown
static void run_caught(tm_t *t, bool (*handle)(const char *), const char *cmd) {
    char out[200];
    console_capture_begin(out, sizeof out);
    handle(cmd);
    console_capture_end();
    say(t, out[0] ? out : "Done.");
}

static void on_switch(gw_t *g) {
    tm_t *t = g->form->win->data;
    row_t *r = selected(t);
    if (r && r->kind == R_WIN && r->win) gui_window_show(r->win);
}

static void on_act(gw_t *g) {
    tm_t *t = g->form->win->data;
    row_t *r = selected(t);
    if (!r) return;
    char cmd[24];
    switch (r->kind) {
        case R_PROG: {
            int closed = 0;                             // its windows' close buttons first
            for (int i = gui_window_count() - 1; i >= 0; i--) {
                gui_win_t *w = gui_window_at(i);
                if (gui_prog_owner(w) == r->arg) { gui_window_try_close(w); closed++; }
            }
            if (closed) say(t, "Asked the program to close.");
            else if (r->sess >= 0) { console_interrupt(r->sess); say(t, "Sent Ctrl+C to the program."); }
            else { app_task_kill(r->arg); say(t, "Ended the program."); }
            break;
        }
        case R_CMD:
            console_interrupt(r->arg);
            say(t, "Sent Ctrl+C to the command (most stop at a key).");
            break;
        case R_SERVER: {
            static bool (*const h[4])(const char *) = { telnetd_handle, ftpd_handle, httpd_handle, sshd_handle };
            static const char *const off[4] = { "telnet off", "ftp off", "web off", "ssh off" };
            run_caught(t, h[r->arg], off[r->arg]);
            break;
        }
        case R_AUDIO:
            if (r->arg) radio_stop(); else player_stop();
            say(t, "Stopped.");
            break;
        case R_DRIVE:
            snprintf(cmd, sizeof cmd, "eject thumb%d", r->arg);
            run_caught(t, usbdisk_handle, cmd);
            break;
        case R_WIN:
            if (r->win) gui_window_try_close(r->win);
            say(t, "");
            break;
    }
    refresh(t);
}

static void on_change(gw_t *g) { buttons(g->form->win->data); }

static void tm_paint(gui_win_t *w) {
    tm_t *t = w->data;
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_FACE);
    gw_form_paint(&t->form);
}

static bool tm_event(gui_win_t *w, const gui_event_t *e) {
    tm_t *t = w->data;
    if (e->type == GUI_EV_TICK) {
        if (++t->ticks >= 20) { t->ticks = 0; refresh(t); }        // (ticks are 50 ms)
        return true;
    }
    if (e->type == GUI_EV_KEY && e->key == HID_KEY_DELETE) { on_act(t->b_act); return true; }
    return gw_form_event(&t->form, e);
}

static void tm_destroy(gui_win_t *w) {
    tm_t *t = w->data;
    for (int i = 0; i < t->form.n; i++) { gui_free(t->form.g[i]->sel); gui_free(t->form.g[i]); }
    gui_free(t);
    tm_win = NULL;
}

void gui_taskmgr_open(void) {
    if (tm_win) { gui_window_show(tm_win); return; }
    gui_win_t *w = gui_window_new("Task Manager", icon_taskmgr16, TM_W, TM_H, GUI_WIN_MINIMIZE);
    if (!w) return;
    tm_t *t = gui_alloc(sizeof *t);
    if (!t) { gui_window_close(w); return; }
    memset(t, 0, sizeof *t);
    w->data = t;
    tm_win = w;
    gw_form_init(&t->form, w);
    t->form.bg = GUI_C_FACE;
    t->summary = gw_add(&t->form, GW_LABEL, PAD, PAD, TM_W - 2 * PAD, 18, "");
    t->list = gw_add(&t->form, GW_LIST, PAD, PAD + 24, TM_W - 2 * PAD, TM_H - PAD - 24 - 70, NULL);
    int by = TM_H - PAD - 30;
    t->b_switch = gw_add(&t->form, GW_BUTTON, TM_W - PAD - 2 * 96 - 8, by, 96, 28, "Switch to");
    t->b_act = gw_add(&t->form, GW_BUTTON, TM_W - PAD - 96, by, 96, 28, "Stop");
    t->status = gw_add(&t->form, GW_LABEL, PAD, by - 30, TM_W - 2 * PAD, 18, "");
    if (!t->summary || !t->list || !t->b_switch || !t->b_act || !t->status || !gw_list_setup(t->list, MAX_ROWS)) {
        gui_window_close(w);
        return;
    }
    t->list->ncols = 3;
    t->list->cols[0] = (gw_col_t){ "Name", 200, false };
    t->list->cols[1] = (gw_col_t){ "Kind", 80, false };
    t->list->cols[2] = (gw_col_t){ "", 0, false };
    t->list->cell = cell;
    t->list->on_change = on_change;
    t->list->on_click = on_switch;                      // (double-click a window: to it)
    t->b_switch->on_click = on_switch;
    t->b_act->on_click = on_act;
    t->b_act->primary = true;
    w->paint = tm_paint;
    w->event = tm_event;
    w->destroy = tm_destroy;
    w->ticks = true;
    gw_focus(t->list);
    refresh(t);
    gui_window_repaint(w);
}
