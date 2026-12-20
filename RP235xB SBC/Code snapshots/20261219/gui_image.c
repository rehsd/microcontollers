// shredx pictures: PNG (PNGdec), JPEG (TJpgDec), GIF and BMP files decoded into
// RGB332 pictures for the image viewer and Paint. Rows from the decoder are
// shrunk (each output pixel the average of the source pixels it covers) and
// dithered (Floyd-Steinberg) to the screen's 256 colors.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "gui.h"
#include "pngdec_cfg.h"
#include "tjpgd.h"
#include "pjpeg.h"
#include "zlib.h"                   // crc32, adler32 (PNGdec's zlib)
#ifndef GUI_HOST
#include "pico/platform/sections.h"
#define IMG_PSRAM __uninitialized_psram("gui_image")   // internal RAM is scarce
#else
#define IMG_PSRAM
#endif

#define SRC_MAX_W   8192
#define JPEG_BAND_MAX_W 4096

typedef struct {
    int src_w, src_h, out_w, out_h;
    uint8_t *out;
    uint32_t *acc;                  // out_w * 3: sums for the output row
    uint16_t *col_n;                // source columns in each output column
    uint8_t *row;                   // out_w * 3: finished output row
    int16_t *err[2];                // (out_w + 2) * 3 each
    int err_row, cur_dy, rows_in, rows_done;
    bool (*progress)(int pct, void *ctx);
    void *ctx;
    bool cancelled;
} sink_t;

// ---------------------------------------------------------------------------
// Shrinking and dithering
// ---------------------------------------------------------------------------

// HDMI levels: red and green show as 0..224 in steps of 32, blue 0..192 in
// steps of 64 (as image.c). Scale to those, then spread the rounding error.
static void emit(sink_t *k, int dy) {
    if (dy < 0 || dy >= k->out_h) return;
    int16_t *cur = k->err[k->err_row], *nxt = k->err[k->err_row ^ 1];
    memset(nxt, 0, sizeof(int16_t) * (size_t)(k->out_w + 2) * 3);
    uint8_t *dst = k->out + dy * k->out_w;
    for (int x = 0; x < k->out_w; x++) {
        int q[3];
        for (int c = 0; c < 3; c++) {
            int stepv = c == 2 ? 64 : 32, maxl = c == 2 ? 3 : 7, top = c == 2 ? 192 : 224;
            // (rounded, so the screen's own colors come through exactly: a saved picture reopens unchanged)
            int v = (k->row[x * 3 + c] * top + 127) / 255 + cur[(x + 1) * 3 + c] / 16;
            int l = (v + stepv / 2) / stepv;
            if (l < 0) l = 0; else if (l > maxl) l = maxl;
            q[c] = l;
            int e = v - l * stepv;
            cur[(x + 2) * 3 + c] += (int16_t)(e * 7);
            nxt[x * 3 + c]       += (int16_t)(e * 3);
            nxt[(x + 1) * 3 + c] += (int16_t)(e * 5);
            nxt[(x + 2) * 3 + c] += (int16_t)(e * 1);
        }
        dst[x] = (uint8_t)(q[0] << 5 | q[1] << 2 | q[2]);
    }
    k->err_row ^= 1;
}

static void flush_row(sink_t *k) {
    if (!k->rows_in) return;
    for (int x = 0; x < k->out_w; x++) {
        uint32_t n = (uint32_t)k->col_n[x] * (uint32_t)k->rows_in;
        for (int c = 0; c < 3; c++) {
            k->row[x * 3 + c] = (uint8_t)(n ? k->acc[x * 3 + c] / n : 0);
            k->acc[x * 3 + c] = 0;
        }
    }
    emit(k, k->cur_dy);
    k->rows_in = 0;
}

// One source row, 8-bit RGB
static bool sink_row(sink_t *k, int y, const uint8_t *rgb) {
    if (k->cancelled) return false;
    int dy = (int)((int64_t)y * k->out_h / k->src_h);
    if (dy != k->cur_dy) { flush_row(k); k->cur_dy = dy; }
    int dx_prev = -1;
    uint32_t *a = NULL;
    for (int x = 0; x < k->src_w; x++, rgb += 3) {
        int dx = (int)((int64_t)x * k->out_w / k->src_w);
        if (dx != dx_prev) { a = k->acc + dx * 3; dx_prev = dx; }
        a[0] += rgb[0]; a[1] += rgb[1]; a[2] += rgb[2];
    }
    k->rows_in++;
    if (y == k->src_h - 1) flush_row(k);
    k->rows_done = y + 1;
    if ((y & 15) == 0 && k->progress && !k->progress(k->rows_done * 100 / k->src_h, k->ctx)) k->cancelled = true;
    return !k->cancelled;
}

