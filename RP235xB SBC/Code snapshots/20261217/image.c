#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "fs.h"
#include "psramctl.h"
#include "video.h"
#include "vterm.h"
#include "lcd.h"
#include "player.h"
#include "console.h"
#include "pngdec_cfg.h"
#include "image.h"

#define OUT_MAX_W   VIDEO_WIDTH                 // widest target (HDMI 640; LCD up to 320)
#define UP_MAX      8                           // largest whole-number enlargement

// Everything large lives in PSRAM: the decoder (~150 KB with 8192-pixel
// lines and 16 KB file reads) and the scaling/dithering rows
typedef struct {
    PNGIMAGE png;
    uint16_t line565[PNG_MAX_WIDTH];            // one source row as RGB565
    uint32_t acc[OUT_MAX_W][3];                 // shrinking: sums for the output row
    uint16_t col_n[OUT_MAX_W];                  //   source columns per output column
    uint16_t src_col[OUT_MAX_W * UP_MAX];       // enlarging: source column per output column
    uint8_t  row[OUT_MAX_W][3];                 // finished output row, 8-bit RGB
    int16_t  err[2][OUT_MAX_W + 2][3];          // Floyd-Steinberg error, this row and next
    uint16_t row565[OUT_MAX_W];                 // LCD output row
} work_t;
static work_t __uninitialized_psram("image") work;

// Current job
static FIL      file;
static int      target;
static int      src_w, src_h;
static int      out_w, out_h, out_x, out_y;     // drawn size and position
static int      up;                             // whole-number enlargement (1 = none); 0 = shrinking
static int      cur_dy, rows_in;                // shrinking: output row being summed, source rows in it
static int      err_row;                        // which err[] row is "this row"
static int      lines_done;
static bool     cancelled;
static uint32_t t_progress;

// ---------------------------------------------------------------------------
// File access for PNGdec
// ---------------------------------------------------------------------------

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

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

// HDMI levels: the TMDS expander puts RGB332 bits at the top of each 8-bit
// channel, so red/green show as 0..224 in steps of 32 and blue as 0..192 in
// steps of 64. Scale to those ranges first, so white is exact, then diffuse
// the rounding error to the neighbors.
static void emit_hdmi(int dy) {
    uint8_t *fb = video_fb();
    if (!fb) return;
    int16_t (*cur)[3] = work.err[err_row];
    int16_t (*nxt)[3] = work.err[err_row ^ 1];
    memset(nxt, 0, sizeof work.err[0]);
    uint8_t *dst = &fb[(out_y + dy) * VIDEO_WIDTH + out_x];
    for (int x = 0; x < out_w; x++) {
        int v[3], q[3];
        v[0] = work.row[x][0] * 224 / 255 + cur[x + 1][0] / 16;
        v[1] = work.row[x][1] * 224 / 255 + cur[x + 1][1] / 16;
        v[2] = work.row[x][2] * 192 / 255 + cur[x + 1][2] / 16;
        for (int c = 0; c < 3; c++) {
            int stepv = (c == 2) ? 64 : 32, maxl = (c == 2) ? 3 : 7;
            int l = (v[c] + stepv / 2) / stepv;
            if (l < 0) l = 0; else if (l > maxl) l = maxl;
            q[c] = l;
            int e = v[c] - l * stepv;               // error x16 below: 7, 3, 5, 1
            cur[x + 2][c] += (int16_t)(e * 7);
            nxt[x    ][c] += (int16_t)(e * 3);
            nxt[x + 1][c] += (int16_t)(e * 5);
            nxt[x + 2][c] += (int16_t)(e * 1);
        }
        dst[x] = (uint8_t)(q[0] << 5 | q[1] << 2 | q[2]);
    }
    err_row ^= 1;
}

static void emit_lcd(int dy) {
    for (int x = 0; x < out_w; x++) {
        work.row565[x] = (uint16_t)((work.row[x][0] & 0xF8) << 8 | (work.row[x][1] & 0xFC) << 3 |
                                    work.row[x][2] >> 3);
    }
    lcd_draw_row(out_x, out_y + dy, out_w, work.row565);
}

static void emit(int dy) {
    if (dy < 0 || dy >= out_h) return;
    if (target == IMAGE_HDMI) emit_hdmi(dy);
    else                      emit_lcd(dy);
}

