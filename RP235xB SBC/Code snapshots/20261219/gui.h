#ifndef GUI_H_INCLUDED
#define GUI_H_INCLUDED

// shredx: the graphical desktop on the HDMI screen: windows, a taskbar with a
// start menu and a clock, desktop icons and the mouse pointer. 'shredx'
// starts it and 'shredx off' (or the start menu) ends it; the serial and SSH consoles carry on
// as usual meanwhile, and the HDMI console moves into the Terminal window.
//
// How it draws: each window has its own picture in PSRAM (frame and inside),
// which its app draws into whenever something changes, then marks the part
// that changed (gui_dirty). The compositor puts the screen together from the
// desktop, the windows (bottom to top), the taskbar and the pointer, a band
// of rows at a time in internal RAM, and copies only the parts that changed
// to the screen. So moving or uncovering a window needs no redrawing by its
// app, and nothing flickers.
//
// Runs on core 0, from the idle loop (gui_task). When a program or a demo
// takes the screen (it pauses the HDMI console), the GUI stops drawing and
// gives it the keyboard and mouse, and redraws everything when it's back.

#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"
#include "video.h"
#include "mouse.h"                  // SHRED_MOUSE_* buttons

#define GUI_W           640
#define GUI_H           480
#define GUI_TASKBAR_H   28
#define GUI_DESK_H      (GUI_H - GUI_TASKBAR_H)     // the area windows use
#define GUI_TITLE_H     24
#define GUI_BORDER      1

// Colors (RGB332, chosen from what it shows exactly)
#define GUI_C_DESKTOP   VIDEO_RGB(36, 109, 170)
#define GUI_C_ACCENT    VIDEO_RGB(0, 73, 170)       // active title bar, selection
#define GUI_C_ACCENT_HI VIDEO_RGB(36, 109, 255)     // hovered title bar button
#define GUI_C_INACTIVE  VIDEO_RGB(109, 146, 170)    // inactive title bar
#define GUI_C_FRAME     VIDEO_RGB(36, 73, 85)       // window outline
#define GUI_C_FACE      VIDEO_RGB(219, 219, 255)    // panels, toolbars, menus
#define GUI_C_WINDOW    0xFF                        // window background (white)
#define GUI_C_TEXT      0x00
#define GUI_C_TEXT_DIM  VIDEO_RGB(109, 109, 85)
#define GUI_C_SELECT    VIDEO_RGB(146, 182, 255)    // selected item background
#define GUI_C_TASKBAR   VIDEO_RGB(36, 36, 85)
#define GUI_C_TASK_HI   VIDEO_RGB(73, 109, 170)
#define GUI_C_CLOSE     VIDEO_RGB(219, 36, 0)

// Window flags
#define GUI_WIN_RESIZE      0x01            // corner and edges can be dragged
#define GUI_WIN_MAXIMIZE    0x02            // has the maximize button
#define GUI_WIN_MINIMIZE    0x04            // has the minimize button
#define GUI_WIN_HIDE_CLOSE  0x08            // closing only hides it (the Terminal)
#define GUI_WIN_PLACE       0x10            // remember where it was (apps have it by having a minimize button)
#define GUI_WIN_DIALOG      (0)             // just the close button
#define GUI_WIN_NORMAL      (GUI_WIN_RESIZE | GUI_WIN_MAXIMIZE | GUI_WIN_MINIMIZE)

enum {
    GUI_EV_MOUSE_DOWN,      // x, y (inside the window), button (SHRED_MOUSE_LEFT ...), dbl
    GUI_EV_MOUSE_UP,
    GUI_EV_MOUSE_MOVE,      // also while a button is held (buttons)
    GUI_EV_WHEEL,           // wheel: + up, - down
    GUI_EV_KEY,             // key (HID usage), mods (HID modifier bits)
    GUI_EV_FOCUS,           // became / stopped being the active window
    GUI_EV_BLUR,
    GUI_EV_CLOSE,           // the close button / Alt+F4: return true to let it close
    GUI_EV_RESIZE,          // the inside has a new size (and a new picture: repaint)
    GUI_EV_TICK,            // about 20 times a second, for windows that asked (ticks)
};