// The output size: fits max_w x max_h keeping the shape, never enlarged
static void fit(int sw, int sh, int max_w, int max_h, int *ow, int *oh) {
    if (sw <= max_w && sh <= max_h) { *ow = sw; *oh = sh; return; }
    if ((int64_t)sw * max_h >= (int64_t)sh * max_w) { *ow = max_w; *oh = (int)((int64_t)sh * max_w / sw); }
    else { *oh = max_h; *ow = (int)((int64_t)sw * max_h / sh); }
    if (*ow < 1) *ow = 1;
    if (*oh < 1) *oh = 1;
}

static bool sink_open(sink_t *k, int sw, int sh, int max_w, int max_h) {
    k->src_w = sw;
    k->src_h = sh;
    fit(sw, sh, max_w, max_h, &k->out_w, &k->out_h);
    k->out = gui_alloc((uint32_t)(k->out_w * k->out_h));
    k->acc = gui_alloc((uint32_t)k->out_w * 3 * 4);
    k->col_n = gui_alloc((uint32_t)k->out_w * 2);
    k->row = gui_alloc((uint32_t)k->out_w * 3);
    k->err[0] = gui_alloc((uint32_t)(k->out_w + 2) * 3 * 2);
    k->err[1] = gui_alloc((uint32_t)(k->out_w + 2) * 3 * 2);
    if (!k->out || !k->acc || !k->col_n || !k->row || !k->err[0] || !k->err[1]) return false;
    memset(k->acc, 0, (size_t)k->out_w * 3 * 4);
    memset(k->col_n, 0, (size_t)k->out_w * 2);
    for (int x = 0; x < sw; x++) k->col_n[(int64_t)x * k->out_w / sw]++;
    memset(k->err[0], 0, (size_t)(k->out_w + 2) * 3 * 2);
    memset(k->out, 0, (size_t)(k->out_w * k->out_h));
    return true;
}

static void sink_close(sink_t *k, bool keep_out) {
    gui_free(k->acc); gui_free(k->col_n); gui_free(k->row); gui_free(k->err[0]); gui_free(k->err[1]);
    if (!keep_out) { gui_free(k->out); k->out = NULL; }
}

// ---------------------------------------------------------------------------
// PNG
// ---------------------------------------------------------------------------

typedef struct { sink_t *k; uint16_t *line565; uint8_t *line; } png_ctx_t;

static int32_t png_read(PNGFILE *pf, uint8_t *buf, int32_t len) {
    UINT got = 0;
    if (f_read((FIL *)pf->fHandle, buf, (UINT)len, &got) != FR_OK) return 0;
    pf->iPos += (int32_t)got;
    return (int32_t)got;
}

static int32_t png_seek(PNGFILE *pf, int32_t pos) {
    if (f_lseek((FIL *)pf->fHandle, (FSIZE_t)pos) != FR_OK) return -1;
    pf->iPos = pos;
    return pos;
}

static inline uint8_t over_white(int v, int a) { return (uint8_t)((v * a + 255 * (255 - a) + 127) / 255); }

// The common kinds (8-bit color, any palette) straight to 8-bit RGB, so colors
// come through exactly; others by way of PNGdec's RGB565
static bool png_direct(PNGDRAW *d, uint8_t *o) {
    const uint8_t *s = d->pPixels;
    int w = d->iWidth;
    switch (d->iPixelType) {
        case PNG_PIXEL_INDEXED: {
            int bits = d->iBpp;
            if (bits != 1 && bits != 2 && bits != 4 && bits != 8) return false;
            for (int x = 0; x < w; x++) {
                int i = bits == 8 ? s[x] : (s[(x * bits) >> 3] >> (8 - bits - ((x * bits) & 7))) & ((1 << bits) - 1);
                const uint8_t *p = d->pPalette + i * 3;
                int a = d->iHasAlpha ? d->pPalette[768 + i] : 255;
                *o++ = over_white(p[0], a); *o++ = over_white(p[1], a); *o++ = over_white(p[2], a);
            }
            return true;
        }
        case PNG_PIXEL_TRUECOLOR:
            if (d->iBpp != 8 && d->iBpp != 24) return false;
            memcpy(o, s, (size_t)w * 3);
            return true;
        case PNG_PIXEL_TRUECOLOR_ALPHA:
            if (d->iBpp != 8 && d->iBpp != 32) return false;
            for (int x = 0; x < w; x++, s += 4) { *o++ = over_white(s[0], s[3]); *o++ = over_white(s[1], s[3]); *o++ = over_white(s[2], s[3]); }
            return true;
        case PNG_PIXEL_GRAYSCALE:
            if (d->iBpp != 8) return false;
            for (int x = 0; x < w; x++) { *o++ = s[x]; *o++ = s[x]; *o++ = s[x]; }
            return true;
        case PNG_PIXEL_GRAY_ALPHA:
            if (d->iBpp != 8 && d->iBpp != 16) return false;
            for (int x = 0; x < w; x++, s += 2) { uint8_t g = over_white(s[0], s[1]); *o++ = g; *o++ = g; *o++ = g; }
            return true;
    }
    return false;
}