static inline void rgb_of(uint16_t p, int *r, int *g, int *b) {
    *r = (p >> 8 & 0xF8) | p >> 13;
    *g = (p >> 3 & 0xFC) | (p >> 9 & 3);
    *b = (p << 3 & 0xF8) | (p >> 2 & 7);
}

static void flush_shrunk_row(void) {
    if (rows_in == 0) return;
    for (int x = 0; x < out_w; x++) {
        uint32_t n = (uint32_t)work.col_n[x] * (uint32_t)rows_in;
        for (int c = 0; c < 3; c++) {
            work.row[x][c] = (uint8_t)(n ? work.acc[x][c] / n : 0);
            work.acc[x][c] = 0;
        }
    }
    emit(cur_dy);
    rows_in = 0;
}

// ---------------------------------------------------------------------------
// PNGdec calls this for every decoded row
// ---------------------------------------------------------------------------

static int png_draw(PNGDRAW *d) {
    PNGRGB565(d, work.line565, PNG_RGB565_LITTLE_ENDIAN, 0x000000, d->iHasAlpha);  // alpha over black
    int y = d->y;

    if (up >= 1) {                              // same size or enlarged: each row k times
        for (int x = 0; x < out_w; x++) {
            int r, g, b;
            rgb_of(work.line565[work.src_col[x]], &r, &g, &b);
            work.row[x][0] = (uint8_t)r; work.row[x][1] = (uint8_t)g; work.row[x][2] = (uint8_t)b;
        }
        for (int k = 0; k < up; k++) emit(y * up + k);
    } else {                                    // shrinking: average the source pixels
        int dy = (int)((int64_t)y * out_h / src_h);
        if (dy != cur_dy) { flush_shrunk_row(); cur_dy = dy; }
        int dx_prev = -1;
        uint32_t *a = NULL;
        for (int x = 0; x < src_w; x++) {
            int dx = (int)((int64_t)x * out_w / src_w);
            if (dx != dx_prev) { a = work.acc[dx]; dx_prev = dx; }
            int r, g, b;
            rgb_of(work.line565[x], &r, &g, &b);
            a[0] += (uint32_t)r; a[1] += (uint32_t)g; a[2] += (uint32_t)b;
        }
        rows_in++;
        if (y == src_h - 1) flush_shrunk_row();
    }

    // Keep the music going, show progress on big images, and allow cancelling
    lines_done = y + 1;
    if ((y & 15) == 0) {
        player_task();
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (now - t_progress >= 1000) {
            t_progress = now;
            printf("\r  Decoding: %d%%\x1b[K", lines_done * 100 / src_h);
        }
        if (console_key_pressed()) { cancelled = true; return 0; }   // 0 stops PNGdec
    }
    return 1;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

static const char *png_error(int e) {
    switch (e) {
        case PNG_INVALID_FILE:        return "not a PNG file (or damaged)";
        case PNG_UNSUPPORTED_FEATURE: return "unsupported: interlaced, or 16 bits per channel";
        case PNG_TOO_BIG:             return "too wide (8192 pixels at most)";
        case PNG_DECODE_ERROR:        return "decode error (damaged file?)";
        case PNG_MEM_ERROR:           return "out of memory";
        default:                      return "can't decode it";
    }
}

static void layout(int max_w, int max_h) {
    // Largest size that fits, keeping the shape
    if (src_w <= max_w && src_h <= max_h) {
        up = 1;
        while (up < UP_MAX && src_w * (up + 1) <= max_w && src_h * (up + 1) <= max_h) up++;
        out_w = src_w * up;
        out_h = src_h * up;
        for (int x = 0; x < out_w; x++) work.src_col[x] = (uint16_t)(x / up);
    } else {
        up = 0;
        if ((int64_t)src_w * max_h >= (int64_t)src_h * max_w) {      // width limits
            out_w = max_w;
            out_h = (int)((int64_t)src_h * max_w / src_w);
        } else {
            out_h = max_h;
            out_w = (int)((int64_t)src_w * max_h / src_h);
        }
        if (out_w < 1) out_w = 1;
        if (out_h < 1) out_h = 1;
        memset(work.col_n, 0, sizeof work.col_n);
        for (int x = 0; x < src_w; x++) work.col_n[(int64_t)x * out_w / src_w]++;
        memset(work.acc, 0, sizeof work.acc);
        cur_dy = 0;
        rows_in = 0;
    }
    out_x = (max_w - out_w) / 2;
    out_y = (max_h - out_h) / 2;
}

static void wait_key(void) {
    while (!console_key_pressed()) {
        player_task();                          // keep any music playing
        sleep_ms(20);
    }
}

static const char *type_name(int t) {
    switch (t) {
        case PNG_PIXEL_GRAYSCALE:       return "grayscale";
        case PNG_PIXEL_TRUECOLOR:       return "RGB";
        case PNG_PIXEL_INDEXED:         return "palette";
        case PNG_PIXEL_GRAY_ALPHA:      return "grayscale+alpha";
        case PNG_PIXEL_TRUECOLOR_ALPHA: return "RGBA";
        default:                        return "?";
    }
}

bool image_show(const char *name, int tgt) {
    if (!psramctl_ready()) { printf(ANSI_RED "show: needs PSRAM" ANSI_RESET "\n"); return false; }
    if (!fs_mounted()) { printf(ANSI_RED "show: no file system mounted" ANSI_RESET " (SD card in?)\n"); return false; }
    if (tgt == IMAGE_HDMI && !(video_running() && video_fb())) {
        printf(ANSI_RED "show: HDMI video isn't running" ANSI_RESET "\n");
        return false;
    }
    if (tgt == IMAGE_LCD && !lcd_ready()) { printf(ANSI_RED "show: no LCD" ANSI_RESET "\n"); return false; }

    FRESULT fr = f_open(&file, name, FA_READ);
    if (fr != FR_OK) { printf(ANSI_RED "show %s: can't open it (error %d)" ANSI_RESET "\n", name, (int)fr); return false; }

    PNGIMAGE *p = &work.png;
    memset(p, 0, offsetof(PNGIMAGE, ucZLIB));   // the header fields (the big buffers needn't be cleared)
    p->pfnRead = png_read;
    p->pfnSeek = png_seek;
    p->pfnDraw = png_draw;
    p->PNGFile.fHandle = &file;
    p->PNGFile.iSize = (int32_t)f_size(&file);
    p->PNGFile.iPos = 0;
    if (PNGInit(p) != PNG_SUCCESS) {
        printf(ANSI_RED "show %s: %s" ANSI_RESET "\n", name, png_error(p->iError));
        f_close(&file);
        return false;
    }
    src_w = p->iWidth;
    src_h = p->iHeight;
    target = tgt;

    int max_w = (tgt == IMAGE_HDMI) ? VIDEO_WIDTH  : lcd_width();
    int max_h = (tgt == IMAGE_HDMI) ? VIDEO_HEIGHT : lcd_height();
    if (max_w > OUT_MAX_W) max_w = OUT_MAX_W;
    layout(max_w, max_h);

    printf("%s: %dx%d %s, %d-bit; shown at %dx%d%s\n", name, src_w, src_h, type_name(p->ucPixelType),
           p->ucBpp, out_w, out_h, up > 1 ? " (enlarged)" : up == 0 ? " (shrunk)" : "");

    memset(work.err, 0, sizeof work.err);
    err_row = 0;
    lines_done = 0;
    cancelled = false;
    t_progress = to_ms_since_boot(get_absolute_time());

    if (tgt == IMAGE_HDMI) {
        vterm_pause();
        video_clear(VIDEO_BLACK);
    } else {
        lcd_fill_screen(LCD_BLACK);
    }

    uint64_t t0 = time_us_64();
    int rc = DecodePNG(p, NULL, 0);
    float secs = (float)(time_us_64() - t0) / 1e6f;
    f_close(&file);
    printf("\r\x1b[K");

    bool ok = true;
    if (cancelled) {
        printf("show: cancelled at %d%%\n", lines_done * 100 / src_h);
        ok = false;
    } else if (rc != PNG_SUCCESS) {
        printf(ANSI_RED "show %s: %s (after %d rows)" ANSI_RESET "\n", name, png_error(p->iError), lines_done);
        ok = false;
    } else {
        printf("Decoded in %.1f s; any key returns\n", secs);
        wait_key();
    }
    if (tgt == IMAGE_HDMI) vterm_resume();
    return ok;
}
