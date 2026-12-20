#ifndef GFX_H
#define GFX_H

// Drawing for the GUI (gui.c and its apps): rectangles, lines, text in bitmap
// fonts and icons, on RGB332 surfaces (one byte per pixel, as the HDMI
// screen). Everything is clipped to the surface; gfx_sub() makes a surface
// that is a window onto part of another (a window's inside, a widget), so
// drawing into it can't spill out.

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t *px;            // top-left pixel
    int      w, h;
    int      stride;        // bytes from one row to the next
} gfx_surf_t;

typedef struct { int x, y, w, h; } gfx_rect_t;

// Bitmap fonts: up to 16 pixels wide, one uint16_t per row (most significant
// bit = leftmost pixel), or up to 32 with rows32 (one uint32_t per row, rows
// NULL). 'fixed' > 0: every character that wide; else adv[].
typedef struct gfx_font {
    uint8_t  h;             // line height
    uint8_t  baseline;      // rows above the baseline
    uint8_t  first, count;  // characters first .. first + count - 1
    uint8_t  fixed;
    const uint8_t  *adv;
    const uint16_t *rows;   // count * h
    const uint32_t *rows32; // (wide fonts, instead of rows)
} gfx_font_t;

extern const gfx_font_t font_ui;        // DejaVu Sans 11 px: the UI
extern const gfx_font_t font_ui_bold;   // titles
extern const gfx_font_t font_term;      // Spleen 6x12: the Terminal
// Larger ones, for programs (gfx_fonts.c): DejaVu Sans, Bold and Mono
extern const gfx_font_t font_ui14, font_ui14_bold, font_mono14;
extern const gfx_font_t font_ui17, font_ui17_bold, font_mono17;
extern const gfx_font_t font_ui20, font_ui20_bold, font_mono20;

#define GFX_KEY     0xE3                // icons: this color is see-through
#define GFX_NONE    (-1)                // gfx_text background: leave as is

// Icons: 32x32 for the desktop, 16x16 for menus and the taskbar
extern const uint8_t icon_terminal32[], icon_terminal16[];
extern const uint8_t icon_folder32[], icon_folder16[];
extern const uint8_t icon_notepad32[], icon_notepad16[];
extern const uint8_t icon_wordpad32[], icon_wordpad16[];
extern const uint8_t icon_sysmon32[], icon_sysmon16[];
extern const uint8_t icon_taskmgr32[], icon_taskmgr16[];
extern const uint8_t icon_paint32[], icon_paint16[];
extern const uint8_t icon_image32[], icon_image16[];
extern const uint8_t icon_about32[], icon_about16[];
extern const uint8_t icon_help32[], icon_help16[];
extern const uint8_t icon_settings32[], icon_settings16[];
extern const uint8_t icon_power32[], icon_power16[];
extern const uint8_t icon_logo32[], icon_logo16[];
extern const uint8_t icon_hardware32[], icon_hardware16[], icon_programs32[], icon_programs16[], icon_app16[], icon_app32[];
extern const uint8_t icon_media32[], icon_media16[], icon_play16[], icon_pause16[], icon_stop16[];
extern const uint8_t icon_nes32[], icon_doom32[], icon_nes16[], icon_doom16[];     // Programs: the NES emulator and Doom (flash images)
extern const uint8_t icon_calc32[], icon_calc16[];
extern const uint8_t icon_hexedit32[], icon_hexedit16[];
extern const uint8_t icon_ai32[], icon_ai16[];

// Toolbar icons, 16x16
extern const uint8_t icon_back16[], icon_up16[], icon_newfolder16[], icon_copy16[], icon_cut16[], icon_paste16[], icon_rename16[], icon_delete16[], icon_prev16[], icon_next16[];
extern const uint8_t icon_zoom16[], icon_save16[], icon_pencil16[], icon_brush16[], icon_line16[], icon_rect16[], icon_ellipse16[], icon_fill16[], icon_eraser16[], icon_picker16[];

static inline gfx_rect_t gfx_rect(int x, int y, int w, int h) { gfx_rect_t r = { x, y, w, h }; return r; }
bool gfx_rect_clip(gfx_rect_t *r, gfx_rect_t bounds);   // r = r within bounds; false if nothing left
bool gfx_rect_overlap(gfx_rect_t a, gfx_rect_t b);
gfx_rect_t gfx_rect_union(gfx_rect_t a, gfx_rect_t b);
static inline bool gfx_rect_has(gfx_rect_t r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

gfx_surf_t gfx_sub(const gfx_surf_t *s, int x, int y, int w, int h);

void gfx_fill(const gfx_surf_t *s, int x, int y, int w, int h, uint8_t c);
void gfx_hline(const gfx_surf_t *s, int x, int y, int w, uint8_t c);
void gfx_vline(const gfx_surf_t *s, int x, int y, int h, uint8_t c);
void gfx_frame(const gfx_surf_t *s, int x, int y, int w, int h, uint8_t c);     // 1-pixel outline
void gfx_line(const gfx_surf_t *s, int x0, int y0, int x1, int y1, uint8_t c);
void gfx_pixel(const gfx_surf_t *s, int x, int y, uint8_t c);

// Copy w x h pixels from src (sx, sy) to dst (dx, dy); with a key, pixels of
// that color are skipped
void gfx_blit(const gfx_surf_t *dst, int dx, int dy, const gfx_surf_t *src, int sx, int sy, int w, int h);
void gfx_icon(const gfx_surf_t *dst, int x, int y, const uint8_t *icon, int size);
void gfx_icon_tint(const gfx_surf_t *dst, int x, int y, const uint8_t *icon, int size, uint8_t tint);   // a selected look

// Text: x, y = top-left of the line. bg = GFX_NONE draws only the letters.
// Returns the width drawn. Stops at '\0' or max_w pixels (if > 0), and then
// ends with "..." if the text didn't fit.
int gfx_text(const gfx_surf_t *s, int x, int y, const gfx_font_t *f, const char *t, uint8_t fg, int bg, int max_w);
int gfx_text_width(const gfx_font_t *f, const char *t);
int gfx_char_width(const gfx_font_t *f, char c);

#endif // GFX_H