static int png_draw(PNGDRAW *d) {
    png_ctx_t *c = d->pUser;
    if (png_direct(d, c->line)) return sink_row(c->k, d->y, c->line) ? 1 : 0;
    PNGRGB565(d, c->line565, PNG_RGB565_LITTLE_ENDIAN, 0xFFFFFF, d->iHasAlpha);     // see-through over white
    uint8_t *o = c->line;
    for (int x = 0; x < c->k->src_w; x++) {
        uint16_t p = c->line565[x];
        *o++ = (uint8_t)((p >> 8 & 0xF8) | p >> 13);
        *o++ = (uint8_t)((p >> 3 & 0xFC) | (p >> 9 & 3));
        *o++ = (uint8_t)((p << 3 & 0xF8) | (p >> 2 & 7));
    }
    return sink_row(c->k, d->y, c->line) ? 1 : 0;
}

static const char *load_png(FIL *f, sink_t *k, int max_w, int max_h, int *sw, int *sh) {
    PNGIMAGE *p = gui_alloc(sizeof(PNGIMAGE));
    if (!p) return "Not enough memory to open it.";
    memset(p, 0, offsetof(PNGIMAGE, ucZLIB));
    p->pfnRead = png_read;
    p->pfnSeek = png_seek;
    p->pfnDraw = png_draw;
    p->PNGFile.fHandle = f;
    p->PNGFile.iSize = (int32_t)f_size(f);
    const char *err = NULL;
    png_ctx_t c = { k, NULL, NULL };
    if (PNGInit(p) != PNG_SUCCESS) { err = p->iError == PNG_UNSUPPORTED_FEATURE ? "Interlaced and 16-bit PNGs aren't supported." : "It isn't a PNG file it can read."; goto out; }
    *sw = p->iWidth;
    *sh = p->iHeight;
    if (*sw > SRC_MAX_W) { err = "It's too wide (8192 pixels at most)."; goto out; }
    c.line565 = gui_alloc((uint32_t)*sw * 2);
    c.line = gui_alloc((uint32_t)*sw * 3);
    if (!c.line565 || !c.line || !sink_open(k, *sw, *sh, max_w, max_h)) { err = "Not enough memory to open it."; goto out; }
    if (DecodePNG(p, &c, 0) != PNG_SUCCESS && !k->cancelled) err = "The file is damaged.";
out:
    gui_free(c.line565);
    gui_free(c.line);
    gui_free(p);
    return err;
}

// ---------------------------------------------------------------------------
// JPEG
// ---------------------------------------------------------------------------

typedef struct { FIL *f; sink_t *k; uint8_t *band; int bw, bh, band_y; } jpg_ctx_t;

static size_t jpg_in(JDEC *jd, uint8_t *buf, size_t n) {
    jpg_ctx_t *c = jd->device;
    UINT got = 0;
    if (buf) { f_read(c->f, buf, (UINT)n, &got); return got; }
    return f_lseek(c->f, f_tell(c->f) + n) == FR_OK ? n : 0;          // skip
}

static int jpg_out(JDEC *jd, void *bitmap, JRECT *r) {
    jpg_ctx_t *c = jd->device;
    int w = r->right - r->left + 1, h = r->bottom - r->top + 1;
    const uint8_t *s = bitmap;
    for (int y = 0; y < h; y++) {
        int by = r->top + y - c->band_y;
        if (by < 0 || by >= c->bh) continue;
        memcpy(c->band + ((size_t)by * c->bw + r->left) * 3, s + (size_t)y * w * 3, (size_t)w * 3);
    }
    if (r->right >= c->bw - 1) {                            // the band (a row of blocks) is complete
        for (int y = r->top; y <= r->bottom && y < c->k->src_h; y++)
            if (!sink_row(c->k, y, c->band + (size_t)(y - c->band_y) * c->bw * 3)) return 0;
        c->band_y = r->bottom + 1;
    }
    return 1;
}

static int pj_row(void *ctx, int y, const uint8_t *rgb) { return sink_row(ctx, y, rgb); }

