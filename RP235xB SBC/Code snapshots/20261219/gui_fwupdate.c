// shredx Firmware Update: what's running, the rollback copy, and installing
// a new shred OS from a .uf2 on the SD card or a thumb drive. The work is
// fwupdate.c's (the same as the console's 'update' and the web page's).

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "gui.h"
#include "gui_widgets.h"
#include "fwupdate.h"

#define FW_W        480
#define FW_H        330
#define PAD         12
#define LINE_H      17
#define LABEL_W     110
#define BTN_W       110
#define BTN_H       26

typedef struct {
    gw_form_t form;
    gw_t *choose, *install, *back, *close;
    char file[200];
    char note[300];                 // the last check's result, or what's happening
    bool note_bad;
} fw_t;

static gui_win_t *fw_win;

// Text wrapped to width w from (x, y): the next line's y
static int wrapped(gfx_surf_t *s, int x, int y, int w, const char *t, uint8_t color) {
    char line[160];
    while (*t) {
        int n = 0, cut = 0;
        while (t[n] && n < (int)sizeof line - 1) {
            line[n] = t[n];
            line[n + 1] = '\0';
            if (gfx_text_width(&font_ui, line) > w) break;
            if (t[n] == ' ') cut = n;
            n++;
        }
        if (t[n] && cut) n = cut;
        snprintf(line, sizeof line, "%.*s", n, t);
        gfx_text(s, x, y, &font_ui, line, color, GFX_NONE, w);
        y += LINE_H;
        t += n;
        while (*t == ' ') t++;
    }
    return y;
}

static int row(gfx_surf_t *s, int y, const char *label, const char *value) {
    gfx_text(s, PAD, y, &font_ui_bold, label, GUI_C_TEXT, GFX_NONE, LABEL_W - 4);
    return wrapped(s, PAD + LABEL_W, y, s->w - PAD * 2 - LABEL_W, value, GUI_C_TEXT);
}

static void refresh_buttons(fw_t *f) {
    char why[200], rb[64];
    f->install->enabled = fwu_loaded(NULL) && fwu_can_install(why, sizeof why);
    f->back->enabled = fwu_rollback_label(rb, sizeof rb);
}

static void fw_paint(gui_win_t *w) {
    fw_t *f = w->data;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_WINDOW);
    refresh_buttons(f);
    char rb[64];
    int y = PAD;
    y = row(s, y, "Running", fwu_running_label());
    y = row(s, y, "Update", fwu_state_text());
    y = row(s, y, "Rollback copy", fwu_rollback_label(rb, sizeof rb) ? rb : "none yet (one is kept from the first update on)");
    y += 8;
    gfx_fill(s, PAD, y, s->w - PAD * 2, 1, GUI_C_FACE);
    y += 10;
    fw_info_t i;
    if (fwu_loaded(&i)) {
        char t[200];
        y = row(s, y, "New version", i.label);
        snprintf(t, sizeof t, "%lu KB, from %s", (unsigned long)(i.size / 1024), f->file);
        y = row(s, y, "", t);
        if (i.has_bootloader && !i.bootloader_same)
            y = wrapped(s, PAD + LABEL_W, y, s->w - PAD * 2 - LABEL_W,
                        "Its bootloader differs from the one installed: an update leaves the installed one as it is.", GUI_C_TEXT_DIM);
    } else {
        y = wrapped(s, PAD, y, s->w - PAD * 2, "Choose the rp235x.uf2 your build made (on the SD card or a thumb drive). "
                    "It's checked first; nothing changes until you press Install.", GUI_C_TEXT_DIM);
    }
    if (f->note[0]) {
        y += 4;
        wrapped(s, PAD, y, s->w - PAD * 2, f->note, f->note_bad ? VIDEO_RGB(182, 0, 0) : VIDEO_RGB(0, 109, 0));
    }
    gw_form_paint(&f->form);
}

static void note(fw_t *f, bool bad, const char *t) {
    snprintf(f->note, sizeof f->note, "%s", t);
    f->note_bad = bad;
    gui_window_repaint(fw_win);
}

static void chosen(const char *path, void *ctx) {
    (void)ctx;
    if (!path || !fw_win) return;
    fw_t *f = fw_win->data;
    snprintf(f->file, sizeof f->file, "%s", path);
    note(f, false, "Checking it...");
    char err[240];
    fw_info_t i;
    if (!fwu_load_file(path, &i, err, sizeof err)) {
        char t[300];
        snprintf(t, sizeof t, "Not usable: %s.", err);
        note(f, true, t);
        return;
    }
    if (fwu_can_install(err, sizeof err)) note(f, false, "It checks out. Install puts it in (the board restarts).");
    else {
        char t[300];
        snprintf(t, sizeof t, "It checks out, but it can't be installed yet: %s.", err);
        note(f, true, t);
    }
}

