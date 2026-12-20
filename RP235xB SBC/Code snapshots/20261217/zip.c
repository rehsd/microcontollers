// 'zip' and 'unzip': ZIP files, compressed (deflate) or stored.
//
//   zip NAME.zip ITEM... [/0-9] [/y]   files, folders (with everything in them)
//                                      and wildcards (*.txt) into a new ZIP;
//                                      @LIST: the items named in LIST, one a
//                                      line (Files uses \~ZIPLIST.TMP, which
//                                      is deleted once read)
//   unzip NAME.zip [DEST] [/y]         everything out, into DEST (default: a
//                                      folder named after the ZIP, beside it;
//                                      "." for the folder you're in)
//   unzip NAME.zip /l                  list what's in it
//   unzip NAME.zip /t                  test it (every file read, CRCs checked)
//
// Compression is zlib's deflate (level 6 unless /0-/9 says otherwise; /0
// stores). Files that are compressed already (MP3, PNG, JPEG, ZIP, ...) are
// stored, and a file that wouldn't shrink is stored too (written again,
// plain). Reading: stored and deflated entries, ZIP64 (as 'backup' makes
// for big cards), names in code page 437 or UTF-8 (shown as they are).
// Encrypted entries and other methods are skipped, with a note.
//
// Names in a ZIP are checked before anything is written: no "..", no "\" at
// the start, no drive (C:), so a ZIP can't put files outside DEST.
//
// Working memory: the program area in PSRAM (1 MB), as chkdsk borrows it, so
// neither runs while a program does. zlib's state is about 260 KB there.
// Ctrl+C (or any key) stops; an unfinished ZIP is deleted.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "zlib.h"
#include "zutil.h"
#include "inftrees.h"
#include "inflate.h"           // (struct inflate_state: this inflate wants it handed over)
#include "console.h"
#include "app.h"
#include "zip.h"
#include "shredos.h"            // SHRED_APP_BASE

#define WORK        ((uint8_t *)SHRED_APP_BASE)
#define ARENA_SIZE  (448u * 1024)                   // zlib's state
#define IN_OFS      ARENA_SIZE
#define BUF_SIZE    (32u * 1024)
#define OUT_OFS     (IN_OFS + BUF_SIZE)
#define CD_OFS      (OUT_OFS + BUF_SIZE)            // zip: the central directory as it's made
#define LIST_SIZE   (16u * 1024)                    // zip @LIST: the list's text
#define CD_MAX      (1024u * 1024 - CD_OFS - 4096 - LIST_SIZE)
#define LIST_OFS    (CD_OFS + CD_MAX + 4096)
#define FIL_OFS     (CD_OFS + CD_MAX)               // three FILs (their sector buffers stay out of SRAM)
#define NAME_MAX    255
#define ULIMIT      0xFFFFFFFFull

static uint8_t *in_buf, *out_buf, *cd;
static FIL *fa, *fb;                                // (fa: the ZIP; fb: a file in it)
static uint32_t arena_used;
static void (*idle_fn)(void);
static bool stopped;
static uint64_t last_shown, grace_until;

static voidpf zalloc_arena(voidpf opaque, uInt items, uInt size) {
    (void)opaque;
    uint32_t n = ((uint32_t)items * size + 7u) & ~7u;
    if (arena_used + n > ARENA_SIZE) return Z_NULL;
    voidpf p = WORK + arena_used;
    arena_used += n;
    return p;
}
static void zfree_arena(voidpf opaque, voidpf p) { (void)opaque; (void)p; }   // (all of it goes at the end)

static bool work_begin(const char *cmd) {
    if (app_running()) { printf("%s: a program is running; it needs the program area for its work\n", cmd); return false; }
    in_buf = WORK + IN_OFS;
    out_buf = WORK + OUT_OFS;
    cd = WORK + CD_OFS;
    fa = (FIL *)(WORK + FIL_OFS);
    fb = fa + 1;
    arena_used = 0;
    stopped = false;
    last_shown = 0;
    grace_until = time_us_64() + 500000;
    return true;
}

static bool want_stop(void) {
    if (idle_fn) idle_fn();
    if (!stopped && console_key_pressed() && time_us_64() > grace_until) stopped = true;
    return stopped;
}

static int ask_yes(const char *question) {     // 1 yes, 0 no, 2 all
    if (console_current_session() < 0) return false;   // (no one to answer: a scheduled task)
    fflush(stdout);
    console_raw_write(question, (int)strlen(question));
    console_raw_write(" (y/n/a = all)? ", 16);
    int c;
    do { c = console_raw_getc(-1); } while (!strchr("yYnNaA\r", c) && c != 3);
    bool yes = c == 'y' || c == 'Y' || c == 'a' || c == 'A';
    console_raw_write(c == 'a' || c == 'A' ? "all\r\n" : yes ? "y\r\n" : "n\r\n", c == 'a' || c == 'A' ? 5 : 3);
    if (c == 'a' || c == 'A') return 2;
    if (c == 3) stopped = true;
    grace_until = time_us_64() + 500000;
    return yes;
}