static const char *load_jpeg(FIL *f, sink_t *k, int max_w, int max_h, int *sw, int *sh) {
    JDEC *jd = gui_alloc(sizeof(JDEC));
    void *work = gui_alloc(TJPGD_WORKSPACE_SIZE);
    jpg_ctx_t c = { f, k, NULL, 0, 0, 0 };
    const char *err = NULL;
    if (!jd || !work) { err = "Not enough memory to open it."; goto out; }
    memset(jd, 0, sizeof *jd);
    JRESULT r = jd_prepare(jd, jpg_in, work, TJPGD_WORKSPACE_SIZE, &c);
    if (r == JDR_FMT3) {                                    // progressive: stb_image, a row at a time
        gui_free(work); work = NULL;
        gui_free(jd); jd = NULL;
        f_lseek(f, 0);
        int pw, ph;
        err = pjpeg_info(f, &pw, &ph);
        if (err) goto out;
        *sw = pw;
        *sh = ph;
        if (!sink_open(k, pw, ph, max_w, max_h)) { err = "Not enough memory to open it."; goto out; }
        err = pjpeg_decode(f, pj_row, k);
        goto out;
    }
    if (r != JDR_OK) { err = "It isn't a JPEG file it can read."; goto out; }
    *sw = jd->width;
    *sh = jd->height;
    // Decode at 1/2, 1/4 or 1/8 size when that's still at least as big as what's shown
    int ow, oh;
    fit(jd->width, jd->height, max_w, max_h, &ow, &oh);
    int scale = 0;
    while (scale < 3 && (jd->width >> (scale + 1)) >= ow && (jd->height >> (scale + 1)) >= oh) scale++;
    int dw = jd->width >> scale, dh = jd->height >> scale;      // (as TJpgDec rounds)
    if (dw > JPEG_BAND_MAX_W) { err = "It's too wide."; goto out; }
    c.bw = dw;
    c.bh = (jd->msy * 8) >> scale;
    if (c.bh < 1) c.bh = 1;
    c.band = gui_alloc((uint32_t)(c.bw * c.bh * 3));
    if (!c.band || !sink_open(k, dw, dh, max_w, max_h)) { err = "Not enough memory to open it."; goto out; }
    r = jd_decomp(jd, jpg_out, (uint8_t)scale);
    if (r != JDR_OK && !k->cancelled) err = "The file is damaged.";
out:
    gui_free(c.band);
    gui_free(work);
    gui_free(jd);
    return err;
}

// ---------------------------------------------------------------------------
// BMP (uncompressed 1, 4, 8, 24 and 32 bits per pixel)
// ---------------------------------------------------------------------------

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static const char *load_bmp(FIL *f, sink_t *k, int max_w, int max_h, int *sw, int *sh) {
    uint8_t h[54];
    UINT got;
    if (f_read(f, h, sizeof h, &got) != FR_OK || got < sizeof h || h[0] != 'B' || h[1] != 'M') return "It isn't a BMP file.";
    uint32_t off = le32(h + 10), hsize = le32(h + 14), comp = le32(h + 30), colors = le32(h + 46);
    int w = (int32_t)le32(h + 18), ht = (int32_t)le32(h + 22), bpp = le16(h + 28);
    bool top_down = ht < 0;
    if (ht < 0) ht = -ht;
    if (w <= 0 || ht <= 0 || w > SRC_MAX_W) return "Its size can't be shown.";
    if (!(comp == 0 || (comp == 3 && (bpp == 32 || bpp == 16)))) return "Compressed BMP files aren't supported.";
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) return "That kind of BMP isn't supported.";
    *sw = w;
    *sh = ht;
    static uint8_t IMG_PSRAM pal[256][4];                   // (static: core 0's stack is small)
    if (bpp <= 8) {
        int n = colors ? (int)colors : 1 << bpp;
        if (n > 256) n = 256;
        f_lseek(f, 14 + hsize);
        if (f_read(f, pal, (UINT)n * 4, &got) != FR_OK) return "The file is damaged.";
    }
    uint32_t row_bytes = (uint32_t)((w * bpp + 31) / 32) * 4;
    uint8_t *raw = gui_alloc(row_bytes), *line = gui_alloc((uint32_t)w * 3);
    const char *err = NULL;
    if (!raw || !line || !sink_open(k, w, ht, max_w, max_h)) { err = "Not enough memory to open it."; goto out; }
    for (int y = 0; y < ht; y++) {
        int fy = top_down ? y : ht - 1 - y;                 // usually stored bottom row first
        if (f_lseek(f, off + (FSIZE_t)fy * row_bytes) != FR_OK || f_read(f, raw, row_bytes, &got) != FR_OK || got < row_bytes) {
            err = "The file is damaged.";
            break;
        }
        uint8_t *o = line;
        for (int x = 0; x < w; x++) {
            int i;
            switch (bpp) {
                case 1: i = raw[x >> 3] >> (7 - (x & 7)) & 1; *o++ = pal[i][2]; *o++ = pal[i][1]; *o++ = pal[i][0]; break;
                case 4: i = raw[x >> 1] >> (x & 1 ? 0 : 4) & 15; *o++ = pal[i][2]; *o++ = pal[i][1]; *o++ = pal[i][0]; break;
                case 8: i = raw[x]; *o++ = pal[i][2]; *o++ = pal[i][1]; *o++ = pal[i][0]; break;
                case 24: *o++ = raw[x * 3 + 2]; *o++ = raw[x * 3 + 1]; *o++ = raw[x * 3]; break;
                default: *o++ = raw[x * 4 + 2]; *o++ = raw[x * 4 + 1]; *o++ = raw[x * 4]; break;
            }
        }
        if (!sink_row(k, y, line)) break;
    }