typedef struct {
    int     type;
    int     x, y;
    uint8_t button, buttons;
    bool    dbl;
    int     wheel;
    uint8_t key, mods;
} gui_event_t;

typedef struct gui_win gui_win_t;
struct gui_win {
    gfx_rect_t  r;                  // outside, on the screen
    gfx_surf_t  surf;               // the whole window's picture (PSRAM)
    gfx_surf_t  client;             // its inside
    char        title[48];
    char        kind[24];           // what it is, from its first title ("Notepad"): its remembered place
    int16_t     want_w, want_h;     // its remembered size, put on once the app has set the window up (0: none)
    const uint8_t *icon16;
    uint8_t     flags;
    bool        visible, minimized, maximized, ticks;
    gfx_rect_t  normal;             // where it was before maximizing
    int         min_w, min_h;       // smallest inside size
    void (*paint)(gui_win_t *w);                            // draw the whole inside
    bool (*event)(gui_win_t *w, const gui_event_t *e);      // true: handled
    void (*destroy)(gui_win_t *w);                          // closing: free what's in data
    void       *data;
    gui_win_t  *modal;              // a dialog it's waiting on: that gets the clicks and keys
    gui_win_t  *owner;              // (for a dialog) the window it belongs to
};

// ---- For apps ----
// A new window with an inside of cw x ch, centered (cascaded), shown and
// active. NULL if out of memory.
gui_win_t *gui_window_new(const char *title, const uint8_t *icon16, int cw, int ch, uint8_t flags);
void gui_window_close(gui_win_t *w);
int gui_window_count(void);                 // (Task Manager) the windows, bottom to top
gui_win_t *gui_window_at(int i);
void gui_window_try_close(gui_win_t *w);    // as its close button (it may ask first)
bool gui_prog_owns(const gui_win_t *w);     // a window of the running program (gui_prog.c)
void gui_taskmgr_open(void);                // Task Manager
void gui_taskbar_redraw(void);              // (soon: the taskbar again)
void gui_help_open(const char *kind);       // Help, at the page for that kind of window ("Notepad"; NULL: the first)
// gui_props.c: Properties of items in a folder ('names': NUL after each), or of the folder itself (NULL)
void gui_properties_open(const char *folder, const char *names, int n);
// gui_tray.c: the clock's calendar and the volume, at the taskbar's right end
void gui_tray_clock_click(void);
void gui_tray_volume_click(int speaker_x);
void gui_tray_speaker(gfx_surf_t *s, int x, int y, uint8_t c);
void gui_tray_wheel(int wheel);
void gui_tray_tick(void);
void gui_window_show(gui_win_t *w);         // show (if hidden or minimized) and make it active
void gui_window_title(gui_win_t *w, const char *title);
void gui_window_resize(gui_win_t *w, int cw, int ch);  // a new inside size
void gui_window_repaint(gui_win_t *w);      // call its paint and show the result
void gui_dirty(gui_win_t *w, gfx_rect_t r); // r (inside coordinates) was drawn: show it
bool gui_window_active(const gui_win_t *w);
void *gui_alloc(uint32_t bytes);            // PSRAM for apps (NULL if none left)
void gui_free(void *p);

// Dialogs (gui_dialogs.c). 'owner' (may be NULL) waits on them: clicks on it
// bring the dialog up instead. Callbacks get the ctx given.
void gui_message(const char *title, const char *text);
void gui_lock_notice(const char *text);         // console_alert(): a line on shredx's lock screen, if it's up
void gui_message_placed(const char *title, const char *text);   // ... and it reopens where it was last (About)
// Buttons: up to 3 labels; done(index of the button, or -1 closed / Esc)
void gui_ask(gui_win_t *owner, const char *title, const char *text, const char *const buttons[], int nbuttons,
             void (*done)(int button, void *ctx), void *ctx);
