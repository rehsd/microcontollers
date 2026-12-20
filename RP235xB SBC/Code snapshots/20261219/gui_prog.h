#ifndef GUI_PROG_H_INCLUDED
#define GUI_PROG_H_INCLUDED

// shredx windows for SD-card programs (shredos.h, version 8). app.c puts
// these in the program interface table.

#include <stdbool.h>
#include <stdint.h>
#include "shredos.h"
#include "gui.h"

void gui_prog_set_idle(void (*fn)(void));   // what to run while a program waits for events
void gui_prog_begin(int task);              // program 'task' (app.c) is starting
void gui_prog_end(int task);                // it has ended: close its windows
int  gui_prog_owner(const gui_win_t *w);    // the program a window belongs to (-1: none)

bool gprog_gui_running(void);
int gprog_win_open(const char *title, int width, int height, uint32_t flags);
void gprog_win_close(int win);
void gprog_win_title(int win, const char *title);
void gprog_win_icon(int win, const uint8_t *icon16);
bool gprog_win_surface(int win, shred_gfx_t *s);
void gprog_win_update(int win, int x, int y, int width, int height);
bool gprog_win_event(shred_wevent_t *ev, int timeout_ms);
void gprog_win_menu(int win, int x, int y, const char *const items[], int n);
void gprog_win_message(int win, const char *title, const char *text);
void gprog_win_resize(int win, int width, int height);
void gprog_draw_fill(int win, int x, int y, int w, int h, uint8_t c);
void gprog_draw_frame(int win, int x, int y, int w, int h, uint8_t c);
void gprog_draw_line(int win, int x0, int y0, int x1, int y1, uint8_t c);
int gprog_draw_text(int win, int x, int y, int font, const char *text, uint8_t color, int max_w);
int gprog_text_width(int font, const char *text);
int gprog_font_height(int font);
void gprog_draw_button(int win, int x, int y, int w, int h, const char *label, uint32_t look);
void gprog_clip_set(const char *text, int len);
int gprog_clip_get(char *buf, int size);

#endif // GUI_PROG_H_INCLUDED