out:
    gui_free(raw);
    gui_free(line);
    return err;
}

// ---------------------------------------------------------------------------
// GIF (the first frame of an animation; transparent parts show white, as
// PNG's do)
// ---------------------------------------------------------------------------

typedef struct { FIL *f; uint8_t buf[512]; UINT n, pos; } gin_t;

static int gbyte(gin_t *g) {
    if (g->pos >= g->n) {
        g->pos = 0;
        if (f_read(g->f, g->buf, sizeof g->buf, &g->n) != FR_OK || g->n == 0) { g->n = 0; return -1; }
    }
    return g->buf[g->pos++];
}

static bool gread(gin_t *g, uint8_t *p, int n) {
    for (int i = 0; i < n; i++) { int c = gbyte(g); if (c < 0) return false; p[i] = (uint8_t)c; }
    return true;
}

static bool gskip_blocks(gin_t *g) {                        // sub-blocks to the 0-length one
    for (;;) {
        int n = gbyte(g);
        if (n < 0) return false;
        if (n == 0) return true;
        while (n--) if (gbyte(g) < 0) return false;
    }
}

typedef struct {
    gin_t *g;
    uint32_t bits;
    int nbits, left;                // left: bytes still in this sub-block
    bool end;
} gbits_t;

static int gcode(gbits_t *b, int size) {
    while (b->nbits < size) {
        if (b->end) return -1;
        if (b->left == 0) {
            int n = gbyte(b->g);
            if (n <= 0) { b->end = true; return -1; }
            b->left = n;
        }
        int c = gbyte(b->g);
        if (c < 0) { b->end = true; return -1; }
        b->left--;
        b->bits |= (uint32_t)c << b->nbits;
        b->nbits += 8;
    }
    int code = (int)(b->bits & ((1u << size) - 1));
    b->bits >>= size;
    b->nbits -= size;
    return code;
}

typedef struct {
    sink_t *k;
    int cw, ch;                     // the whole picture (the "logical screen")
    int fx, fy, fw, fh;             // this frame, in it
    const uint8_t *pal;             // rgb
    int trans;                      // the transparent index, or -1
    uint8_t *idx;                   // interlaced: the whole frame's indices
    uint8_t *frow;                  // non-interlaced: this row's indices
    uint8_t *line;                  // cw * 3
    int x, r, pass, emitted;        // in the frame; canvas rows sent
    uint32_t pixels;
    bool stop;
} gif_t;

static void gif_canvas_row(gif_t *d, int cy, const uint8_t *ind) {
    if (d->stop) return;
    memset(d->line, 255, (size_t)d->cw * 3);
    if (ind) {
        for (int x = 0; x < d->fw; x++) {
            int X = d->fx + x;
            if (X < 0 || X >= d->cw) continue;
            int i = ind[x];
            if (i == d->trans) continue;
            memcpy(d->line + X * 3, d->pal + i * 3, 3);
        }
    }
    if (!sink_row(d->k, cy, d->line)) d->stop = true;
}

// Canvas rows up to (not including) cy: the frame's rows where it covers them
static void gif_rows_to(gif_t *d, int cy) {
    while (d->emitted < cy && d->emitted < d->ch && !d->stop) {
        int r = d->emitted - d->fy;
        const uint8_t *ind = NULL;
        if (r >= 0 && r < d->fh && d->idx) ind = d->idx + (size_t)r * d->fw;
        gif_canvas_row(d, d->emitted++, ind);
    }
}

static const int ipass_start[4] = { 0, 4, 2, 1 }, ipass_step[4] = { 8, 8, 4, 2 };