void gui_ask_placed(gui_win_t *owner, const char *title, const char *text, const char *const buttons[], int nbuttons,
                    void (*done)(int button, void *ctx), void *ctx);       // ... reopening where it was last (About)
// One line of text: done(text, or NULL if cancelled)
void gui_input(gui_win_t *owner, const char *title, const char *prompt, const char *initial,
               void (*done)(const char *text, void *ctx), void *ctx);
// A new password, typed twice in hidden boxes (they must match): done(the
// password, "" if both were left empty, or NULL if cancelled). The text is
// cleared from the dialog when it closes.
void gui_password(gui_win_t *owner, const char *title, const char *text,
                  void (*done)(const char *password, void *ctx), void *ctx);
// Open / Save as: done(full path, or NULL). 'folder' to start in (NULL: the
// last one used); 'name' suggested (save); 'pattern' such as "*.txt" or NULL.
void gui_file_dialog(gui_win_t *owner, bool save, const char *folder, const char *name, const char *pattern,
                     void (*done)(const char *path, void *ctx), void *ctx);
void gui_file_dialog_hint(const char *text);        // a line about the file types, for the next dialog

// A menu at a screen position, for menu bars and right-clicks: items like
// "Save\tCtrl+S"; "-" is a dividing line; a leading '!' greys one out.
// chosen(index, or -1 if it was closed)
void gui_menu(gui_win_t *owner, int x, int y, const char *const items[], int n,
              void (*chosen)(int item, void *ctx), void *ctx);
// The menu just opened came from the keyboard: highlight its first item, and
// Left / Right close it and call side(-1 / +1) (the menu bar's neighbours)
void gui_menu_keyboard(void (*side)(int dir));

// One pop-up at a time above the windows (menus). Events come in its own
// coordinates; a click outside closes it (and closed() is called).
typedef struct {
    void (*paint)(gfx_surf_t *s, void *ctx);
    void (*event)(const gui_event_t *e, void *ctx);
    void (*closed)(void *ctx);
} gui_popup_ops_t;
bool gui_popup_open(gui_win_t *owner, gfx_rect_t r, const gui_popup_ops_t *ops, void *ctx);
void gui_popup_close(void);
void gui_popup_redraw(void);

// Coordinates: a window's inside to the screen; where the pointer is
void gui_client_to_screen(const gui_win_t *w, int cx, int cy, int *sx, int *sy);
void gui_mouse_pos(int *x, int *y);

// Folder listings (gui_dialogs.c), for Files and the file dialogs. Paths use
// '/' ("/thumb1/docs"); folders come first.
typedef struct { uint32_t name; uint32_t size; uint16_t date, time; uint8_t attr; } gui_dirent_t;
typedef struct {
    gui_dirent_t *e;
    char         *names;
    int           n, cap;
    uint32_t      used, names_cap;
} gui_dir_t;
enum { GUI_SORT_NAME, GUI_SORT_SIZE, GUI_SORT_DATE };
bool gui_dir_load(gui_dir_t *d, const char *path, const char *pattern, int sort, bool reverse);
void gui_dir_free(gui_dir_t *d);
static inline const char *gui_dir_name(const gui_dir_t *d, int i) { return d->names + d->e[i].name; }
bool gui_path_join(char *out, int n, const char *folder, const char *name);
void gui_path_up(char *path);                       // "/a/b" -> "/a"; "/" stays
void gui_path_show(char *out, int n, const char *path);     // for people: "\a\b"
const char *gui_path_ext(const char *path);         // ".txt" (or "")
void gui_size_text(char *out, int n, uint32_t bytes);       // "1.5 MB"

// Shared clipboard (text)
void gui_clip_set(const char *text, int len);
const char *gui_clip_get(int *len);         // NULL if empty
uint32_t gui_clip_version(void);            // goes up with each gui_clip_set()

