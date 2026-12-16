// shredx pictures: PNG (PNGdec), JPEG (TJpgDec) and BMP files decoded into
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
#include "zlib.h"                   // crc32, adler32 (PNGdec's zlib)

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

static const char *load_jpeg(FIL *f, sink_t *k, int max_w, int max_h, int *sw, int *sh) {
    JDEC *jd = gui_alloc(sizeof(JDEC));
    void *work = gui_alloc(TJPGD_WORKSPACE_SIZE);
    jpg_ctx_t c = { f, k, NULL, 0, 0, 0 };
    const char *err = NULL;
    if (!jd || !work) { err = "Not enough memory to open it."; goto out; }
    memset(jd, 0, sizeof *jd);
    JRESULT r = jd_prepare(jd, jpg_in, work, TJPGD_WORKSPACE_SIZE, &c);
    if (r != JDR_OK) { err = r == JDR_FMT3 ? "Progressive JPEGs aren't supported." : "It isn't a JPEG file it can read."; goto out; }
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
    static uint8_t pal[256][4];                             // (static: core 0's stack is small)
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
// API
// ---------------------------------------------------------------------------

bool gui_image_type(const char *path) {
    const char *x = gui_path_ext(path);
    return !strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".bmp");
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
    else err = "It isn't a PNG, JPEG or BMP picture.";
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
    static uint8_t pal[1024];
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
    static uint8_t plte[768];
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