static void gif_pixel(gif_t *d, uint8_t v) {
    if (d->r >= d->fh) return;
    if (d->idx) d->idx[(size_t)d->r * d->fw + d->x] = v;
    else d->frow[d->x] = v;
    if (++d->x < d->fw) return;
    d->x = 0;
    if (d->idx) {                                           // interlaced: rows come in four passes
        d->r += ipass_step[d->pass];
        while (d->r >= d->fh && d->pass < 3) { d->pass++; d->r = ipass_start[d->pass]; }
        if (d->r >= d->fh) d->r = d->fh;
        return;
    }
    int cy = d->fy + d->r;
    gif_rows_to(d, cy);
    if (cy >= 0 && cy < d->ch && d->emitted == cy) { gif_canvas_row(d, cy, d->frow); d->emitted++; }
    d->r++;
}

static const char *load_gif(FIL *f, sink_t *k, int max_w, int max_h, int *sw, int *sh) {
    static gin_t IMG_PSRAM g;                               // (static: core 0's stack is small)
    static uint8_t IMG_PSRAM gpal[256 * 3], lpal[256 * 3];
    memset(&g, 0, sizeof g);
    g.f = f;
    uint8_t h[13];
    if (!gread(&g, h, 13) || memcmp(h, "GIF8", 4) != 0) return "It isn't a GIF file.";
    int cw = le16(h + 6), ch = le16(h + 8);
    memset(gpal, 0, sizeof gpal);
    if (h[10] & 0x80) {
        int n = 2 << (h[10] & 7);
        if (!gread(&g, gpal, n * 3)) return "The file is damaged.";
    }
    int trans = -1;
    for (;;) {
        int c = gbyte(&g);
        if (c < 0 || c == 0x3B) return "The file has no picture in it.";
        if (c == 0x21) {                                    // an extension
            int label = gbyte(&g);
            if (label == 0xF9) {                            // graphic control: transparency
                uint8_t gc[6];
                if (!gread(&g, gc, 6)) return "The file is damaged.";
                trans = (gc[1] & 1) ? gc[4] : -1;
                if (gc[5] != 0 && !gskip_blocks(&g)) return "The file is damaged.";
            } else if (label < 0 || !gskip_blocks(&g)) return "The file is damaged.";
            continue;
        }
        if (c != 0x2C) return "The file is damaged.";
        break;
    }
    uint8_t id[9];
    if (!gread(&g, id, 9)) return "The file is damaged.";
    gif_t d;
    memset(&d, 0, sizeof d);
    d.fx = le16(id); d.fy = le16(id + 2); d.fw = le16(id + 4); d.fh = le16(id + 6);
    if (cw == 0 || ch == 0) { cw = d.fx + d.fw; ch = d.fy + d.fh; }
    if (cw <= 0 || ch <= 0 || cw > SRC_MAX_W || ch > SRC_MAX_W || d.fw <= 0 || d.fh <= 0) return "Its size can't be shown.";
    d.pal = gpal;
    if (id[8] & 0x80) {
        int n = 2 << (id[8] & 7);
        memset(lpal, 0, sizeof lpal);
        if (!gread(&g, lpal, n * 3)) return "The file is damaged.";
        d.pal = lpal;
    }
    bool interlaced = (id[8] & 0x40) != 0;
    int minsize = gbyte(&g);
    if (minsize < 2 || minsize > 11) return "The file is damaged.";
    *sw = d.cw = cw;
    *sh = d.ch = ch;
    d.k = k;
    d.trans = trans;
    uint16_t *prefix = gui_alloc(4096 * 2);
    uint8_t *suffix = gui_alloc(4096), *stack = gui_alloc(4097);
    d.line = gui_alloc((uint32_t)cw * 3);
    if (interlaced) d.idx = gui_alloc((uint32_t)d.fw * (uint32_t)d.fh);
    else d.frow = gui_alloc((uint32_t)d.fw);
    const char *err = NULL;
    if (!prefix || !suffix || !stack || !d.line || (interlaced ? !d.idx : !d.frow) || !sink_open(k, cw, ch, max_w, max_h)) {
        err = "Not enough memory to open it.";
        goto out;
    }
    if (d.idx) memset(d.idx, trans >= 0 ? trans : 0, (size_t)d.fw * d.fh);
    gbits_t b = { .g = &g };
    int clear = 1 << minsize, eoi = clear + 1, next = clear + 2, size = minsize + 1, old = -1, first = 0;
    uint32_t total = (uint32_t)d.fw * (uint32_t)d.fh;
    for (int i = 0; i < clear; i++) { prefix[i] = 0; suffix[i] = (uint8_t)i; }
    while (d.pixels < total && !d.stop) {
        int code = gcode(&b, size);
        if (code < 0 || code == eoi) break;
        if (code == clear) { next = clear + 2; size = minsize + 1; old = -1; continue; }
        if (old < 0) {
            if (code >= clear) break;                       // (damaged)
            gif_pixel(&d, (uint8_t)code); d.pixels++;
            old = first = code;
            continue;
        }
        int in = code, sp = 0;
        if (code > next) break;                             // (damaged)
        if (code == next) { stack[sp++] = (uint8_t)first; code = old; }
        while (code >= clear && sp < 4096) { stack[sp++] = suffix[code]; code = prefix[code]; }
        first = code;
        stack[sp++] = (uint8_t)first;
        while (sp > 0 && d.pixels < total) { gif_pixel(&d, stack[--sp]); d.pixels++; }
        if (next < 4096) {
            prefix[next] = (uint16_t)old;
            suffix[next] = (uint8_t)first;
            next++;
            if (next == (1 << size) && size < 12) size++;
        }
        old = in;
    }
    if (!interlaced) d.idx = NULL;                          // (rows the frame didn't finish: white)
    gif_rows_to(&d, ch);                                    // the rest (and all of an interlaced one)
out:
    gui_free(prefix); gui_free(suffix); gui_free(stack); gui_free(d.line);
    gui_free(interlaced ? d.idx : d.frow);
    return err;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

bool gui_image_type(const char *path) {
    const char *x = gui_path_ext(path);
    return !strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".bmp") ||
           !strcasecmp(x, ".gif");
}

