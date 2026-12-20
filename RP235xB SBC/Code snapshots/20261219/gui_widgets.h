#ifndef GUI_WIDGETS_H
#define GUI_WIDGETS_H

// shredx widgets: buttons, labels, one-line text boxes, lists with columns
// and a scroll bar, and a menu bar. A window keeps them in a form (gw_form_t):
// its paint calls gw_form_paint() and its event handler gw_form_event(),
// which handles the mouse, keys and focus (Tab moves it) for them.

#include <stdbool.h>
#include <stdint.h>
#include "gui.h"

#define GW_MAX          48
#define GW_TEXT_MAX     256

enum { GW_LABEL, GW_BUTTON, GW_TEXT, GW_LIST, GW_MENUBAR };

typedef struct gw gw_t;
typedef struct gw_form gw_form_t;

// A list's columns: title, width (the last one takes what's left), right-aligned
typedef struct { const char *title; int width; bool right; } gw_col_t;

struct gw {
    int         type;
    gfx_rect_t  r;                  // inside the window
    gw_form_t  *form;
    bool        visible, enabled;
    char        text[GW_TEXT_MAX];  // label / button caption / text box contents
    const uint8_t *icon16;          // button icon
    bool        primary;            // button: filled in the accent color (the default for Enter)
    bool        flat;               // button: no outline until hovered (toolbars)
    bool        checkbox, checked;  // button: a box to tick with its caption beside it (a click flips checked, then on_click)
    void      (*on_click)(gw_t *g);                 // button; list: Enter / double-click
    void      (*on_change)(gw_t *g);                // text changed; list selection changed
    void       *user;
    // text box
    int         len, cur, anchor, scroll;           // anchor: other end of the selection
    bool        password;
    // list
    int         rows, top, focus_row;
    uint8_t    *sel;                                // a byte per row (rows_max)
    int         rows_max;
    int         ncols;
    gw_col_t    cols[4];
    // cell text for (row, col); *icon set for col 0 if it has one
    const char *(*cell)(gw_t *g, int row, int col, const uint8_t **icon);
    void      (*on_header)(gw_t *g, int col);       // a column title clicked (sort)
    void      (*on_menu)(gw_t *g, int row, int sx, int sy);   // right-click (row -1: empty space)
    bool        multi;                              // more than one row can be selected
    bool        thumb_drag;
    int         thumb_off;
    // menu bar
    const char *const *menus;                       // titles
    int         nmenus;
    void      (*on_menubar)(gw_t *g, int menu, int sx, int sy);   // open menu 'menu' at (sx, sy)
    int         menu_open;
};

struct gw_form {
    gui_win_t  *win;
    gw_t       *g[GW_MAX];
    int         n;
    gw_t       *focus, *capture, *hot;
    uint8_t     bg;
};

void gw_form_init(gw_form_t *f, gui_win_t *win);
gw_t *gw_add(gw_form_t *f, int type, int x, int y, int w, int h, const char *text);
void gw_form_paint(gw_form_t *f);
bool gw_form_event(gw_form_t *f, const gui_event_t *e);    // true: a widget took it
void gw_redraw(gw_t *g);                                    // draw one again (after a change)
void gw_focus(gw_t *g);
void gw_set_text(gw_t *g, const char *text);

// Lists
bool gw_list_setup(gw_t *g, int rows_max);                 // room for selection marks
void gw_list_set_rows(gw_t *g, int rows);                  // (clears the selection)
int  gw_list_selected(gw_t *g);                             // the focused row if selected, else the first; -1
int  gw_list_count_selected(gw_t *g);
void gw_list_select(gw_t *g, int row, bool only);
bool gw_menubar_key(gw_form_t *f, uint8_t key, uint8_t mods);  // Alt + a menu's first letter opens it
void gw_list_show(gw_t *g, int row);                        // scroll so the row is visible
int  gw_list_visible_rows(gw_t *g);

// Scroll bars (also used by Notepad): a vertical bar at x, y, h for 'total'
// lines with 'shown' visible from 'top'
#define GW_SCROLL_W  14
void gw_vscroll_paint(gfx_surf_t *s, int x, int y, int h, int total, int shown, int top);
// What a click at local y does: -1 line up, +1 down, -2 page up, +2 page down,
// 0 on the thumb (thumb_off: how far into the thumb)
int  gw_vscroll_hit(int y, int h, int total, int shown, int top, int *thumb_off);
int  gw_vscroll_drag(int y, int h, int total, int shown, int thumb_off);   // top for a thumb at y
// The same across (x, w along the bar)
void gw_hscroll_paint(gfx_surf_t *s, int x, int y, int w, int total, int shown, int left);
int  gw_hscroll_hit(int x, int w, int total, int shown, int left, int *thumb_off);
int  gw_hscroll_drag(int x, int w, int total, int shown, int thumb_off);

#endif // GUI_WIDGETS_H