// Typing: the character a key makes (0 if none: arrows, Enter, F keys...)
char gui_key_char(uint8_t key, uint8_t mods);

// Run a console command in the Terminal (shows the Terminal): "run x.bin"
void gui_term_command(const char *cmd);
void gui_term_type(const char *cmd);        // the same, leaving the Terminal as it is
// Run a program from the card: desktop ones (.binx) without the Terminal
void gui_run_program(const char *path);

// Pictures (gui_image.c): PNG, JPEG and BMP decoded to RGB332, shrunk to fit
// max_w x max_h (never enlarged). Returns NULL, or what went wrong.
typedef struct { uint8_t *px; int w, h, src_w, src_h; const char *kind; } gui_pic_t;
const char *gui_image_load(const char *path, int max_w, int max_h, gui_pic_t *pic,
                           bool (*progress)(int pct, void *ctx), void *ctx);
void gui_pic_free(gui_pic_t *pic);
bool gui_image_type(const char *path);              // .png .jpg .jpeg .bmp
const char *gui_bmp_save(const char *path, const uint8_t *px, int w, int h);    // 8-bit BMP
const char *gui_png_save(const char *path, const uint8_t *px, int w, int h);    // 8-bit PNG

// During long work in an event handler (decoding): keep the pointer moving,
// the screen updating and music playing. True if Esc was pressed (cancel).
bool gui_busy(void);
uint32_t gui_pool_used(void);
uint32_t gui_pool_size(void);

// Apps
void gui_viewer_open(const char *path);
void gui_paint_open(const char *path);
void gui_sysmon_open(void);
void gui_hwinfo_open(void);
void gui_fwupdate_open(void);         // Firmware Update (gui_fwupdate.c)
void gui_programs_open(void);           // \shredx\*.binx as icons
void gui_media_open(const char *path);  // Media Player (path: a .mp3/.wav to play, or NULL)
void gui_settings_open(void);           // Settings
void gui_settings_trial_task(void);     // a new PSRAM speed on trial: asks to keep it
void gui_calc_open(void);               // Calculator (decimal, hex, binary)
void gui_hexedit_open(const char *path); // Hex editor (path: a file to open, or NULL)
bool gui_inside(void);                      // inside shredx's own code now (gui_task on its stack)
void gui_ai_open(void);                     // AI (gui_ai.c): Groq's language models
bool gui_ai_handle(const char *line, void (*idle)(void));  // 'ai' and 'ai QUESTION' at the prompt
void gui_files_open(const char *folder);
void gui_desktop_add(const char *label, const char *target);   // a shortcut on the desktop (a path, or @doom / @nes)
void gui_programs_label(const char *file, char *out, int n);
// A program's own icon (NAME.icn beside it), 16 or 32 square; NULL: none
const uint8_t *gui_program_icon(const char *path, int size);
void gui_program_icons_forget(void);   // "Mines" for mines.binx (as Programs shows it)
void gui_programs_flash(bool doom);         // Doom / the NES emulator: asks, then the board restarts into it
void gui_notepad_open(const char *path);    // NULL: a new, empty one
void gui_wordpad_open(const char *path);    // documents with formatting (.rtf); NULL: a new one
void gui_open_file(const char *path);       // the right app for the file (Files' double-click)

// ---- For shred OS ----
bool gui_running(void);
void gui_task(void);                        // idle loop (core 0)
bool gui_handle(const char *line);          // 'shredx', 'shredx off'
// 'shutdown': close every window (as their close buttons would), running
// idle() meanwhile. NULL if they all closed, else the title of one that
// wouldn't (unsaved changes: it's now asking).
const char *gui_close_all(void (*idle)(void));

// Apps (gui_term.c ...)
void gui_term_open(void);
void gui_term_prepare(void);                // created hidden (shredx starting)
void gui_term_task(void);
void gui_term_stop(void);

#endif // GUI_H_INCLUDED