const char *gui_image_load(const char *path, int max_w, int max_h, gui_pic_t *pic,
                           bool (*progress)(int pct, void *ctx), void *ctx) {
    memset(pic, 0, sizeof *pic);
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) return "The file couldn't be opened.";
    uint8_t magic[4] = { 0 };
    UINT got;
    f_read(&f, magic, 4, &got);
    f_lseek(&f, 0);
    sink_t k;
    memset(&k, 0, sizeof k);
    k.progress = progress;
    k.ctx = ctx;
    int sw = 0, sh = 0;
    const char *err;
    if (magic[0] == 0x89 && magic[1] == 'P') { err = load_png(&f, &k, max_w, max_h, &sw, &sh); pic->kind = "PNG"; }
    else if (magic[0] == 0xFF && magic[1] == 0xD8) { err = load_jpeg(&f, &k, max_w, max_h, &sw, &sh); pic->kind = "JPEG"; }
    else if (magic[0] == 'B' && magic[1] == 'M') { err = load_bmp(&f, &k, max_w, max_h, &sw, &sh); pic->kind = "BMP"; }
    else if (magic[0] == 'G' && magic[1] == 'I' && magic[2] == 'F') { err = load_gif(&f, &k, max_w, max_h, &sw, &sh); pic->kind = "GIF"; }
    else err = "It isn't a PNG, JPEG, GIF or BMP picture.";
    f_close(&f);
    if (!err && k.cancelled) err = "Cancelled.";
    if (err) { sink_close(&k, false); return err; }
    sink_close(&k, true);
    pic->px = k.out;
    pic->w = k.out_w;
    pic->h = k.out_h;
    pic->src_w = sw;
    pic->src_h = sh;
    return NULL;
}

void gui_pic_free(gui_pic_t *pic) {
    gui_free(pic->px);
    pic->px = NULL;
}

// The 256 colors of the screen, as a BMP palette (blue, green, red, 0), in
// the levels HDMI shows them at
static void palette_entry(int i, uint8_t *e) {
    e[0] = (uint8_t)((i & 3) * 85);
    e[1] = (uint8_t)((((i >> 2) & 7) * 255 + 3) / 7);
    e[2] = (uint8_t)((((i >> 5) & 7) * 255 + 3) / 7);
    e[3] = 0;
}

const char *gui_bmp_save(const char *path, const uint8_t *px, int w, int h) {
    FIL f;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return "The file couldn't be made there.";
    uint32_t row_bytes = (uint32_t)(w + 3) & ~3u, off = 14 + 40 + 1024, size = off + row_bytes * (uint32_t)h;
    uint8_t hd[54] = { 'B', 'M' };
    #define PUT32(p, v) do { (p)[0] = (uint8_t)(v); (p)[1] = (uint8_t)((v) >> 8); (p)[2] = (uint8_t)((v) >> 16); (p)[3] = (uint8_t)((v) >> 24); } while (0)
    PUT32(hd + 2, size);
    PUT32(hd + 10, off);
    PUT32(hd + 14, 40u);
    PUT32(hd + 18, (uint32_t)w);
    PUT32(hd + 22, (uint32_t)h);
    hd[26] = 1;
    hd[28] = 8;
    PUT32(hd + 34, row_bytes * (uint32_t)h);
    PUT32(hd + 38, 2835u);                                  // 72 dpi
    PUT32(hd + 42, 2835u);
    PUT32(hd + 46, 256u);
    UINT put;
    FRESULT r = f_write(&f, hd, sizeof hd, &put);
    static uint8_t IMG_PSRAM pal[1024];
    for (int i = 0; i < 256; i++) palette_entry(i, pal + i * 4);
    if (r == FR_OK) r = f_write(&f, pal, sizeof pal, &put);
    uint8_t pad[3] = { 0 };
    for (int y = h - 1; y >= 0 && r == FR_OK; y--) {        // bottom row first
        r = f_write(&f, px + (size_t)y * w, (UINT)w, &put);
        if (r == FR_OK && row_bytes > (uint32_t)w) r = f_write(&f, pad, row_bytes - (uint32_t)w, &put);
    }
    if (f_close(&f) != FR_OK) r = FR_DISK_ERR;
    return r == FR_OK ? NULL : "Saving failed (is the card full?)";
}

