// The GUI's Terminal window: the HDMI console (vterm.c), drawn into the
// window's picture in the 6x12 font, with the keyboard typing into it. There
// is one console, so one Terminal: closing it only hides it.

#include "pico/stdlib.h"
#include "tusb.h"
#include "gui.h"
#include "vterm.h"
#include "keyboard.h"
#include "console.h"

static gui_win_t *term;

// Pasting shredx's clipboard: typed into the console as fast as it reads
// (gui_term_task), a line break pressing Enter
static int paste_pos, paste_len;

static void paste_start(void) {
    int n;
    const char *clip = gui_clip_get(&n);
    paste_pos = 0;
    paste_len = clip ? n : 0;
}

static void paste_some(void) {
    if (paste_pos >= paste_len) return;
    int n;
    const char *clip = gui_clip_get(&n);
    if (!clip || n < paste_len) { paste_pos = paste_len = 0; return; }   // (the clipboard changed meanwhile)
    int room = console_session_input_room(CONSOLE_LOCAL);
    while (room-- > 0 && paste_pos < paste_len) {
        char c = clip[paste_pos++];
        if (c == '\r') { if (paste_pos < paste_len && clip[paste_pos] == '\n') paste_pos++; c = '\n'; }
        if (c == '\n') c = '\r';
        else if (c == '\t') c = ' ';
        else if ((unsigned char)c < 0x20 || (unsigned char)c >= 0x7F) continue;
        console_input_char((uint8_t)c);
    }
}

static bool term_event(gui_win_t *w, const gui_event_t *e) {
    (void)w;
    switch (e->type) {
        case GUI_EV_KEY: {
            bool ctrl = e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
            bool shift = e->mods & (KEYBOARD_MODIFIER_LEFTSHIFT | KEYBOARD_MODIFIER_RIGHTSHIFT);
            if ((ctrl && !shift && e->key == HID_KEY_V) || (shift && !ctrl && e->key == HID_KEY_INSERT)) {
                paste_start();
                paste_some();
                return true;
            }
            keyboard_type(e->key, e->mods);
            return true;
        }
        case GUI_EV_WHEEL: vterm_scroll_request(e->wheel * 3); return true;   // up: back through what scrolled off
        case GUI_EV_CLOSE: return false;                                       // (hidden: GUI_WIN_HIDE_CLOSE)
        default:           return false;
    }
}

static bool shown_once;

void gui_term_open(void) {
    if (term) {
        if (!shown_once) {                                  // the first time: a clear screen and a prompt
            shown_once = true;
            vterm_clear();                                  // cleared before it shows, so the old text never appears
            gfx_fill(&term->client, 0, 0, term->client.w, term->client.h, VTERM_BG);
            vterm_take_dirty();
            gui_dirty(term, gfx_rect(0, 0, term->client.w, term->client.h));
            console_input_char(0x0C);                       // (Ctrl+L: the prompt, and the line being typed)
        }
        gui_window_show(term);
        return;
    }
    int cols, rows;
    vterm_size(&cols, &rows);
    term = gui_window_new("Terminal", icon_terminal16, cols * font_term.fixed, rows * font_term.h,
                          GUI_WIN_MINIMIZE | GUI_WIN_HIDE_CLOSE);
    if (!term) return;
    term->event = term_event;
    gfx_fill(&term->client, 0, 0, term->client.w, term->client.h, VTERM_BG);
    vterm_set_target(term->client.px, term->client.stride, &font_term);     // the console draws itself there
    vterm_take_dirty();
    gui_dirty(term, gfx_rect(0, 0, term->client.w, term->client.h));
}

// At start-up: the window exists (the console draws into it) but stays hidden
// until the Terminal is opened
void gui_term_prepare(void) {
    shown_once = false;
    gui_term_open();
    if (term) gui_window_close(term);                       // (GUI_WIN_HIDE_CLOSE: only hides it)
}

void gui_term_task(void) {
    paste_some();
    uint32_t d = vterm_take_dirty();
    if (!d || !term) return;
    int cw, ch, rows;
    vterm_char_size(&cw, &ch);
    vterm_size(NULL, &rows);
    for (int r = 0; r < rows && r < 32; r++) {
        if (!(d & (1u << r))) continue;
        int r0 = r;
        while (r + 1 < rows && r + 1 < 32 && (d & (1u << (r + 1)))) r++;       // runs of rows: one area
        gui_dirty(term, gfx_rect(0, r0 * ch, term->client.w, (r - r0 + 1) * ch));
    }
}

// Type a command into the console (as if typed in the Terminal) and show it
void gui_term_type(const char *cmd) {
    if (console_is_locked(CONSOLE_LOCAL)) return;          // (shredx shows its lock screen then)
    console_input_char(0x15);                               // (Ctrl+U: anything half typed goes)
    while (*cmd) console_input_char((uint8_t)*cmd++);
    console_input_char('\r');
}

void gui_term_command(const char *cmd) {
    gui_term_open();
    gui_term_type(cmd);
}

void gui_term_stop(void) {
    term = NULL;                    // gui.c closes the window, and gives the console back the screen
}