static void size_text(char *out, size_t n, uint64_t b) {
    if (b < 10240) snprintf(out, n, "%llu bytes", (unsigned long long)b);
    else if (b < 10485760ull) snprintf(out, n, "%llu KB", (unsigned long long)(b / 1024));
    else snprintf(out, n, "%.1f MB", (double)b / 1048576.0);
}

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }

// Arguments: words, "quoted words", and /switches
#define MAX_ARGS 24
static char argbuf[600];
static char *args[MAX_ARGS];
static int nargs;
static char sw[16];

static void split(const char *line) {
    nargs = 0;
    sw[0] = '\0';
    snprintf(argbuf, sizeof argbuf, "%s", line);
    char *p = argbuf;
    while (*p && nargs < MAX_ARGS) {
        while (*p == ' ') p++;
        if (!*p) break;
        char *start;
        if (*p == '"') { start = ++p; while (*p && *p != '"') p++; }
        else { start = p; while (*p && *p != ' ') p++; }
        if (*p) *p++ = '\0';
        if (start[0] == '/' && start[1] && strlen(start) <= 3 && (start == argbuf || start[-1] != '"')) {
            size_t l = strlen(sw);
            if (l + strlen(start + 1) < sizeof sw - 1) strcat(sw, start + 1);
            continue;
        }
        args[nargs++] = start;
    }
    for (char *c = sw; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
}

static bool has_sw(char c) { return strchr(sw, c) != NULL; }

// '\' to '/' (FatFs takes either; names in ZIPs use '/')
static void slashes(char *p) { for (; *p; p++) if (*p == '\\') *p = '/'; }

// ---------------------------------------------------------------------------
// zip
// ---------------------------------------------------------------------------

typedef struct {
    char zip_path[NAME_MAX + 1];
    int level;
    uint32_t cd_len, entries;
    uint32_t files, folders, skipped;
    uint64_t in_total, out_total;
    bool failed;
} zjob_t;
static zjob_t zj;

static bool already_compressed(const char *name) {
    static const char *const x[] = { ".mp3", ".png", ".jpg", ".jpeg", ".gif", ".zip", ".gz", ".7z", ".rar", ".mp4",
                                     ".avi", ".mkv", ".ogg", ".flac", ".m4a", ".webp", ".xz", ".bz2", NULL };
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    for (int i = 0; x[i]; i++) if (!strcasecmp(dot, x[i])) return true;
    return false;
}

static void zip_progress(const char *name, bool force) {
    uint64_t now = time_us_64();
    if (!force && now - last_shown < 400000) return;
    last_shown = now;
    char a[24];
    size_text(a, sizeof a, zj.in_total);
    printf("\r  %lu file%s, %s: %-32.32s", (unsigned long)zj.files, zj.files == 1 ? "" : "s", a, name);
    fflush(stdout);
}

static bool fa_write(const void *p, UINT n) {
    UINT put;
    if (f_write(fa, p, n, &put) != FR_OK || put != n) {
        if (!zj.failed) printf("\nzip: writing the ZIP failed (is the card full?)\n");
        zj.failed = true;
        return false;
    }
    return true;
}

// The central directory entry (kept in memory until the end)
static bool cd_add(const char *zname, uint16_t method, uint32_t crc, uint32_t csize, uint32_t usize,
                   uint16_t time, uint16_t date, uint32_t offset, bool dir) {
    size_t nl = strlen(zname);
    if (zj.cd_len + 46 + nl > CD_MAX) { printf("\nzip: too many files for one ZIP here\n"); zj.failed = true; return false; }
    if (zj.entries >= 65535) { printf("\nzip: more than 65535 entries\n"); zj.failed = true; return false; }
    uint8_t *e = cd + zj.cd_len;
    memset(e, 0, 46);
    put32(e, 0x02014b50);
    put16(e + 4, 20);                           // made by: FAT (0), version 2.0
    put16(e + 6, 20);
    put16(e + 10, method);
    put16(e + 12, time);
    put16(e + 14, date);
    put32(e + 16, crc);
    put32(e + 20, csize);
    put32(e + 24, usize);
    put16(e + 28, (uint32_t)nl);
    put32(e + 38, dir ? 0x10 : 0x20);           // DOS attributes: folder / archive
    put32(e + 42, offset);
    memcpy(e + 46, zname, nl);
    zj.cd_len += 46 + (uint32_t)nl;
    zj.entries++;
    return true;
}

static bool local_header(const char *zname, uint16_t method, uint16_t time, uint16_t date) {
    uint8_t h[30];
    memset(h, 0, sizeof h);
    put32(h, 0x04034b50);
    put16(h + 4, 20);
    put16(h + 8, method);
    put16(h + 10, time);
    put16(h + 12, date);
    put16(h + 26, (uint32_t)strlen(zname));
    return fa_write(h, 30) && fa_write(zname, (UINT)strlen(zname));
}

// A path from the top of its drive ("./a" and "a" in \Docs: "/Docs/a"), to compare paths
static void abs_path(char *out, size_t n, const char *path) {
    char cwd[NAME_MAX + 1] = "/";
    if (path[0] != '/' && f_getcwd(cwd, sizeof cwd) != FR_OK) strcpy(cwd, "/");
    slashes(cwd);
    while (path[0] == '.' && path[1] == '/') path += 2;
    if (!strcmp(path, ".")) path = "";
    if (path[0] == '/') snprintf(out, n, "%s", path);
    else snprintf(out, n, "%s%s%s", cwd, strcmp(cwd, "/") ? "/" : "", path);
}

// One file: its path on the card, its name in the ZIP
static void add_file(const char *path, const char *zname, const FILINFO *fi) {
    if (zj.failed || stopped) return;
    char full[NAME_MAX + 1];
    abs_path(full, sizeof full, path);
    if (!strcasecmp(full, zj.zip_path)) return;     // (the ZIP itself)
    if (fi->fsize >= 0xFFFFFFFFull) { printf("\n  %s: 4 GB or more (left out)\n", zname); zj.skipped++; return; }
    if (f_tell(fa) >= 0xF0000000u) { printf("\nzip: the ZIP is near 4 GB (the most it can be here)\n"); zj.failed = true; return; }
    if (f_open(fb, path, FA_READ) != FR_OK) { printf("\n  %s: couldn't be read (left out)\n", zname); zj.skipped++; return; }
    zip_progress(zname, false);
    uint32_t offset = (uint32_t)f_tell(fa);
    bool deflate_it = zj.level > 0 && fi->fsize > 64 && !already_compressed(zname);
    uint16_t method = deflate_it ? 8 : 0;
    if (!local_header(zname, method, fi->ftime, fi->fdate)) { f_close(fb); return; }
    FSIZE_t data_at = f_tell(fa);
    uint32_t crc = 0, csize = 0, usize = 0;
    bool read_bad = false;
    if (deflate_it) {
        z_stream z;
        memset(&z, 0, sizeof z);
        z.zalloc = zalloc_arena;
        z.zfree = zfree_arena;
        arena_used = 0;
        if (deflateInit2(&z, zj.level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) { deflate_it = false; method = 0; }
        else {
            int flush = Z_NO_FLUSH, r = Z_OK;
            while (r != Z_STREAM_END && !zj.failed) {
                if (z.avail_in == 0 && flush != Z_FINISH) {
                    UINT got = 0;
                    if (f_read(fb, in_buf, BUF_SIZE, &got) != FR_OK) { read_bad = true; break; }
                    crc = (uint32_t)crc32(crc, in_buf, got);
                    usize += got;
                    z.next_in = in_buf;
                    z.avail_in = got;
                    if (got < BUF_SIZE) flush = Z_FINISH;
                    zj.in_total += got;
                    zip_progress(zname, false);
                    if (want_stop()) break;
                }
                z.next_out = out_buf;
                z.avail_out = BUF_SIZE;
                r = deflate(&z, flush);
                if (r == Z_STREAM_ERROR) { read_bad = true; break; }
                UINT n = BUF_SIZE - z.avail_out;
                if (n && fa_write(out_buf, n)) csize += n;
            }
            deflateEnd(&z);
            if (!read_bad && !zj.failed && !stopped && csize >= usize) {      // didn't shrink: stored instead
                f_lseek(fa, data_at);
                f_lseek(fb, 0);
                zj.in_total -= usize;
                csize = usize = crc = 0;
                method = 0;
                deflate_it = false;
            }
        }
    }
    if (!deflate_it && !read_bad && !zj.failed && !stopped) {
        for (;;) {
            UINT got = 0;
            if (f_read(fb, in_buf, BUF_SIZE, &got) != FR_OK) { read_bad = true; break; }
            if (!got) break;
            crc = (uint32_t)crc32(crc, in_buf, got);
            usize += got;
            zj.in_total += got;
            if (!fa_write(in_buf, got)) break;
            csize += got;
            zip_progress(zname, false);
            if (want_stop()) break;
        }
    }
    f_close(fb);
    if (zj.failed || stopped) return;
    if (read_bad) { printf("\nzip: %s couldn't be read\n", zname); zj.failed = true; return; }
    FSIZE_t end = f_tell(fa);
    uint8_t fix[16];                                // the local header's method, CRC and sizes
    put16(fix, method);
    if (f_lseek(fa, offset + 8) != FR_OK || !fa_write(fix, 2)) return;
    put32(fix, crc);
    put32(fix + 4, csize);
    put32(fix + 8, usize);
    if (f_lseek(fa, offset + 14) != FR_OK || !fa_write(fix, 12)) return;
    if (f_lseek(fa, end) != FR_OK) { zj.failed = true; return; }
    if (method == 0 && f_size(fa) > end) f_truncate(fa);     // (stored after all: what deflate wrote beyond goes)
    zj.out_total += csize;
    zj.files++;
    cd_add(zname, method, crc, csize, usize, fi->ftime, fi->fdate, offset, false);
}

static void add_folder_entry(const char *zname, const FILINFO *fi) {
    char n[NAME_MAX + 2];
    snprintf(n, sizeof n, "%s/", zname);
    uint32_t offset = (uint32_t)f_tell(fa);
    if (!local_header(n, 0, fi ? fi->ftime : 0, fi ? fi->fdate : 0)) return;
    cd_add(n, 0, 0, 0, 0, fi ? fi->ftime : 0, fi ? fi->fdate : 0, offset, true);
    zj.folders++;
}

// A folder and everything in it (depth-first; a DIR for each level, on the stack: 16 at most)
static void add_tree(const char *path, const char *zname, int depth) {
    if (zj.failed || stopped) return;
    if (depth > 16) { printf("\n  %s: too deep (left out)\n", zname); zj.skipped++; return; }
    if (zname[0]) {                                 // ("": the folder's contents, at the top of the ZIP)
        FILINFO self;
        memset(&self, 0, sizeof self);
        f_stat(path, &self);
        add_folder_entry(zname, &self);
    }
    DIR d;
    if (f_opendir(&d, path) != FR_OK) return;
    FILINFO fi;
    while (!zj.failed && !stopped && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (!strcmp(fi.fname, ".") || !strcmp(fi.fname, "..")) continue;
        if ((fi.fattrib & AM_SYS) && (fi.fattrib & AM_HID)) continue;       // ("System Volume Information")
        char p[NAME_MAX + 1], z[NAME_MAX + 1];
        if (snprintf(p, sizeof p, "%s/%s", strcmp(path, "/") ? path : "", fi.fname) >= (int)sizeof p ||
            snprintf(z, sizeof z, "%s%s%s", zname, zname[0] ? "/" : "", fi.fname) >= (int)sizeof z) { zj.skipped++; continue; }
        if (fi.fattrib & AM_DIR) add_tree(p, z, depth + 1);
        else add_file(p, z, &fi);
    }
    f_closedir(&d);
}

// One argument: a file, a folder, or a wildcard in a folder
static void add_item(const char *arg) {
    char path[NAME_MAX + 1];
    snprintf(path, sizeof path, "%s", arg);
    slashes(path);
    size_t l = strlen(path);
    while (l > 1 && path[l - 1] == '/') path[--l] = '\0';
    char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    if (strpbrk(base, "*?")) {                      // a wildcard: each match
        char folder[NAME_MAX + 1], pattern[80];
        snprintf(pattern, sizeof pattern, "%s", base);
        if (slash) { *slash = '\0'; snprintf(folder, sizeof folder, "%s", path[0] ? path : "/"); }
        else snprintf(folder, sizeof folder, ".");
        DIR d;
        FILINFO fi;
        int found = 0;
        for (FRESULT r = f_findfirst(&d, &fi, folder, pattern); r == FR_OK && fi.fname[0] && !zj.failed && !stopped;
             r = f_findnext(&d, &fi)) {
            char p[NAME_MAX + 1];
            if (snprintf(p, sizeof p, "%s/%s", folder, fi.fname) >= (int)sizeof p) continue;
            found++;
            if (fi.fattrib & AM_DIR) add_tree(p, fi.fname, 0);
            else add_file(p, fi.fname, &fi);
        }
        f_closedir(&d);
        if (!found) printf("\n  %s: nothing matches\n", arg);
        return;
    }
    if (!strcmp(path, ".") || !strcmp(path, "/") || !path[0]) { add_tree(path[0] ? path : "/", "", 0); return; }   // a whole folder: its contents
    FILINFO fi;
    if (f_stat(path, &fi) != FR_OK) { printf("\n  %s: not found\n", arg); zj.skipped++; return; }
    if (fi.fattrib & AM_DIR) add_tree(path, base, 0);
    else add_file(path, base, &fi);
}

// @LIST: each line an item
static void add_list(const char *list) {
    char lp[NAME_MAX + 1];
    snprintf(lp, sizeof lp, "%s", list);
    slashes(lp);
    FIL *fl = fb + 1;
    char *text = (char *)(WORK + LIST_OFS);
    UINT got = 0;
    if (f_open(fl, lp, FA_READ) != FR_OK) { printf("\n  @%s: not found\n", list); zj.skipped++; return; }
    f_read(fl, text, LIST_SIZE - 1, &got);
    f_close(fl);
    text[got] = '\0';
    if (!strcasecmp(lp, "/~ZIPLIST.TMP")) f_unlink(lp);   // (Files' list: done with)
    for (char *line = text, *next; line && *line && !zj.failed && !stopped; line = next) {
        next = strpbrk(line, "\r\n");
        if (next) { *next++ = '\0'; while (*next == '\r' || *next == '\n') next++; }
        if (*line) add_item(line);
    }
}

static void cmd_zip(void) {
    if (nargs < 2) {
        printf("Use: zip NAME.zip FILES-OR-FOLDERS... [/0-9] [/y]   (/0 stores, /9 smallest; 6 if not said)\n");
        return;
    }
    if (!work_begin("zip")) return;
    memset(&zj, 0, sizeof zj);
    zj.level = 6;
    for (char *c = sw; *c; c++) if (*c >= '0' && *c <= '9') zj.level = *c - '0';
    snprintf(zj.zip_path, sizeof zj.zip_path, "%s", args[0]);
    slashes(zj.zip_path);
    if (!strrchr(zj.zip_path, '.') || strrchr(zj.zip_path, '.') < strrchr(zj.zip_path, '/'))
        strncat(zj.zip_path, ".zip", sizeof zj.zip_path - strlen(zj.zip_path) - 1);
    FILINFO fi;
    if (f_stat(zj.zip_path, &fi) == FR_OK) {
        if (fi.fattrib & AM_DIR) { printf("zip: %s is a folder\n", args[0]); return; }
        if (!has_sw('y')) {
            char q[NAME_MAX + 40];
            snprintf(q, sizeof q, "%s is there already. Replace it", zj.zip_path);
            if (!ask_yes(q)) return;
        }
    }
    {                                               // (a full path, to know it when it turns up in a folder being added)
        char full[NAME_MAX + 1];
        abs_path(full, sizeof full, zj.zip_path);
        snprintf(zj.zip_path, sizeof zj.zip_path, "%s", full);
    }
    if (f_open(fa, zj.zip_path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { printf("zip: %s couldn't be made\n", args[0]); return; }
    uint64_t t0 = time_us_64();
    for (int i = 1; i < nargs && !zj.failed && !stopped; i++) {
        if (args[i][0] == '@' && args[i][1]) add_list(args[i] + 1);
        else add_item(args[i]);
    }
    if (!zj.failed && !stopped) {                    // the central directory and its end
        uint32_t cd_at = (uint32_t)f_tell(fa);
        uint8_t e[22];
        memset(e, 0, sizeof e);
        put32(e, 0x06054b50);
        put16(e + 8, zj.entries);
        put16(e + 10, zj.entries);
        put32(e + 12, zj.cd_len);
        put32(e + 16, cd_at);
        if (fa_write(cd, zj.cd_len)) fa_write(e, sizeof e);
    }
    FSIZE_t size = f_size(fa);
    if (f_close(fa) != FR_OK && !zj.failed) { printf("\nzip: writing the ZIP failed\n"); zj.failed = true; }
    printf("\r%60s\r", "");
    if (zj.failed || stopped) {
        f_unlink(zj.zip_path);
        printf("zip: %s (the unfinished ZIP was deleted)\n", stopped ? "stopped" : "failed");
        return;
    }
    char a[24], b[24];
    size_text(a, sizeof a, zj.in_total);
    size_text(b, sizeof b, size);
    double secs = (double)(time_us_64() - t0) / 1e6;
    printf("%s: %lu file%s", zj.zip_path, (unsigned long)zj.files, zj.files == 1 ? "" : "s");
    if (zj.folders) printf(", %lu folder%s", (unsigned long)zj.folders, zj.folders == 1 ? "" : "s");
    printf(", %s into %s", a, b);
    if (zj.in_total) printf(" (%d%%)", (int)(100.0 * (double)size / (double)zj.in_total + 0.5));
    printf(" in %.1f s\n", secs);
    if (zj.skipped) printf("%lu left out (see above)\n", (unsigned long)zj.skipped);
}

// ---------------------------------------------------------------------------
// unzip
// ---------------------------------------------------------------------------

typedef struct {
    uint64_t cd_at, cd_size, entries;
} zdir_t;

// The end of the central directory (and ZIP64's, if there is one)
static bool find_dir(zdir_t *zd) {
    FSIZE_t size = f_size(fa);
    if (size < 22) return false;
    uint32_t back = size > 65557 ? 65557 : (uint32_t)size;
    uint8_t *b = out_buf;                           // (64 KB: the output buffer and the room after it, free here)
    if (f_lseek(fa, size - back) != FR_OK) return false;
    UINT got;
    if (f_read(fa, b, back, &got) != FR_OK || got != back) return false;
    for (int i = (int)back - 22; i >= 0; i--) {
        if (get32(b + i) != 0x06054b50) continue;
        zd->entries = get16(b + i + 10);
        zd->cd_size = get32(b + i + 12);
        zd->cd_at = get32(b + i + 16);
        if (i >= 20 && get32(b + i - 20) == 0x07064b50) {          // ZIP64 locator: the ZIP64 end record
            uint64_t z64 = get64(b + i - 20 + 8);
            uint8_t r[56];
            if (f_lseek(fa, z64) == FR_OK && f_read(fa, r, sizeof r, &got) == FR_OK && got == sizeof r && get32(r) == 0x06064b50) {
                zd->entries = get64(r + 32);
                zd->cd_size = get64(r + 40);
                zd->cd_at = get64(r + 48);
            }
        }
        return zd->cd_at + zd->cd_size <= size;
    }
    return false;
}

typedef struct {
    char name[NAME_MAX + 1];
    uint16_t flags, method, time, date;
    uint32_t crc;
    uint64_t csize, usize, offset;
    bool dir, bad_name;
} zent_t;

// The next central directory entry (fa is positioned at it)
static bool next_entry(zent_t *e, FSIZE_t *pos) {
    uint8_t h[46];
    UINT got;
    if (f_lseek(fa, *pos) != FR_OK || f_read(fa, h, 46, &got) != FR_OK || got != 46 || get32(h) != 0x02014b50) return false;
    uint32_t nl = get16(h + 28), xl = get16(h + 30), cl = get16(h + 32);
    e->flags = (uint16_t)get16(h + 8);
    e->method = (uint16_t)get16(h + 10);
    e->time = (uint16_t)get16(h + 12);
    e->date = (uint16_t)get16(h + 14);
    e->crc = get32(h + 16);
    e->csize = get32(h + 20);
    e->usize = get32(h + 24);
    e->offset = get32(h + 42);
    uint8_t nm[NAME_MAX + 1];
    uint32_t take = nl > NAME_MAX ? NAME_MAX : nl;
    if (f_read(fa, nm, take, &got) != FR_OK || got != take) return false;
    nm[take] = '\0';
    e->bad_name = nl > NAME_MAX;
    snprintf(e->name, sizeof e->name, "%s", (char *)nm);
    if (xl && f_lseek(fa, *pos + 46 + nl) == FR_OK) {           // ZIP64 sizes and offset
        uint8_t x[256];
        uint32_t xt = xl > sizeof x ? sizeof x : xl;
        if (f_read(fa, x, xt, &got) == FR_OK && got == xt) {
            for (uint32_t i = 0; i + 4 <= xt; ) {
                uint32_t id = get16(x + i), sz = get16(x + i + 2);
                if (id == 0x0001) {
                    uint32_t k = i + 4;
                    if (e->usize == ULIMIT && k + 8 <= i + 4 + sz) { e->usize = get64(x + k); k += 8; }
                    if (e->csize == ULIMIT && k + 8 <= i + 4 + sz) { e->csize = get64(x + k); k += 8; }
                    if (e->offset == ULIMIT && k + 8 <= i + 4 + sz) { e->offset = get64(x + k); k += 8; }
                }
                i += 4 + sz;
            }
        }
    }
    *pos += 46 + nl + xl + cl;
    size_t l = strlen(e->name);
    e->dir = l && (e->name[l - 1] == '/' || e->name[l - 1] == '\\');
    return true;
}

// Is this name safe to put under DEST? (also: '\' to '/', characters FAT can't have to '_')
static bool safe_name(char *n) {
    slashes(n);
    if (n[0] == '/' || (n[0] && n[1] == ':')) return false;
    for (char *seg = n; *seg; ) {
        char *end = strchr(seg, '/');
        size_t len = end ? (size_t)(end - seg) : strlen(seg);
        if ((len == 2 && seg[0] == '.' && seg[1] == '.') || (len == 1 && seg[0] == '.')) return false;
        if (!end) break;
        seg = end + 1;
    }
    for (char *c = n; *c; c++) if (strchr("<>:\"|?*", *c) || (unsigned char)*c < 32) *c = '_';
    return true;
}

// Every folder in 'path' up to its last part
static void make_folders(const char *path) {
    char p[NAME_MAX + 1];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = '\0';
        f_mkdir(p);
        *s = '/';
    }
}

// The data of entry e: from fa (at its data), through inflate if need be, to out (NULL: only checked)
static int pull(const zent_t *e, FIL *out, uint64_t *done_total) {
    uint8_t lh[30];
    UINT got;
    if (f_lseek(fa, e->offset) != FR_OK || f_read(fa, lh, 30, &got) != FR_OK || got != 30 || get32(lh) != 0x04034b50) return -1;
    if (f_lseek(fa, e->offset + 30 + get16(lh + 26) + get16(lh + 28)) != FR_OK) return -1;
    uint32_t crc = 0;
    uint64_t left = e->csize, made = 0;
    UINT put;
    if (e->method == 0) {
        while (left) {
            UINT want = left > BUF_SIZE ? BUF_SIZE : (UINT)left;
            if (f_read(fa, in_buf, want, &got) != FR_OK || got != want) return -1;
            crc = (uint32_t)crc32(crc, in_buf, got);
            if (out && (f_write(out, in_buf, got, &put) != FR_OK || put != got)) return -2;
            left -= got;
            made += got;
            *done_total += got;
            if (want_stop()) return -3;
        }
    } else {
        z_stream z;
        memset(&z, 0, sizeof z);
        z.zalloc = zalloc_arena;
        z.zfree = zfree_arena;
        arena_used = 0;
        // (this zlib's inflate is PNGdec's: its state and 32 KB window come from the caller)
        struct inflate_state *st = zalloc_arena(NULL, 1, sizeof(struct inflate_state));
        uint8_t *win = zalloc_arena(NULL, 1, 32768);
        if (!st || !win) return -1;
        memset(st, 0, sizeof *st);
        st->window = win;
        z.state = (struct internal_state *)st;
        if (inflateInit2(&z, -15) != Z_OK) return -1;
        int r = Z_OK;
        while (r != Z_STREAM_END) {
            if (z.avail_in == 0) {
                if (!left) { r = Z_DATA_ERROR; break; }
                UINT want = left > BUF_SIZE ? BUF_SIZE : (UINT)left;
                if (f_read(fa, in_buf, want, &got) != FR_OK || got != want) { r = Z_DATA_ERROR; break; }
                left -= got;
                z.next_in = in_buf;
                z.avail_in = got;
            }
            z.next_out = out_buf;
            z.avail_out = BUF_SIZE;
            r = inflate(&z, Z_NO_FLUSH, 0);
            if (r != Z_OK && r != Z_STREAM_END) break;
            UINT n = BUF_SIZE - z.avail_out;
            crc = (uint32_t)crc32(crc, out_buf, n);
            if (n && out && (f_write(out, out_buf, n, &put) != FR_OK || put != n)) { inflateEnd(&z); return -2; }
            made += n;
            *done_total += n;
            if (want_stop()) { inflateEnd(&z); return -3; }
        }
        inflateEnd(&z);
        if (r != Z_STREAM_END) return -1;
    }
    if (made != e->usize || crc != e->crc) return -4;
    return 0;
}

static void cmd_unzip(void) {
    if (nargs < 1) {
        printf("Use: unzip NAME.zip [DEST] [/y]  (/l lists, /t tests)\n"
               "     DEST: where to put it (a folder named after the ZIP if not said; . is here)\n");
        return;
    }
    if (!work_begin("unzip")) return;
    bool list = has_sw('l'), test = has_sw('t'), all_yes = has_sw('y');
    char zpath[NAME_MAX + 1];
    snprintf(zpath, sizeof zpath, "%s", args[0]);
    slashes(zpath);
    if (f_open(fa, zpath, FA_READ) != FR_OK) {
        strncat(zpath, ".zip", sizeof zpath - strlen(zpath) - 1);
        if (f_open(fa, zpath, FA_READ) != FR_OK) { printf("unzip: %s not found\n", args[0]); return; }
    }
    zdir_t zd;
    if (!find_dir(&zd)) { f_close(fa); printf("unzip: %s isn't a ZIP (or it's damaged: no directory at its end)\n", zpath); return; }
    char dest[NAME_MAX + 1] = "";
    if (!list && !test) {
        if (nargs >= 2) snprintf(dest, sizeof dest, "%s", args[1]);
        else {                                      // beside the ZIP, named after it
            snprintf(dest, sizeof dest, "%s", zpath);
            char *dot = strrchr(dest, '.');
            if (dot && (!strrchr(dest, '/') || dot > strrchr(dest, '/'))) *dot = '\0';
        }
        slashes(dest);
        size_t l = strlen(dest);
        while (l > 1 && dest[l - 1] == '/') dest[--l] = '\0';
        if (strcmp(dest, ".")) {
            make_folders(dest);
            f_mkdir(dest);
            FILINFO fi;
            if (f_stat(dest, &fi) != FR_OK || !(fi.fattrib & AM_DIR)) { f_close(fa); printf("unzip: %s couldn't be made as a folder\n", dest); return; }
        }
    }
    if (list) printf("    Length  Packed  Date       Time   Name\n");
    FSIZE_t pos = zd.cd_at;
    uint64_t total_u = 0, total_c = 0, done = 0;
    uint32_t files = 0, folders = 0, skipped = 0, errors = 0, kept = 0;
    zent_t *e = (zent_t *)(WORK + CD_OFS);           // (in PSRAM)
    uint64_t t0 = time_us_64();
    for (uint64_t i = 0; i < zd.entries && !stopped; i++) {
        if (!next_entry(e, &pos)) { printf("\nunzip: the directory is damaged after %llu entries\n", (unsigned long long)i); errors++; break; }
        if (list) {
            char when[24];
            int h = e->time >> 11;
            snprintf(when, sizeof when, "%04d-%02d-%02d %2d:%02d", 1980 + (e->date >> 9), (e->date >> 5) & 15, e->date & 31, h, (e->time >> 5) & 63);
            printf("%10llu %7d%% %s  %s%s\n", (unsigned long long)e->usize,
                   e->usize ? (int)(100 - (100 * e->csize + e->usize / 2) / e->usize) : 0, when, e->name,
                   e->flags & 1 ? "  (encrypted)" : e->method != 0 && e->method != 8 ? "  (method not handled)" : "");
            total_u += e->usize;
            total_c += e->csize;
            if (e->dir) folders++; else files++;
            if (console_key_pressed() && time_us_64() > grace_until) stopped = true;
            continue;
        }
        char nm[NAME_MAX + 1];
        snprintf(nm, sizeof nm, "%s", e->name);
        if (e->bad_name || !safe_name(nm)) { printf("\n  %s: not a safe name (left out)\n", e->name); skipped++; continue; }
        if (e->dir) {
            if (!test) {
                char p[NAME_MAX + 1];
                size_t l = strlen(nm);
                if (l) nm[l - 1] = '\0';
                if (snprintf(p, sizeof p, "%s/%s", dest, nm) < (int)sizeof p) { make_folders(p); f_mkdir(p); }
            }
            folders++;
            continue;
        }
        if (e->flags & 1) { printf("\n  %s: encrypted (left out)\n", nm); skipped++; continue; }
        if (e->method != 0 && e->method != 8) { printf("\n  %s: compressed a way this doesn't read (%u; left out)\n", nm, e->method); skipped++; continue; }
        uint64_t now = time_us_64();
        if (now - last_shown > 400000) {
            last_shown = now;
            char a[24];
            size_text(a, sizeof a, done);
            printf("\r  %lu file%s, %s: %-32.32s", (unsigned long)files, files == 1 ? "" : "s", a, nm);
            fflush(stdout);
        }
        if (test) {
            int r = pull(e, NULL, &done);
            if (r == -3) break;
            if (r) { printf("\n  %s: %s\n", nm, r == -4 ? "CRC doesn't match (damaged)" : "can't be read (damaged)"); errors++; }
            else files++;
            continue;
        }
        char p[NAME_MAX + 1];
        if (snprintf(p, sizeof p, "%s/%s", dest, nm) >= (int)sizeof p) { printf("\n  %s: the path is too long (left out)\n", nm); skipped++; continue; }
        make_folders(p);
        FILINFO fi;
        if (f_stat(p, &fi) == FR_OK) {
            if (fi.fattrib & AM_DIR) { printf("\n  %s: a folder has that name (left out)\n", nm); skipped++; continue; }
            if (!all_yes) {
                char q[NAME_MAX + 40];
                printf("\n");
                snprintf(q, sizeof q, "%s is there already. Replace it", p);
                int a = ask_yes(q);
                if (stopped) break;
                if (a == 2) all_yes = true;
                else if (!a) { kept++; continue; }
            }
            if (fi.fattrib & AM_RDO) f_chmod(p, 0, AM_RDO);
        }
        if (f_open(fb, p, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { printf("\n  %s: couldn't be made\n", p); errors++; continue; }
        int r = pull(e, fb, &done);
        bool ok = f_close(fb) == FR_OK && r == 0;
        if (!ok) {
            f_unlink(p);
            if (r == -3) break;
            printf("\n  %s: %s\n", nm, r == -2 ? "writing failed (is the card full?)" : r == -4 ? "CRC doesn't match (damaged; left out)" :
                                       "can't be read (damaged; left out)");
            errors++;
            if (r == -2) break;
            continue;
        }
        FILINFO t;
        t.fdate = e->date;
        t.ftime = e->time;
        f_utime(p, &t);
        files++;
    }
    f_close(fa);
    printf("\r%60s\r", "");
    if (list) {
        printf("%10llu %7d%%  %lu file%s, %lu folder%s\n", (unsigned long long)total_u,
               total_u ? (int)(100 - (100 * total_c + total_u / 2) / total_u) : 0,
               (unsigned long)files, files == 1 ? "" : "s", (unsigned long)folders, folders == 1 ? "" : "s");
        return;
    }
    if (stopped) { printf("unzip: stopped (what was finished is kept)\n"); return; }
    char a[24];
    size_text(a, sizeof a, done);
    double secs = (double)(time_us_64() - t0) / 1e6;
    if (test) printf("%s: %lu file%s, %s, in %.1f s: %s\n", zpath, (unsigned long)files, files == 1 ? "" : "s", a, secs,
                     errors ? "DAMAGED (see above)" : "all good");
    else {
        printf("%lu file%s, %s, into %s in %.1f s\n", (unsigned long)files, files == 1 ? "" : "s", a,
               strcmp(dest, ".") ? dest : "this folder", secs);
        if (kept) printf("%lu kept as they were (not replaced)\n", (unsigned long)kept);
    }
    if (skipped) printf("%lu left out (see above)\n", (unsigned long)skipped);
    if (errors && !test) printf("%lu couldn't be taken out (see above)\n", (unsigned long)errors);
}

bool zip_handle(const char *line, void (*idle)(void)) {
    bool is_zip = !strncmp(line, "zip", 3) && (line[3] == ' ' || !line[3]);
    bool is_unzip = !strncmp(line, "unzip", 5) && (line[5] == ' ' || !line[5]);
    if (!is_zip && !is_unzip) return false;
    idle_fn = idle;
    split(line + (is_zip ? 3 : 5));
    if (is_zip) cmd_zip(); else cmd_unzip();
    return true;
}
