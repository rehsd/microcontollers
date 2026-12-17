// Drawing on RGB332 surfaces for the GUI. See gfx.h.

#include <string.h>
#include <stdlib.h>
#include "gfx.h"

bool gfx_rect_clip(gfx_rect_t *r, gfx_rect_t b) {
    int x0 = r->x > b.x ? r->x : b.x;
    int y0 = r->y > b.y ? r->y : b.y;
    int x1 = (r->x + r->w < b.x + b.w) ? r->x + r->w : b.x + b.w;
    int y1 = (r->y + r->h < b.y + b.h) ? r->y + r->h : b.y + b.h;
    if (x1 <= x0 || y1 <= y0) { r->w = r->h = 0; return false; }
    r->x = x0; r->y = y0; r->w = x1 - x0; r->h = y1 - y0;
    return true;
}

bool gfx_rect_overlap(gfx_rect_t a, gfx_rect_t b) {
    return a.w > 0 && a.h > 0 && b.w > 0 && b.h > 0 &&
           a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

gfx_rect_t gfx_rect_union(gfx_rect_t a, gfx_rect_t b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int x1 = (a.x + a.w > b.x + b.w) ? a.x + a.w : b.x + b.w;
    int y1 = (a.y + a.h > b.y + b.h) ? a.y + a.h : b.y + b.h;
    return gfx_rect(x0, y0, x1 - x0, y1 - y0);
}

gfx_surf_t gfx_sub(const gfx_surf_t *s, int x, int y, int w, int h) {
    gfx_rect_t r = gfx_rect(x, y, w, h);
    gfx_surf_t o = { s->px, 0, 0, s->stride };
    if (!gfx_rect_clip(&r, gfx_rect(0, 0, s->w, s->h))) return o;
    o.px = s->px + r.y * s->stride + r.x;
    o.w = r.w;
    o.h = r.h;
    return o;
}

void gfx_fill(const gfx_surf_t *s, int x, int y, int w, int h, uint8_t c) {
    gfx_rect_t r = gfx_rect(x, y, w, h);
    if (!gfx_rect_clip(&r, gfx_rect(0, 0, s->w, s->h))) return;
    uint8_t *p = s->px + r.y * s->stride + r.x;
    for (int i = 0; i < r.h; i++, p += s->stride) memset(p, c, (size_t)r.w);
}

void gfx_hline(const gfx_surf_t *s, int x, int y, int w, uint8_t c) { gfx_fill(s, x, y, w, 1, c); }
void gfx_vline(const gfx_surf_t *s, int x, int y, int h, uint8_t c) { gfx_fill(s, x, y, 1, h, c); }

void gfx_frame(const gfx_surf_t *s, int x, int y, int w, int h, uint8_t c) {
    if (w <= 0 || h <= 0) return;
    gfx_hline(s, x, y, w, c);
    gfx_hline(s, x, y + h - 1, w, c);
    gfx_vline(s, x, y, h, c);
    gfx_vline(s, x + w - 1, y, h, c);
}

void gfx_pixel(const gfx_surf_t *s, int x, int y, uint8_t c) {
    if ((unsigned)x < (unsigned)s->w && (unsigned)y < (unsigned)s->h) s->px[y * s->stride + x] = c;
}

void gfx_line(const gfx_surf_t *s, int x0, int y0, int x1, int y1, uint8_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        gfx_pixel(s, x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void gfx_blit(const gfx_surf_t *dst, int dx, int dy, const gfx_surf_t *src, int sx, int sy, int w, int h) {
    // Clip against the source, then the destination
    if (sx < 0) { dx -= sx; w += sx; sx = 0; }
    if (sy < 0) { dy -= sy; h += sy; sy = 0; }
    if (sx + w > src->w) w = src->w - sx;
    if (sy + h > src->h) h = src->h - sy;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (dx + w > dst->w) w = dst->w - dx;
    if (dy + h > dst->h) h = dst->h - dy;
    if (w <= 0 || h <= 0) return;
    const uint8_t *sp = src->px + sy * src->stride + sx;
    uint8_t *dp = dst->px + dy * dst->stride + dx;
    for (int i = 0; i < h; i++, sp += src->stride, dp += dst->stride) memcpy(dp, sp, (size_t)w);
}

static void icon_draw(const gfx_surf_t *dst, int x, int y, const uint8_t *icon, int size, int tint) {
    for (int r = 0; r < size; r++) {
        int py = y + r;
        if ((unsigned)py >= (unsigned)dst->h) continue;
        const uint8_t *ip = icon + r * size;
        uint8_t *dp = dst->px + py * dst->stride;
        for (int c = 0; c < size; c++) {
            int px = x + c;
            if ((unsigned)px >= (unsigned)dst->w || ip[c] == GFX_KEY) continue;
            // Selected: every other pixel in the highlight color (a see-through look)
            dp[px] = (tint >= 0 && ((r + c) & 1)) ? (uint8_t)tint : ip[c];
        }
    }
}

void gfx_icon(const gfx_surf_t *dst, int x, int y, const uint8_t *icon, int size) { icon_draw(dst, x, y, icon, size, -1); }
void gfx_icon_tint(const gfx_surf_t *dst, int x, int y, const uint8_t *icon, int size, uint8_t tint) { icon_draw(dst, x, y, icon, size, tint); }

int gfx_char_width(const gfx_font_t *f, char c) {
    unsigned i = (unsigned char)c - f->first;
    if (i >= f->count) i = '?' - f->first;
    return f->fixed ? f->fixed : f->adv[i];
}

int gfx_text_width(const gfx_font_t *f, const char *t) {
    int w = 0;
    while (*t) w += gfx_char_width(f, *t++);
    return w;
}

static int draw_char(const gfx_surf_t *s, int x, int y, const gfx_font_t *f, char c, uint8_t fg, int bg) {
    unsigned i = (unsigned char)c - f->first;
    if (i >= f->count) i = '?' - f->first;
    int w = f->fixed ? f->fixed : f->adv[i];
    const uint16_t *rows = f->rows ? f->rows + i * f->h : NULL;
    const uint32_t *rows32 = f->rows32 ? f->rows32 + i * f->h : NULL;
    int wmax = rows32 ? 32 : 16;
    for (int r = 0; r < f->h; r++) {
        int py = y + r;
        if ((unsigned)py >= (unsigned)s->h) continue;
        uint32_t bits = rows32 ? rows32[r] : (uint32_t)rows[r] << 16;
        uint8_t *dp = s->px + py * s->stride;
        for (int b = 0; b < wmax; b++) {                   // (ink can hang a pixel past the advance)
            int px = x + b;
            if ((unsigned)px >= (unsigned)s->w) continue;
            if (bits & (0x80000000u >> b)) dp[px] = fg;
            else if (bg >= 0 && b < w) dp[px] = (uint8_t)bg;
        }
    }
    return w;
}

int gfx_text(const gfx_surf_t *s, int x, int y, const gfx_font_t *f, const char *t, uint8_t fg, int bg, int max_w) {
    int x0 = x;
    if (max_w > 0 && gfx_text_width(f, t) > max_w) {        // shorten with "..."
        int dots = 3 * gfx_char_width(f, '.');
        while (*t && (x - x0) + gfx_char_width(f, *t) <= max_w - dots) x += draw_char(s, x, y, f, *t++, fg, bg);
        for (int i = 0; i < 3; i++) x += draw_char(s, x, y, f, '.', fg, bg);
        return x - x0;
    }
    while (*t) x += draw_char(s, x, y, f, *t++, fg, bg);
    return x - x0;
}