static void b_choose(gw_t *g) {
    (void)g;
    gui_file_dialog_hint("Firmware: the .uf2 file the build makes (rp235x.uf2)");
    gui_file_dialog(fw_win, false, NULL, NULL, "*.uf2", chosen, NULL);
}

static void do_install(int button, void *ctx) {
    (void)ctx;
    if (button != 0 || !fw_win) return;
    fw_t *f = fw_win->data;
    char err[240];
    if (!fwu_install(FWSRC_DESKTOP, true, err, sizeof err)) {
        char t[300];
        snprintf(t, sizeof t, "Can't install: %s.", err);
        note(f, true, t);
        return;
    }
    note(f, false, "Restarting in 10 seconds ('update cancel' at a console stops it). The bootloader then puts the new "
                   "version in place (the LED blinks quickly for a while). Don't switch the board off.");
}

static void b_install(gw_t *g) {
    (void)g;
    fw_info_t i;
    if (!fwu_loaded(&i)) return;
    char t[300];
    snprintf(t, sizeof t, "Install shred OS %s?\n\nThe board restarts 10 seconds after you press Install; anything unsaved is lost. "
             "If the new version doesn't start properly, the one running now comes back by itself.", i.label);
    static const char *const b[] = { "Install", "Cancel" };
    gui_ask(fw_win, "Firmware Update", t, b, 2, do_install, NULL);
}

static void do_back(int button, void *ctx) {
    (void)ctx;
    if (button != 0 || !fw_win) return;
    fw_t *f = fw_win->data;
    char err[240];
    if (!fwu_rollback(true, err, sizeof err)) {
        char t[300];
        snprintf(t, sizeof t, "Can't roll back: %s.", err);
        note(f, true, t);
        return;
    }
    note(f, false, "Restarting with the rollback copy in 10 seconds ('update cancel' at a console stops it).");
}

static void b_back(gw_t *g) {
    (void)g;
    char rb[64], t[200];
    if (!fwu_rollback_label(rb, sizeof rb)) return;
    snprintf(t, sizeof t, "Put back shred OS %s?\n\nThe board restarts 10 seconds after you press Roll back.", rb);
    static const char *const b[] = { "Roll back", "Cancel" };
    gui_ask(fw_win, "Firmware Update", t, b, 2, do_back, NULL);
}

static void b_close(gw_t *g) { (void)g; if (fw_win) gui_window_try_close(fw_win); }

static bool fw_event(gui_win_t *w, const gui_event_t *e) {
    fw_t *f = w->data;
    return gw_form_event(&f->form, e);
}

static void fw_destroy(gui_win_t *w) {
    fw_t *f = w->data;
    for (int i = 0; i < f->form.n; i++) gui_free(f->form.g[i]);
    gui_free(f);
    if (fw_win == w) fw_win = NULL;
}

void gui_fwupdate_open(void) {
    if (fw_win) { gui_window_show(fw_win); return; }
    fw_t *f = gui_alloc(sizeof *f);
    if (!f) { gui_message("Firmware Update", "Not enough memory."); return; }
    memset(f, 0, sizeof *f);
    gui_win_t *w = gui_window_new("Firmware Update", icon_settings16, FW_W, FW_H, GUI_WIN_MINIMIZE);
    if (!w) { gui_free(f); return; }
    w->data = f;
    w->paint = fw_paint;
    w->event = fw_event;
    w->destroy = fw_destroy;
    fw_win = w;
    gw_form_init(&f->form, w);
    f->form.bg = GUI_C_WINDOW;
    int by = FW_H - PAD - BTN_H, x = PAD;
    f->choose = gw_add(&f->form, GW_BUTTON, x, by, BTN_W, BTN_H, "Choose file...");
    f->install = gw_add(&f->form, GW_BUTTON, x += BTN_W + 8, by, BTN_W - 20, BTN_H, "Install");
    f->back = gw_add(&f->form, GW_BUTTON, x += BTN_W - 20 + 8, by, BTN_W - 20, BTN_H, "Roll back");
    f->close = gw_add(&f->form, GW_BUTTON, FW_W - PAD - 80, by, 80, BTN_H, "Close");
    if (!f->choose || !f->install || !f->back || !f->close) { gui_window_close(w); return; }
    f->choose->on_click = b_choose;
    f->install->on_click = b_install;
    f->install->primary = true;
    f->back->on_click = b_back;
    f->close->on_click = b_close;
    gui_window_repaint(w);
}
