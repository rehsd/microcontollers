// shredx Media Player: WAV and MP3 files through the WM8960, with the others
// in the same folder as a playlist. Playback is the file player's (player.c),
// so it carries on in the background with the window closed, as 'play' does.
// The next file in the list starts when one ends.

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
#include "player.h"
#include "radio.h"
#include "wm8960.h"

#define MP_W        440
#define MP_H        360
#define TOOL_H      30
#define NOW_H       84
#define PATTERN     "*.mp3;*.wav"
#define MAX_TRACKS  512
#define C_NOW       VIDEO_RGB(36, 36, 85)
#define C_BAR       VIDEO_RGB(255, 146, 0)

typedef struct {
    gw_form_t form;
    gw_t *open, *prev, *play, *stop, *next, *vdown, *vup, *list;
    char folder[256];
    gui_dir_t dir;                  // the folder's audio files (folders left out)
    int  *track;                    // dir entry of each list row
    int  ntracks;
    int  current;                   // the row playing (or last played); -1 none
    bool ours;                      // the player is playing our 'current'
    bool user_stopped;
    char playing_path[256];
    char err[96];
    int  ticks;
} mp_t;

static gui_win_t *mp_win;

static gfx_rect_t now_rect(gui_win_t *w) { return gfx_rect(0, TOOL_H, w->client.w, NOW_H); }

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void fmt_time(char *out, size_t n, uint32_t s) {
    snprintf(out, n, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

// Is the player playing the file we started? (Another 'play' or the radio may have taken over.)
static bool still_ours(mp_t *m, player_info_t *pi) {
    if (!m->ours || !player_active() || !pi->file || !pi->name) return false;
    return strncmp(pi->name, m->playing_path, 63) == 0;
}

static void paint_now(gui_win_t *w) {
    mp_t *m = w->data;
    gfx_rect_t r = now_rect(w);
    gfx_surf_t s = gfx_sub(&w->client, r.x, r.y, r.w, r.h);
    gfx_fill(&s, 0, 0, s.w, s.h, C_NOW);
    player_info_t pi;
    player_stream_info(&pi);
    bool ours = still_ours(m, &pi);
    char title[128], times[48], info[96];
    if (ours) {
        snprintf(title, sizeof title, "%s", base_name(m->playing_path));
        char a[16], b[16];
        fmt_time(a, sizeof a, pi.played_s);
        fmt_time(b, sizeof b, pi.length_s);
        snprintf(times, sizeof times, "%s / %s%s", a, pi.mp3 ? "~" : "", b);
        snprintf(info, sizeof info, "%s  %s%d kbps  %d Hz  %s", pi.paused ? "Paused" : "Playing",
                 pi.mp3 ? "MP3 " : "WAV ", pi.kbps, pi.hz, pi.channels == 1 ? "mono" : "stereo");
        if (!pi.mp3) snprintf(info, sizeof info, "%s  WAV  %d Hz  %s", pi.paused ? "Paused" : "Playing",
                              pi.hz, pi.channels == 1 ? "mono" : "stereo");
    } else if (m->err[0]) {
        snprintf(title, sizeof title, "%s", m->err);
        times[0] = info[0] = '\0';
    } else if (player_active()) {
        snprintf(title, sizeof title, "%s", player_streaming() ? "The radio is playing" : "Another file is playing");
        snprintf(times, sizeof times, "%s", "");
        snprintf(info, sizeof info, "Play a file here to take over.");
    } else {
        snprintf(title, sizeof title, "%s", m->ntracks ? "Stopped" : "Open a WAV or MP3 file");
        times[0] = info[0] = '\0';
    }
    gfx_text(&s, 12, 8, &font_ui_bold, title, 0xFF, GFX_NONE, s.w - 24);
    gfx_text(&s, 12, 28, &font_ui, info, VIDEO_RGB(182, 182, 255), GFX_NONE, s.w - 24 - 110);
    if (times[0]) {
        int tw = gfx_text_width(&font_ui, times);
        gfx_text(&s, s.w - 12 - tw, 28, &font_ui, times, 0xFF, GFX_NONE, 0);
    }
    // Progress (not seekable)
    int bx = 12, by = 50, bw = s.w - 24, bh = 8;
    gfx_fill(&s, bx, by, bw, bh, VIDEO_RGB(73, 73, 109));
    if (ours && pi.length_s) {
        uint32_t done = pi.played_s > pi.length_s ? pi.length_s : pi.played_s;
        gfx_fill(&s, bx, by, (int)((uint64_t)bw * done / pi.length_s), bh, C_BAR);
    }
    char vol[24];
    snprintf(vol, sizeof vol, "Volume %d%%", wm8960_get_volume());
    gfx_text(&s, 12, 64, &font_ui, vol, VIDEO_RGB(182, 182, 255), GFX_NONE, 0);
    gui_dirty(w, r);
}

static void layout(gui_win_t *w) {
    mp_t *m = w->data;
    int x = 6;
    gw_t *b[] = { m->open, m->prev, m->play, m->stop, m->next };
    for (int i = 0; i < 5; i++) {
        int bw = b[i]->text[0] ? gfx_text_width(&font_ui, b[i]->text) + 20 + 12 : 30;
        b[i]->r = gfx_rect(x, 3, bw, TOOL_H - 6);
        x += bw + 2;
    }
    m->vup->r = gfx_rect(w->client.w - 6 - 30, 3, 30, TOOL_H - 6);
    m->vdown->r = gfx_rect(w->client.w - 6 - 62, 3, 30, TOOL_H - 6);
    m->list->r = gfx_rect(6, TOOL_H + NOW_H + 6, w->client.w - 12, w->client.h - TOOL_H - NOW_H - 12);
    m->list->cols[0].width = m->list->r.w - 100;
}

static void mp_paint(gui_win_t *w) {
    mp_t *m = w->data;
    layout(w);
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_FACE);
    player_info_t pi;
    player_stream_info(&pi);
    bool playing = still_ours(m, &pi) && !pi.paused;
    m->play->icon16 = playing ? icon_pause16 : icon_play16;
    gw_set_text(m->play, playing ? "Pause" : "Play");
    gw_form_paint(&m->form);
    paint_now(w);
}

static const char *cell(gw_t *g, int row, int col, const uint8_t **icon) {
    mp_t *m = g->form->win->data;
    static char buf[24];
    if (row < 0 || row >= m->ntracks) return "";
    int e = m->track[row];
    if (col == 0) {
        *icon = row == m->current && m->ours ? icon_play16 : icon_media16;
        return gui_dir_name(&m->dir, e);
    }
    gui_size_text(buf, sizeof buf, m->dir.e[e].size);
    return buf;
}

static void load_folder(gui_win_t *w, const char *folder) {
    mp_t *m = w->data;
    gui_dir_free(&m->dir);
    m->ntracks = 0;
    snprintf(m->folder, sizeof m->folder, "%s", folder);
    if (gui_dir_load(&m->dir, folder, PATTERN, GUI_SORT_NAME, false)) {
        for (int i = 0; i < m->dir.n && m->ntracks < MAX_TRACKS; i++)
            if (!(m->dir.e[i].attr & AM_DIR)) m->track[m->ntracks++] = i;
    }
    gw_list_set_rows(m->list, m->ntracks);
}

static bool play_row(gui_win_t *w, int row) {
    mp_t *m = w->data;
    if (row < 0 || row >= m->ntracks) return false;
    char path[256];
    if (!gui_path_join(path, sizeof path, m->folder, gui_dir_name(&m->dir, m->track[row]))) return false;
    if (radio_active()) radio_stop();
    const char *err = player_play_file(path);
    m->current = row;
    m->user_stopped = false;
    if (err) {
        m->ours = false;
        snprintf(m->err, sizeof m->err, "Can't play %s: %s", gui_dir_name(&m->dir, m->track[row]), err);
    } else {
        m->ours = true;
        m->err[0] = '\0';
        snprintf(m->playing_path, sizeof m->playing_path, "%s", path);
    }
    layout(w);                                  // (the list's size, for scrolling to the row)
    gw_list_select(m->list, row, true);
    gw_list_show(m->list, row);
    gui_window_repaint(w);
    return !err;
}

static void open_path(gui_win_t *w, const char *path) {
    mp_t *m = w->data;
    char folder[256];
    snprintf(folder, sizeof folder, "%s", path);
    gui_path_up(folder);
    load_folder(w, folder);
    const char *name = base_name(path);
    for (int r = 0; r < m->ntracks; r++)
        if (!strcasecmp(gui_dir_name(&m->dir, m->track[r]), name)) { play_row(w, r); return; }
    gui_window_repaint(w);
}

static void open_done(const char *path, void *ctx) { if (path && mp_win == ctx) open_path(ctx, path); }

static void b_open(gw_t *g) {
    gui_win_t *w = g->form->win;
    mp_t *m = w->data;
    gui_file_dialog_hint("Plays .mp3 and .wav files");
    gui_file_dialog(w, false, m->folder[0] ? m->folder : NULL, NULL, PATTERN, open_done, w);
}

static void step(gui_win_t *w, int dir) {
    mp_t *m = w->data;
    if (!m->ntracks) return;
    int r = m->current < 0 ? 0 : m->current + dir;
    if (r < 0) r = 0;
    if (r >= m->ntracks) return;
    play_row(w, r);
}

static void b_prev(gw_t *g) { step(g->form->win, -1); }
static void b_next(gw_t *g) { step(g->form->win, 1); }

static void b_play(gw_t *g) {
    gui_win_t *w = g->form->win;
    mp_t *m = w->data;
    player_info_t pi;
    player_stream_info(&pi);
    if (still_ours(m, &pi)) player_set_paused(!pi.paused);
    else {
        int r = gw_list_selected(m->list);
        play_row(w, r >= 0 ? r : m->current >= 0 ? m->current : 0);
    }
    gui_window_repaint(w);
}

static void b_stop(gw_t *g) {
    gui_win_t *w = g->form->win;
    mp_t *m = w->data;
    player_info_t pi;
    player_stream_info(&pi);
    if (still_ours(m, &pi)) player_stop();
    m->ours = false;
    m->user_stopped = true;
    gui_window_repaint(w);
}

static void volume(gui_win_t *w, int d) {
    wm8960_set_volume(wm8960_get_volume() + d);
    wm8960_save_volume();
    paint_now(w);
}
static void b_vdown(gw_t *g) { volume(g->form->win, -5); }
static void b_vup(gw_t *g)   { volume(g->form->win, 5); }

static void list_enter(gw_t *g) { play_row(g->form->win, gw_list_selected(g)); }

static bool mp_event(gui_win_t *w, const gui_event_t *e) {
    mp_t *m = w->data;
    if (!m) return false;
    if (e->type == GUI_EV_TICK) {
        player_info_t pi;
        player_stream_info(&pi);
        if (m->ours && !player_active() && !m->user_stopped) {         // finished: the next one
            m->ours = false;
            if (m->current + 1 < m->ntracks) play_row(w, m->current + 1);
            else gui_window_repaint(w);
            return true;
        }
        if (m->ours && !still_ours(m, &pi)) { m->ours = false; gui_window_repaint(w); return true; }
        if (++m->ticks >= 10) { m->ticks = 0; paint_now(w); }      // the time, twice a second
        return true;
    }
    if (e->type == GUI_EV_KEY) {
        bool ctrl = e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
        if (ctrl && e->key == HID_KEY_O) { b_open(m->open); return true; }
        if (e->key == HID_KEY_SPACE) { b_play(m->play); return true; }
        if (ctrl && e->key == HID_KEY_ARROW_RIGHT) { step(w, 1); return true; }
        if (ctrl && e->key == HID_KEY_ARROW_LEFT) { step(w, -1); return true; }
        if (e->key == HID_KEY_KEYPAD_ADD || (ctrl && e->key == HID_KEY_ARROW_UP)) { volume(w, 5); return true; }
        if (e->key == HID_KEY_KEYPAD_SUBTRACT || (ctrl && e->key == HID_KEY_ARROW_DOWN)) { volume(w, -5); return true; }
    }
    if (e->type == GUI_EV_RESIZE) { gui_window_repaint(w); return true; }
    return gw_form_event(&m->form, e);
}

static void mp_destroy(gui_win_t *w) {
    mp_t *m = w->data;
    gui_dir_free(&m->dir);
    gui_free(m->track);
    gui_free(m);
    if (mp_win == w) mp_win = NULL;
}

void gui_media_open(const char *path) {
    if (mp_win) {
        gui_window_show(mp_win);
        if (path) open_path(mp_win, path);
        return;
    }
    mp_t *m = gui_alloc(sizeof *m);
    int *track = gui_alloc(MAX_TRACKS * sizeof(int));
    if (!m || !track) { gui_free(m); gui_free(track); gui_message("Media Player", "Not enough memory."); return; }
    memset(m, 0, sizeof *m);
    m->track = track;
    m->current = -1;
    gui_win_t *w = gui_window_new("Media Player", icon_media16, MP_W, MP_H, GUI_WIN_NORMAL);
    if (!w) { gui_free(track); gui_free(m); return; }
    w->data = m;
    w->destroy = mp_destroy;
    w->min_w = 360;
    w->min_h = 260;
    w->ticks = true;
    mp_win = w;
    gw_form_init(&m->form, w);
    const char *names[5] = { "Open", "", "Play", "", "" };
    const uint8_t *icons[5] = { icon_folder16, icon_prev16, icon_play16, icon_stop16, icon_next16 };
    void (*fns[5])(gw_t *) = { b_open, b_prev, b_play, b_stop, b_next };
    gw_t **slots[5] = { &m->open, &m->prev, &m->play, &m->stop, &m->next };
    for (int i = 0; i < 5; i++) {
        *slots[i] = gw_add(&m->form, GW_BUTTON, 0, 0, 10, 10, names[i]);
        if (!*slots[i]) { gui_window_close(w); return; }
        (*slots[i])->flat = true;
        (*slots[i])->icon16 = icons[i];
        (*slots[i])->on_click = fns[i];
    }
    m->vdown = gw_add(&m->form, GW_BUTTON, 0, 0, 10, 10, "-");
    m->vup = gw_add(&m->form, GW_BUTTON, 0, 0, 10, 10, "+");
    m->list = gw_add(&m->form, GW_LIST, 0, 0, 10, 10, NULL);
    if (!m->vdown || !m->vup || !m->list || !gw_list_setup(m->list, MAX_TRACKS)) { gui_window_close(w); return; }
    m->vdown->on_click = b_vdown;
    m->vup->on_click = b_vup;
    m->list->ncols = 2;
    m->list->cols[0] = (gw_col_t){ "Name", 300, false };
    m->list->cols[1] = (gw_col_t){ "Size", 0, true };
    m->list->cell = cell;
    m->list->on_click = list_enter;
    m->form.focus = m->list;
    w->paint = mp_paint;
    w->event = mp_event;
    if (path) open_path(w, path);
    gui_window_repaint(w);
}
