// Progressive JPEGs (which TJpgDec can't read): decoded with stb_image
// (public domain, JPEG only), its memory from the PSRAM pool. Much hungrier
// than TJpgDec (the whole picture's coefficients, then its components), so
// only for pictures up to PJPEG_MAX_PIXELS. The rows go to the caller one
// at a time (stb_image changed for that: STBI_SHRED_ROWS).

#include <stdint.h>
#include <string.h>
#include "ff.h"
#include "gui.h"
#include "pjpeg.h"
#include "ppool.h"
#include <stdio.h>

static void *pj_realloc(void *p, uint32_t old, uint32_t n) {
    void *q = gui_alloc(n ? n : 1);
    if (q && p) memcpy(q, p, old < n ? old : n);
    if (q || !n) gui_free(p);
    return q;
}

#define STBI_MALLOC(n)              gui_alloc((uint32_t)((n) ? (n) : 1))
#define STBI_FREE(p)                gui_free(p)
#define STBI_REALLOC_SIZED(p, o, n) pj_realloc((p), (uint32_t)(o), (uint32_t)(n))
#define STBI_REALLOC(p, n)          pj_realloc_unused(p, n)
#define STBI_ASSERT(x)              ((void)0)
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS 8192
#define STB_IMAGE_STATIC
#define STBI_SHRED_ROWS
#define STB_IMAGE_IMPLEMENTATION
static void *pj_realloc_unused(void *p, size_t n) { (void)p; (void)n; return NULL; }   // (stb uses the sized one)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "stb_image.h"
#pragma GCC diagnostic pop

static int cb_read(void *u, char *buf, int n) {
    UINT got = 0;
    f_read((FIL *)u, buf, (UINT)n, &got);
    return (int)got;
}
static void cb_skip(void *u, int n) { FIL *f = u; f_lseek(f, f_tell(f) + (FSIZE_t)(int64_t)n); }
static int cb_eof(void *u) { FIL *f = u; return f_eof(f); }

const char *pjpeg_info(FIL *f, int *w, int *h) {
    stbi_io_callbacks cb = { cb_read, cb_skip, cb_eof };
    FSIZE_t at = f_tell(f);
    int n;
    int ok = stbi_info_from_callbacks(&cb, f, w, h, &n);
    f_lseek(f, at);
    if (!ok) return "It isn't a JPEG file it can read.";
    if ((int64_t)*w * *h > PJPEG_MAX_PIXELS) return "This progressive JPEG is too big.";
    return NULL;
}

const char *pjpeg_decode(FIL *f, int (*row)(void *ctx, int y, const uint8_t *rgb), void *ctx) {
    stbi_io_callbacks cb = { cb_read, cb_skip, cb_eof };
    int x = 0, y = 0, n;
    FSIZE_t at = f_tell(f);
    stbi_info_from_callbacks(&cb, f, &x, &y, &n);       // (for the message if it fails)
    f_lseek(f, at);
    stbi_shred_row = row;
    stbi_shred_ctx = ctx;
    uint8_t *p = stbi_load_from_callbacks(&cb, f, &x, &y, &n, 3);
    stbi_shred_row = NULL;
    if (!p) {                                           // (about 4.5 bytes a pixel, in 4:2:0 pictures)
        static char msg[120];
        snprintf(msg, sizeof msg, "Not enough memory for this progressive JPEG (it needs about %lu KB; %lu KB free, "
                 "%lu KB in one piece).", (unsigned long)((int64_t)x * y * 9 / 2 / 1024),
                 (unsigned long)((ppool_size() - ppool_used()) / 1024), (unsigned long)(ppool_largest_free() / 1024));
        return msg;
    }
    gui_free(p);
    return NULL;
}