// ---------------------------------------------------------------------------
// PNG out: 8-bit with the screen's palette. The image data is "stored"
// (zlib without compression): simple and quick, and about the size of the BMP.
// ---------------------------------------------------------------------------

typedef struct { FIL *f; uint32_t crc; FRESULT r; } pngw_t;

static void pw_bytes(pngw_t *o, const void *b, uint32_t n) {
    UINT put;
    if (o->r != FR_OK) return;
    o->r = f_write(o->f, b, (UINT)n, &put);
    if (o->r == FR_OK && put != n) o->r = FR_DENIED;
    o->crc = crc32(o->crc, b, n);
}

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void pw_start(pngw_t *o, const char *type, uint32_t len) {
    uint8_t h[8];
    be32(h, len);
    memcpy(h + 4, type, 4);
    UINT put;
    if (o->r == FR_OK) o->r = f_write(o->f, h, 4, &put);
    o->crc = crc32(0, NULL, 0);
    pw_bytes(o, h + 4, 4);
}

static void pw_end(pngw_t *o) {
    uint8_t c[4];
    be32(c, o->crc);
    UINT put;
    if (o->r == FR_OK) o->r = f_write(o->f, c, 4, &put);
}

const char *gui_png_save(const char *path, const uint8_t *px, int w, int h) {
    FIL f;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return "The file couldn't be made there.";
    pngw_t o = { &f, 0, FR_OK };
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    UINT put;
    o.r = f_write(&f, sig, 8, &put);
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 3; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;      // 8-bit, palette
    pw_start(&o, "IHDR", 13); pw_bytes(&o, ihdr, 13); pw_end(&o);
    static uint8_t IMG_PSRAM plte[768];
    for (int i = 0; i < 256; i++) { uint8_t e[4]; palette_entry(i, e); plte[i * 3] = e[2]; plte[i * 3 + 1] = e[1]; plte[i * 3 + 2] = e[0]; }
    pw_start(&o, "PLTE", 768); pw_bytes(&o, plte, 768); pw_end(&o);
    // zlib: header, stored blocks of up to 65535 bytes, Adler-32
    uint32_t raw = (uint32_t)h * (uint32_t)(w + 1), blocks = (raw + 65534) / 65535;
    pw_start(&o, "IDAT", 2 + raw + 5 * blocks + 4);
    static const uint8_t zh[2] = { 0x78, 0x01 };
    pw_bytes(&o, zh, 2);
    uint32_t adler = adler32(0, NULL, 0), left_in_block = 0, done = 0;
    for (int y = 0; y < h && o.r == FR_OK; y++) {
        for (int part = -1; part < w; ) {                   // the filter byte (0), then the row
            if (!left_in_block) {
                uint32_t n = raw - done < 65535 ? raw - done : 65535;
                uint8_t bh[5] = { (uint8_t)(done + n == raw ? 1 : 0), (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)~n, (uint8_t)(~n >> 8) };
                pw_bytes(&o, bh, 5);
                left_in_block = n;
            }
            if (part < 0) {
                static const uint8_t zero = 0;
                pw_bytes(&o, &zero, 1);
                adler = adler32(adler, &zero, 1);
                part = 0; done++; left_in_block--;
                continue;
            }
            uint32_t n = (uint32_t)(w - part) < left_in_block ? (uint32_t)(w - part) : left_in_block;
            const uint8_t *row = px + (size_t)y * w + part;
            pw_bytes(&o, row, n);
            adler = adler32(adler, row, n);
            part += (int)n; done += n; left_in_block -= n;
        }
    }
    uint8_t a[4];
    be32(a, adler);
    pw_bytes(&o, a, 4);
    pw_end(&o);
    pw_start(&o, "IEND", 0); pw_end(&o);
    if (f_close(&f) != FR_OK && o.r == FR_OK) o.r = FR_DISK_ERR;
    return o.r == FR_OK ? NULL : "Saving failed (is the card full?)";
}
