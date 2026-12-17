// 'backup thumbN [/copy]': the whole SD card to a USB thumb drive, as one
// ZIP file (stored: the files as they are, no compression) or as a folder.
// See backup.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "rtc.h"
#include "zlib.h"                   // crc32
#include "backup.h"
#include "eeprom.h"

#ifdef SHRED_HOST
#define BK_PSRAM
#else
#include "pico/platform/sections.h"
#define BK_PSRAM __uninitialized_psram("backup")    // internal RAM is scarce
#endif

#define MAX_DEPTH   16
#define PATH_MAX_B  600
#define BUF_SIZE    16384                   // from the heap while backing up
#define TOP_FOLDER  "SDBACKUP"
#ifndef Z64
#define Z64         0xFFFFFFFFull           // sizes and places from here on: ZIP64 (lower to test it)
#endif

static FIL     BK_PSRAM fin, fout, fcd;
static DIR     BK_PSRAM dirs[MAX_DEPTH];
static FILINFO BK_PSRAM fi;
static char    BK_PSRAM rel[PATH_MAX_B];    // the path on the card, without the leading /
static char    BK_PSRAM path_a[PATH_MAX_B + 64], path_b[PATH_MAX_B + 64];
static char    BK_PSRAM zname[PATH_MAX_B + 2];       // (core 0's stack is small: big things live here)
static FILINFO BK_PSRAM fi_t;

static void (*idle)(void);
static bool busy;                           // a backup (here, or a download from the web page) is going

// The web page's download: what's on the card is listed here first, and
// each file's CRC noted as it goes (for the ZIP's directory at the end)
#define LIST_NAME   "/~BKLIST.TMP"
#define CRC_NAME    "/~BKCRC.TMP"

// ---------------------------------------------------------------------------
// Going through the card: every folder and file, folders first (before
// what's in them). fn returns false to stop.
// ---------------------------------------------------------------------------

typedef bool (*visit_fn)(const FILINFO *f, void *ctx);

static int deep_skipped;

static FRESULT walk(visit_fn fn, void *ctx) {
    int depth = 0;
    size_t len[MAX_DEPTH];
    rel[0] = '\0';
    len[0] = 0;
    deep_skipped = 0;
    FRESULT r = f_opendir(&dirs[0], "/");
    if (r != FR_OK) return r;
    for (;;) {
        r = f_readdir(&dirs[depth], &fi);
        if (r != FR_OK || !fi.fname[0]) {                   // this folder is done
            f_closedir(&dirs[depth]);
            if (r != FR_OK) { while (depth-- > 0) f_closedir(&dirs[depth]); return r; }
            if (depth == 0) return FR_OK;
            depth--;
            rel[len[depth]] = '\0';
            continue;
        }
        if (depth == 0 && (!strcasecmp(fi.fname, "thumb1") || !strcasecmp(fi.fname, "thumb2") ||  // (the thumb drives show here too)
                           !strcasecmp(fi.fname, "System Volume Information") ||
                           !strcasecmp(fi.fname, LIST_NAME + 1) || !strcasecmp(fi.fname, CRC_NAME + 1))) continue;
        size_t at = len[depth], n = strlen(fi.fname);
        if (at + n + 2 >= PATH_MAX_B) { deep_skipped++; continue; }
        if (at) rel[at++] = '/';
        memcpy(rel + at, fi.fname, n + 1);
        if (!fn(&fi, ctx)) {
            while (depth >= 0) f_closedir(&dirs[depth--]);
            return FR_OK;
        }
        if (fi.fattrib & AM_DIR) {
            if (depth + 1 >= MAX_DEPTH) { deep_skipped++; rel[len[depth]] = '\0'; continue; }
            snprintf(path_a, sizeof path_a, "/%s", rel);
            if (f_opendir(&dirs[depth + 1], path_a) == FR_OK) {
                depth++;
                len[depth] = at + n;
                continue;
            }
            deep_skipped++;
        }
        rel[len[depth]] = '\0';
    }
}

// ---------------------------------------------------------------------------
// Counting first
// ---------------------------------------------------------------------------

typedef struct {
    uint32_t files, folders;
    uint64_t bytes, names;          // names: the paths' lengths, for the ZIP's own space
    uint64_t on_disk;               // with the thumb drive's clusters (a folder copy)
    uint64_t largest;
    uint32_t cluster;
} scan_t;

static bool count_one(const FILINFO *f, void *ctx) {
    scan_t *s = ctx;
    s->names += strlen(rel) + 1;
    if (f->fattrib & AM_DIR) { s->folders++; s->on_disk += s->cluster; }
    else {
        s->files++;
        s->bytes += f->fsize;
        s->on_disk += (f->fsize + s->cluster - 1) / s->cluster * s->cluster;
        if (f->fsize > s->largest) s->largest = f->fsize;
    }
    if ((s->files + s->folders) % 200 == 0) {
        printf("\r  Counting: %lu files, %llu MB\x1b[K", (unsigned long)s->files, (unsigned long long)(s->bytes >> 20));
        fflush(stdout);
        if (idle) idle();
    }
    return !console_key_pressed();
}

// ---------------------------------------------------------------------------
// Progress
// ---------------------------------------------------------------------------

typedef struct {
    uint64_t total, done;
    uint64_t t0, shown;
    uint32_t files_done, folders_done, failed;
    bool stopped, declined;
    bool must_ask;                  // no speed known yet: measure the first seconds, then ask
    uint64_t ask_at, grace_until;   // ... when; and keys before this don't stop it
    char failed_names[5][64];
    uint8_t *buf;
    bool zip;
    // ZIP
    uint64_t cd_entries, cd_size;
    FRESULT err;
} job_t;

static void progress(job_t *j, bool force) {
    uint64_t now = time_us_64();
    if (!force && now - j->shown < 500000) return;
    j->shown = now;
    double secs = (double)(now - j->t0) / 1e6;
    double rate = secs > 0.5 ? (double)j->done / secs : 0;              // bytes a second
    char left[24] = "";
    if (rate > 1000 && j->total > j->done) {
        uint32_t s = (uint32_t)((double)(j->total - j->done) / rate);
        if (s >= 3600) snprintf(left, sizeof left, "%lu h %02lu min left", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60));
        else snprintf(left, sizeof left, "%lu:%02lu left", (unsigned long)(s / 60), (unsigned long)(s % 60));
    }
    int pct = j->total ? (int)(j->done * 100 / j->total) : 100;
    printf("\r  %3d%%  %llu of %llu MB  %lu KB/s  %s\x1b[K", pct, (unsigned long long)(j->done >> 20),
           (unsigned long long)(j->total >> 20), (unsigned long)(rate / 1024), left);
    fflush(stdout);
}

static void note_failure(job_t *j, const char *what) {
    if (j->failed < 5) snprintf(j->failed_names[j->failed], sizeof j->failed_names[0], "%s", what);
    j->failed++;
}

// One file's bytes from fin to fout (crc: its CRC-32 too). False to stop
// everything (a key, or the thumb drive failed); *read_ok false if the card
// couldn't be read (that file is left out).
static bool ask_yes(const char *question);
static void duration(uint64_t secs, char *out, size_t n);

// Measured for a few seconds: say how long the rest will take, and ask
static bool ask_now(job_t *j) {
    j->must_ask = false;
    uint64_t now = time_us_64();
    double secs = (double)(now - j->t0) / 1e6;
    uint32_t rate = secs > 0 ? (uint32_t)((double)j->done / secs) : 0;
    char d[32] = "a while";
    if (rate) duration((j->total - j->done) / rate, d, sizeof d);
    printf("\n  Measured %lu KB/s: about %s more.\n", (unsigned long)(rate / 1024), d);
    bool go = ask_yes("Keep going");
    uint64_t asked = time_us_64() - now;
    j->t0 += asked;                                 // (the time spent asking isn't backing up)
    j->grace_until = time_us_64() + 1000000;
    if (!go) { j->stopped = j->declined = true; return false; }
    return true;
}

static bool pump_file(job_t *j, uint32_t *crc, bool *read_ok) {
    *read_ok = true;
    UINT got, put;
    for (;;) {
        FRESULT r = f_read(&fin, j->buf, BUF_SIZE, &got);
        if (r != FR_OK) { *read_ok = false; return true; }
        if (!got) return true;
        if (crc) *crc = (uint32_t)crc32(*crc, j->buf, got);
        r = f_write(&fout, j->buf, got, &put);
        if (r != FR_OK || put < got) { j->err = r != FR_OK ? r : FR_DENIED; return false; }
        j->done += got;
        progress(j, false);
        if (idle) idle();
        if (j->must_ask && time_us_64() >= j->ask_at && !ask_now(j)) return false;
        if (console_key_pressed() && time_us_64() > j->grace_until) { j->stopped = true; return false; }   // (not the Enter after a 'y')
    }
}

// ---------------------------------------------------------------------------
// A ZIP file. Each file: a local header, then its bytes (its CRC is written
// into the header afterwards). The central directory goes to a second file
// as we go, and is added at the end. Big archives (4 GB and over, or 65535
// entries and over) use ZIP64.
// ---------------------------------------------------------------------------

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static bool zwrite(FIL *f, const void *d, UINT n, job_t *j) {
    UINT put;
    FRESULT r = f_write(f, d, n, &put);
    if (r != FR_OK || put < n) { j->err = r != FR_OK ? r : FR_DENIED; return false; }
    return true;
}

// The central directory entry for one file or folder
static bool zip_central(job_t *j, const char *name, size_t nlen, uint32_t crc, uint64_t size, uint64_t off,
                        WORD date, WORD time, BYTE attr) {
    uint8_t h[46], x[28];
    int xl = 4;
    bool big_size = size >= Z64, big_off = off >= Z64;
    if (big_size) { put64(x + xl, size); put64(x + xl + 8, size); xl += 16; }
    if (big_off) { put64(x + xl, off); xl += 8; }
    if (xl == 4) xl = 0;
    else { put16(x, 0x0001); put16(x + 2, (uint32_t)(xl - 4)); }
    memset(h, 0, sizeof h);
    put32(h, 0x02014b50);
    put16(h + 4, xl ? 45 : 20);                             // made by: MS-DOS, version 2.0 (4.5: ZIP64)
    put16(h + 6, xl ? 45 : 20);
    put16(h + 12, time);
    put16(h + 14, date);
    put32(h + 16, crc);
    put32(h + 20, big_size ? 0xFFFFFFFFu : (uint32_t)size);
    put32(h + 24, big_size ? 0xFFFFFFFFu : (uint32_t)size);
    put16(h + 28, (uint32_t)nlen);
    put16(h + 30, (uint32_t)xl);
    put32(h + 38, attr & (AM_RDO | AM_HID | AM_SYS | AM_DIR | AM_ARC));
    put32(h + 42, big_off ? 0xFFFFFFFFu : (uint32_t)off);
    if (!zwrite(&fcd, h, 46, j) || !zwrite(&fcd, name, (UINT)nlen, j) || (xl && !zwrite(&fcd, x, (UINT)xl, j))) return false;
    j->cd_entries++;
    j->cd_size += 46 + nlen + (uint64_t)xl;
    return true;
}

static bool zip_one(const FILINFO *f, void *ctx) {
    job_t *j = ctx;
    bool dir = f->fattrib & AM_DIR;
    char *name = zname;
    size_t nlen = strlen(rel);
    memcpy(name, rel, nlen + 1);
    if (dir) { name[nlen++] = '/'; name[nlen] = '\0'; }
    WORD date = f->fdate, time = f->ftime;
    BYTE attr = f->fattrib;
    uint64_t size = dir ? 0 : f->fsize;
    uint64_t off = f_tell(&fout);
    if (!dir) {
        snprintf(path_a, sizeof path_a, "/%s", rel);
        if (f_open(&fin, path_a, FA_READ) != FR_OK) { note_failure(j, rel); return true; }
    }
    uint8_t h[30], x[20];
    bool big = size >= Z64;
    memset(h, 0, sizeof h);
    put32(h, 0x04034b50);
    put16(h + 4, big ? 45 : 20);
    put16(h + 10, time);
    put16(h + 12, date);
    put32(h + 18, big ? 0xFFFFFFFFu : (uint32_t)size);
    put32(h + 22, big ? 0xFFFFFFFFu : (uint32_t)size);
    put16(h + 26, (uint32_t)nlen);
    put16(h + 28, big ? 20 : 0);
    if (big) { put16(x, 0x0001); put16(x + 2, 16); put64(x + 4, size); put64(x + 12, size); }
    if (!zwrite(&fout, h, 30, j) || !zwrite(&fout, name, (UINT)nlen, j) || (big && !zwrite(&fout, x, 20, j))) {
        if (!dir) f_close(&fin);
        return false;
    }
    uint32_t crc = 0;
    if (!dir) {
        bool read_ok;
        bool go = pump_file(j, &crc, &read_ok);
        uint64_t got = f_tell(&fin);
        f_close(&fin);
        if (!go) return false;
        if (!read_ok || got != size) {                      // the card couldn't be read: leave it out
            note_failure(j, rel);
            j->done += size - (got < size ? got : size);
            if (f_lseek(&fout, off) != FR_OK || f_truncate(&fout) != FR_OK) { j->err = FR_DISK_ERR; return false; }
            return true;
        }
        uint8_t c[4];                                       // the CRC, into the header
        put32(c, crc);
        uint64_t end = f_tell(&fout);
        if (f_lseek(&fout, off + 14) != FR_OK || !zwrite(&fout, c, 4, j) || f_lseek(&fout, end) != FR_OK) {
            if (!j->err) j->err = FR_DISK_ERR;
            return false;
        }
        j->files_done++;
    } else j->folders_done++;
    return zip_central(j, name, nlen, crc, size, off, date, time, attr);
}

// The central directory (from its file) and the end records
static bool zip_finish(job_t *j, const char *cd_path) {
    uint64_t cd_off = f_tell(&fout);
    f_close(&fcd);
    if (f_open(&fcd, cd_path, FA_READ) != FR_OK) { j->err = FR_DISK_ERR; return false; }
    UINT got;
    FRESULT r;
    while ((r = f_read(&fcd, j->buf, BUF_SIZE, &got)) == FR_OK && got) {
        if (!zwrite(&fout, j->buf, got, j)) { f_close(&fcd); return false; }
        if (idle) idle();
    }
    f_close(&fcd);
    if (r != FR_OK) { j->err = r; return false; }
    uint64_t z64_at = f_tell(&fout);
    bool z64 = j->cd_entries >= 0xFFFF || j->cd_size >= Z64 || cd_off >= Z64;
    uint8_t e[56];
    if (z64) {
        memset(e, 0, 56);                                   // ZIP64 end of central directory
        put32(e, 0x06064b50);
        put64(e + 4, 44);
        put16(e + 12, 45);
        put16(e + 14, 45);
        put64(e + 24, j->cd_entries);
        put64(e + 32, j->cd_entries);
        put64(e + 40, j->cd_size);
        put64(e + 48, cd_off);
        if (!zwrite(&fout, e, 56, j)) return false;
        memset(e, 0, 20);                                   // ... and where it is
        put32(e, 0x07064b50);
        put64(e + 8, z64_at);
        put32(e + 16, 1);
        if (!zwrite(&fout, e, 20, j)) return false;
    }
    memset(e, 0, 22);
    put32(e, 0x06054b50);
    uint32_t n = j->cd_entries >= 0xFFFF ? 0xFFFF : (uint32_t)j->cd_entries;
    put16(e + 8, n);
    put16(e + 10, n);
    put32(e + 12, z64 ? 0xFFFFFFFFu : (uint32_t)j->cd_size);
    put32(e + 16, z64 ? 0xFFFFFFFFu : (uint32_t)cd_off);
    return zwrite(&fout, e, 22, j);
}

// ---------------------------------------------------------------------------
// A folder copy
// ---------------------------------------------------------------------------

static const char *copy_root;

static bool copy_one(const FILINFO *f, void *ctx) {
    job_t *j = ctx;
    snprintf(path_b, sizeof path_b, "%s/%s", copy_root, rel);
    if (f->fattrib & AM_DIR) {
        FRESULT r = f_mkdir(path_b);
        if (r != FR_OK && r != FR_EXIST) { j->err = r; return false; }
        j->folders_done++;
        return true;
    }
    WORD date = f->fdate, time = f->ftime;
    BYTE attr = f->fattrib;
    uint64_t size = f->fsize;
    snprintf(path_a, sizeof path_a, "/%s", rel);
    if (f_open(&fin, path_a, FA_READ) != FR_OK) { note_failure(j, rel); j->done += size; return true; }
    FRESULT r = f_open(&fout, path_b, FA_WRITE | FA_CREATE_ALWAYS);
    if (r != FR_OK) { f_close(&fin); j->err = r; return false; }
    bool read_ok;
    bool go = pump_file(j, NULL, &read_ok);
    uint64_t got = f_tell(&fin);
    f_close(&fin);
    FRESULT rc = f_close(&fout);
    if (!go) { f_unlink(path_b); return false; }
    if (rc != FR_OK) { j->err = rc; return false; }
    if (!read_ok || got != size) {
        note_failure(j, rel);
        j->done += size - (got < size ? got : size);
        f_unlink(path_b);
        return true;
    }
    fi_t.fdate = date;                                      // the same date, and read-only/hidden as before
    fi_t.ftime = time;
    f_utime(path_b, &fi_t);
    f_chmod(path_b, attr & (AM_RDO | AM_HID | AM_SYS | AM_ARC), AM_RDO | AM_HID | AM_SYS | AM_ARC);
    j->files_done++;
    return true;
}

// ---------------------------------------------------------------------------
// The command
// ---------------------------------------------------------------------------

static void usage(void) {
    printf("Usage: backup thumbN [/copy] [/y]\n");
    printf("  The whole SD card to USB thumb drive N, as one ZIP file (the files as they\n");
    printf("  are, not compressed): \\thumbN\\" TOP_FOLDER "\\SD-YYYYMMDD-HHMM.ZIP. /copy: a\n");
    printf("  folder of that name instead. The space is checked first; it asks before\n");
    printf("  going on, with how long it will take (/y: it doesn't). Any key stops it.\n");
    for (int n = 1; n <= 2; n++) {
        DWORD fc;
        FATFS *fs;
        char d[12];
        snprintf(d, sizeof d, "/thumb%d", n);
        if (f_getfree(d, &fc, &fs) == FR_OK)
            printf("  thumb%d: %llu MB free\n", n, (unsigned long long)((uint64_t)fc * fs->csize * FF_MIN_SS >> 20));
    }
}

static const char *mb(uint64_t b, char *out) {
    if (b < (10u << 20)) snprintf(out, 24, "%llu KB", (unsigned long long)((b + 1023) >> 10));
    else snprintf(out, 24, "%llu MB", (unsigned long long)((b + (1u << 19)) >> 20));
    return out;
}

// The last backup's speed to a thumb drive (bytes a second), for the next
// estimate. Without one, the backup measures its own first seconds and asks
// then: a short test write was half again too hopeful (a backup also makes
// each file's entry and goes back to put its CRC in, reads the card, and
// lets the network and the screen carry on).
//
// Both speeds (USB and the web page's downloads) are kept in the EEPROM, so
// they outlast a restart: "BK", version 1, the USB speed, the web speed (u32
// bytes a second, little-endian), when the last backup finished (a FAT
// date and time, 0: none; this was a spare u32), a check byte. 16 bytes, just
// below the settings record.
#define RATES_ADDR  0x0E28
static uint32_t usb_rate, web_rate, last_done;
static bool rates_loaded;

static uint8_t rates_check(const uint8_t *r) { uint8_t c = 0x5A; for (int i = 0; i < 15; i++) c ^= r[i]; return c; }

static void rates_load(void) {
    if (rates_loaded) return;
    rates_loaded = true;
    uint8_t r[16];
    if (!eeprom_present() || !eeprom_read(RATES_ADDR, r, sizeof r)) return;
    if (r[0] != 'B' || r[1] != 'K' || r[2] != 1 || r[15] != rates_check(r)) return;
    memcpy(&usb_rate, r + 3, 4);
    memcpy(&web_rate, r + 7, 4);
    memcpy(&last_done, r + 11, 4);
}

static void rates_save(void) {
    uint8_t r[16] = { 'B', 'K', 1 };
    memcpy(r + 3, &usb_rate, 4);
    memcpy(r + 7, &web_rate, 4);
    memcpy(r + 11, &last_done, 4);
    r[15] = rates_check(r);
    if (eeprom_present()) eeprom_write(RATES_ADDR, r, sizeof r);
}

uint32_t backup_web_rate(void) { rates_load(); return web_rate; }
uint32_t backup_usb_rate(void) { rates_load(); return usb_rate; }
uint32_t backup_last_time(void) { rates_load(); return last_done; }

void backup_note_web_rate(uint32_t rate) {
    rates_load();
    if (rate) web_rate = rate;                  // (0: too short to measure)
    last_done = get_fattime();                  // (called when a whole download went)
    rates_save();
}

static bool ask_yes(const char *question) {
    if (console_current_session() < 0) return false;   // (no one to answer: a scheduled task, start-up)
    fflush(stdout);
    console_raw_write(question, (int)strlen(question));
    console_raw_write(" (y/n)? ", 8);
    int c;
    do { c = console_raw_getc(-1); } while (c != 'y' && c != 'Y' && c != 'n' && c != 'N' && c != 3 && c != '\r');
    bool yes = (c == 'y' || c == 'Y');
    console_raw_write(yes ? "y\r\n" : "n\r\n", 3);
    return yes;
}

static void duration(uint64_t secs, char *out, size_t n) {
    if (secs < 90) snprintf(out, n, "%lu seconds", (unsigned long)secs);
    else if (secs < 5400) snprintf(out, n, "%lu minutes", (unsigned long)((secs + 30) / 60));
    else snprintf(out, n, "%lu h %02lu min", (unsigned long)(secs / 3600), (unsigned long)(secs / 60 % 60));
}

static bool ask_first = true;                   // /y: don't ask

static void run(int drive, bool as_zip) {
    char dname[12], t1[24], t2[24];
    snprintf(dname, sizeof dname, "/thumb%d", drive);
    DWORD fc;
    FATFS *dfs;
    printf("Checking thumb%d...\r", drive);
    fflush(stdout);
    FRESULT r = f_getfree(dname, &fc, &dfs);
    printf("\x1b[K");
    if (r != FR_OK) { printf(ANSI_RED "backup: thumb%d isn't there (is a thumb drive plugged in?)" ANSI_RESET "\n", drive); return; }
    uint32_t cluster = (uint32_t)dfs->csize * FF_MIN_SS;
    uint64_t free_b = (uint64_t)fc * cluster;
    bool fat32 = dfs->fs_type != FS_EXFAT;

    // What's there
    scan_t s;
    memset(&s, 0, sizeof s);
    s.cluster = cluster;
    uint64_t t0 = time_us_64();
    r = walk(count_one, &s);
    printf("\r\x1b[K");
    if (r != FR_OK) { printf(ANSI_RED "backup: the SD card couldn't be read (error %d)" ANSI_RESET "\n", (int)r); return; }
    if (console_key_pressed()) { printf("backup: stopped\n"); return; }
    uint64_t entries = (uint64_t)s.files + s.folders;
    uint64_t zip_size = s.bytes + entries * (30 + 46 + 20 + 8) + 2 * s.names + 98;
    uint64_t need = as_zip ? zip_size + entries * 64 + 2 * s.names + 2 * (uint64_t)cluster : s.on_disk;
    need += need / 100 + (1u << 20);                         // and a little to spare
    printf("SD card: %lu files in %lu folders, %s (counted in %.1f s)\n", (unsigned long)s.files,
           (unsigned long)s.folders, mb(s.bytes, t1), (double)(time_us_64() - t0) / 1e6);
    printf("thumb%d : %s free (%s); the backup needs about %s\n", drive, mb(free_b, t1),
           fat32 ? "FAT" : "exFAT", mb(need, t2));
    if (need > free_b) { printf(ANSI_RED "backup: not enough room on thumb%d" ANSI_RESET "\n", drive); return; }
    if (fat32 && as_zip && zip_size >= 0xFFFFFFFFull) {
        printf(ANSI_RED "backup: a ZIP that big (4 GB or more) can't go on a FAT drive" ANSI_RESET "\n");
        printf("  Use 'backup thumb%d /copy' (a folder), or a thumb drive formatted exFAT.\n", drive);
        return;
    }
    if (fat32 && s.largest >= 0xFFFFFFFFull) {
        printf(ANSI_RED "backup: the card has a file of 4 GB or more; a FAT drive can't hold it" ANSI_RESET "\n");
        return;
    }
    if (s.files == 0 && s.folders == 0) { printf("backup: the SD card is empty\n"); return; }

    // Where it goes
    char stamp[24] = "SD";
    rtc_datetime_t now;
    if (rtc_get(&now))
        snprintf(stamp, sizeof stamp, "SD-%04d%02d%02d-%02d%02d", now.year, now.month, now.day, now.hour, now.minute);
    char top[24], dest[64], cd_path[64];
    snprintf(top, sizeof top, "%s/" TOP_FOLDER, dname);
    r = f_mkdir(top);
    if (r != FR_OK && r != FR_EXIST) { printf(ANSI_RED "backup: can't make %s (error %d)" ANSI_RESET "\n", top + 1, (int)r); return; }
    for (int k = 1; k < 100; k++) {
        if (k == 1) snprintf(dest, sizeof dest, "%s/%s%s", top, stamp, as_zip ? ".ZIP" : "");
        else snprintf(dest, sizeof dest, "%s/%s-%d%s", top, stamp, k, as_zip ? ".ZIP" : "");
        if (f_stat(dest, &fi_t) != FR_OK) break;
    }
    char shown[64];
    snprintf(shown, sizeof shown, "%s", dest);
    for (char *p = shown; *p; p++) if (*p == '/') *p = '\\';
    job_t *j = calloc(1, sizeof *j);
    uint8_t *buf = malloc(BUF_SIZE);
    if (!j || !buf) { free(j); free(buf); printf(ANSI_RED "backup: not enough memory" ANSI_RESET "\n"); return; }
    rates_load();
    uint32_t rate = usb_rate;                           // bytes a second
    if (rate && ask_first) {
        char d[32];
        duration(s.bytes / rate, d, sizeof d);
        printf("At about %lu KB/s (the last backup's speed), that will take roughly %s.\n", (unsigned long)(rate / 1024), d);
        if (!ask_yes("Go ahead")) { free(buf); free(j); return; }
    }
    j->must_ask = ask_first && !rate;
    printf("Backing up to %s (any key stops)%s\n", shown, j->must_ask ? ";\n  it measures its speed for a few seconds, then asks whether to go on" : "");
    j->buf = buf;
    j->total = s.bytes;
    j->t0 = time_us_64();
    j->ask_at = j->t0 + 3000000;
    j->grace_until = j->t0 + 1000000;
    j->zip = as_zip;

    bool ok;
    if (as_zip) {
        snprintf(cd_path, sizeof cd_path, "%s/~CENTRAL.TMP", top);
        r = f_open(&fout, dest, FA_WRITE | FA_CREATE_NEW);
        if (r == FR_OK) {
            r = f_open(&fcd, cd_path, FA_WRITE | FA_CREATE_ALWAYS);
            if (r != FR_OK) { f_close(&fout); f_unlink(dest); }
        }
        if (r != FR_OK) { printf(ANSI_RED "backup: can't write on thumb%d (error %d)" ANSI_RESET "\n", drive, (int)r); free(buf); free(j); return; }
        r = walk(zip_one, j);
        ok = r == FR_OK && !j->err && !j->stopped && zip_finish(j, cd_path);
        f_close(&fcd);
        FRESULT rc = f_close(&fout);
        if (ok && rc != FR_OK) { ok = false; j->err = rc; }
        f_unlink(cd_path);
        if (!ok) f_unlink(dest);                            // half a ZIP is no use
    } else {
        r = f_mkdir(dest);
        if (r != FR_OK) { printf(ANSI_RED "backup: can't make the folder (error %d)" ANSI_RESET "\n", (int)r); free(buf); free(j); return; }
        copy_root = dest;
        r = walk(copy_one, j);
        ok = r == FR_OK && !j->err && !j->stopped;
    }
    progress(j, true);
    printf("\n");
    double secs = (double)(time_us_64() - j->t0) / 1e6;
    if (j->stopped) {
        printf("backup: %s%s\n", j->declined ? "not going on" : "stopped",
               as_zip ? " (the unfinished ZIP was deleted)" : "; the folder has what was copied so far");
    } else if (!ok) {
        printf(ANSI_RED "backup: failed (%s error %d)%s" ANSI_RESET "\n", r != FR_OK ? "SD card" : "thumb drive",
               (int)(r != FR_OK ? r : j->err), as_zip ? "; the unfinished ZIP was deleted" : "");
    } else {
        if (secs > 5 && j->done > (1u << 20)) {            // (for the next estimate, kept in the EEPROM)
            usb_rate = (uint32_t)((double)j->done / secs);
        }
        last_done = get_fattime();
        rates_save();
        printf(ANSI_BGREEN "Backed up" ANSI_RESET ": %lu files, %lu folders, %s in %lu:%02lu (%lu KB/s)\n",
               (unsigned long)j->files_done, (unsigned long)j->folders_done, mb(j->done, t1),
               (unsigned long)(secs / 60), (unsigned long)secs % 60, (unsigned long)(secs > 0 ? j->done / secs / 1024 : 0));
        printf("  %s  ('eject thumb%d' before pulling it out)\n", shown, drive);
    }
    if (j->failed) {
        printf(ANSI_YELLOW "%lu file%s couldn't be read and %s left out:" ANSI_RESET "\n", (unsigned long)j->failed,
               j->failed == 1 ? "" : "s", j->failed == 1 ? "was" : "were");
        for (uint32_t k = 0; k < j->failed && k < 5; k++) printf("  \\%s\n", j->failed_names[k]);
        if (j->failed > 5) printf("  ...\n");
    }
    if (deep_skipped) printf(ANSI_YELLOW "%d folder%s too deep or path%s too long, left out" ANSI_RESET "\n",
                             deep_skipped, deep_skipped == 1 ? "" : "s", deep_skipped == 1 ? "" : "s");
    free(buf);
    free(j);
}

bool backup_handle(const char *line, void (*idle_fn)(void)) {
    if (strncmp(line, "backup", 6) != 0 || (line[6] != '\0' && line[6] != ' ')) return false;
    if (busy) { printf("backup: one is already going (from the web page?)\n"); return true; }
    idle = idle_fn;
    ask_first = console_current_session() >= 0;     // (from the schedule or AUTOEXEC: no one to ask)
    const char *a = line + 6;
    int drive = 0;
    bool as_zip = true, bad = false;
    char word[24];
    while (*a) {
        while (*a == ' ') a++;
        if (!*a) break;
        int n = 0;
        while (*a && *a != ' ' && n < (int)sizeof word - 1) word[n++] = *a++;
        word[n] = '\0';
        if (!strcasecmp(word, "/copy")) as_zip = false;
        else if (!strcasecmp(word, "/zip")) as_zip = true;
        else if (!strcasecmp(word, "/y")) ask_first = false;
        else if ((!strncasecmp(word, "thumb", 5) || !strncasecmp(word, "\\thumb", 6)) && !drive) {
            int d = atoi(word + (word[0] == '\\' ? 6 : 5));
            if (d == 1 || d == 2) drive = d; else bad = true;
        } else bad = true;
    }
    if (!drive || bad) { usage(); return true; }
    busy = true;
    run(drive, as_zip);
    busy = false;
    return true;
}

// ---------------------------------------------------------------------------
// The web page's "Download a backup": the same ZIP, made as it is sent. Each
// file's CRC can't go back into a header already sent, so files' headers
// say "see after the data" (bit 3) and a data descriptor follows each one.
// The exact length is worked out first, from the list.
// ---------------------------------------------------------------------------

static FIL     BK_PSRAM wl, wc, wf;                 // the list, the CRCs, the file being sent
static uint8_t BK_PSRAM wpend[PATH_MAX_B + 128];    // a header waiting to go out
#define RA_SIZE 16384
static uint8_t BK_PSRAM ra[RA_SIZE];                // a file read ahead, 16 KB at a time (the web server
                                                    // asks for 2 KB; reading the card 2 KB at a time was
                                                    // half the time)
static struct {
    bool on;
    int phase;                                      // 0 entries, 1 directory, 2 end, 3 done
    uint32_t pend_len, pend_pos;
    // the entry being sent
    uint64_t size, sent;
    uint32_t crc;
    bool file_ok, is_file, big;
    // totals
    uint64_t off, cd_off, cd_size, entries, local_off;
    uint32_t failed;
    uint32_t ra_len, ra_pos;
} W;

typedef struct { uint64_t size; uint16_t date, time; uint8_t attr; uint16_t nlen; } __attribute__((packed)) rec_t;

static bool list_one(const FILINFO *f, void *ctx) {
    (void)ctx;
    rec_t r = { (f->fattrib & AM_DIR) ? 0 : f->fsize, f->fdate, f->ftime, f->fattrib, (uint16_t)strlen(rel) };
    UINT put;
    if (f_write(&wl, &r, sizeof r, &put) != FR_OK || put != sizeof r ||
        f_write(&wl, rel, r.nlen, &put) != FR_OK || put != r.nlen) return false;
    return true;
}

static uint64_t local_len(const rec_t *r) {
    bool dir = r->attr & AM_DIR, big = r->size >= Z64;
    if (dir) return 30 + r->nlen + 1;
    return 30 + r->nlen + (big ? 20 : 0) + r->size + (big ? 24 : 16);
}

static uint32_t central_len(const rec_t *r, uint64_t off) {
    int xl = (r->size >= Z64 ? 16 : 0) + (off >= Z64 ? 8 : 0);
    return 46 + r->nlen + ((r->attr & AM_DIR) ? 1 : 0) + (xl ? xl + 4 : 0);
}

static bool read_rec(rec_t *r, char *name) {
    UINT got;
    if (f_read(&wl, r, sizeof *r, &got) != FR_OK || got != sizeof *r || r->nlen >= PATH_MAX_B) return false;
    if (f_read(&wl, name, r->nlen, &got) != FR_OK || got != r->nlen) return false;
    name[r->nlen] = '\0';
    if (r->attr & AM_DIR) { name[r->nlen] = '/'; name[r->nlen + 1] = '\0'; }
    return true;
}

void backup_zip_close(void) {
    if (!W.on) return;
    f_close(&wl);
    f_close(&wc);
    if (W.is_file && W.file_ok) f_close(&wf);
    f_unlink(LIST_NAME);
    f_unlink(CRC_NAME);
    W.on = false;
    busy = false;
}

bool backup_zip_start(uint64_t *length, uint32_t *files, uint64_t *bytes, char *name, size_t name_n, char *err, size_t n) {
    if (busy) { snprintf(err, n, "a backup is already going"); return false; }
    memset(&W, 0, sizeof W);
    f_unlink(LIST_NAME);
    f_unlink(CRC_NAME);
    FRESULT r = f_open(&wl, LIST_NAME, FA_WRITE | FA_READ | FA_CREATE_ALWAYS);
    if (r == FR_OK) {
        r = f_open(&wc, CRC_NAME, FA_WRITE | FA_READ | FA_CREATE_ALWAYS);
        if (r != FR_OK) { f_close(&wl); f_unlink(LIST_NAME); }
    }
    if (r != FR_OK) { snprintf(err, n, "the SD card can't be written (error %d)", (int)r); return false; }
    busy = true;
    W.on = true;
    idle = NULL;                                        // (this runs inside the web server: nothing else from here)
    r = walk(list_one, NULL);
    if (r == FR_OK) r = f_lseek(&wl, 0);
    if (r != FR_OK) { backup_zip_close(); snprintf(err, n, "the SD card couldn't be read (error %d)", (int)r); return false; }
    // the exact length
    rec_t e;
    uint64_t total = 0, cd = 0, nfiles = 0, nbytes = 0, ents = 0;
    while (read_rec(&e, zname)) {
        cd += central_len(&e, total);
        total += local_len(&e);
        ents++;
        if (!(e.attr & AM_DIR)) { nfiles++; nbytes += e.size; }
    }
    bool z64 = ents >= 0xFFFF || cd >= Z64 || total >= Z64;
    total += cd + 22 + (z64 ? 76 : 0);
    f_lseek(&wl, 0);
    *length = total;
    *files = (uint32_t)nfiles;
    *bytes = nbytes;
    rtc_datetime_t now;
    if (rtc_get(&now)) snprintf(name, name_n, "SD-%04d%02d%02d-%02d%02d.zip", now.year, now.month, now.day, now.hour, now.minute);
    else snprintf(name, name_n, "SD-backup.zip");
    return true;
}

// The next entry's header (and, for a file, open it). False at the end of the list.
static bool next_entry(void) {
    rec_t r;
    char *name = zname;
    if (!read_rec(&r, name)) return false;
    size_t nlen = strlen(name);
    W.local_off = W.off;
    W.size = r.size;
    W.sent = 0;
    W.crc = 0;
    W.is_file = !(r.attr & AM_DIR);
    W.big = r.size >= Z64;
    W.ra_len = W.ra_pos = 0;
    uint8_t *h = wpend;
    memset(h, 0, 30);
    put32(h, 0x04034b50);
    put16(h + 4, W.big ? 45 : 20);
    put16(h + 6, W.is_file ? 0x0008 : 0);              // the CRC and sizes come after the data
    put16(h + 10, r.time);
    put16(h + 12, r.date);
    if (W.big) { put32(h + 18, 0xFFFFFFFFu); put32(h + 22, 0xFFFFFFFFu); }
    put16(h + 26, (uint32_t)nlen);
    put16(h + 28, W.big ? 20 : 0);
    memcpy(h + 30, name, nlen);
    uint32_t len = 30 + (uint32_t)nlen;
    if (W.big) { memset(h + len, 0, 20); put16(h + len, 0x0001); put16(h + len + 2, 16); len += 20; }
    W.pend_len = len;
    W.pend_pos = 0;
    if (W.is_file) {
        snprintf(path_a, sizeof path_a, "/%s", name);
        W.file_ok = f_open(&wf, path_a, FA_READ) == FR_OK;
        if (!W.file_ok) W.failed++;
    }
    return true;
}

static void end_records(void) {
    uint8_t *e = wpend;
    uint32_t len = 0;
    bool z64 = W.entries >= 0xFFFF || W.cd_size >= Z64 || W.cd_off >= Z64;
    if (z64) {
        memset(e, 0, 76);
        put32(e, 0x06064b50); put64(e + 4, 44); put16(e + 12, 45); put16(e + 14, 45);
        put64(e + 24, W.entries); put64(e + 32, W.entries); put64(e + 40, W.cd_size); put64(e + 48, W.cd_off);
        put32(e + 56, 0x07064b50); put64(e + 64, W.cd_off + W.cd_size); put32(e + 72, 1);
        len = 76;
    }
    memset(e + len, 0, 22);
    put32(e + len, 0x06054b50);
    uint32_t n = W.entries >= 0xFFFF ? 0xFFFF : (uint32_t)W.entries;
    put16(e + len + 8, n);
    put16(e + len + 10, n);
    put32(e + len + 12, z64 ? 0xFFFFFFFFu : (uint32_t)W.cd_size);
    put32(e + len + 16, z64 ? 0xFFFFFFFFu : (uint32_t)W.cd_off);
    W.pend_len = len + 22;
    W.pend_pos = 0;
}

// Up to max bytes of the ZIP into out: how many (0: all sent; -1: the card failed)
int backup_zip_fill(uint8_t *out, int max) {
    if (!W.on) return 0;
    int n = 0;
    while (n < max) {
        if (W.pend_pos < W.pend_len) {                  // a header waiting
            uint32_t k = W.pend_len - W.pend_pos;
            if (k > (uint32_t)(max - n)) k = (uint32_t)(max - n);
            memcpy(out + n, wpend + W.pend_pos, k);
            W.pend_pos += k;
            n += (int)k;
            W.off += k;
            continue;
        }
        if (W.phase == 0) {
            if (W.is_file && W.sent < W.size) {         // a file's bytes
                uint64_t left = W.size - W.sent;
                if (W.ra_pos >= W.ra_len) {             // the next 16 KB of it
                    UINT want = (UINT)(left < RA_SIZE ? left : RA_SIZE), got = 0;
                    if (W.file_ok && (f_read(&wf, ra, want, &got) != FR_OK || got == 0)) {   // (shorter now, or unreadable: zeros)
                        f_close(&wf);
                        W.file_ok = false;
                        W.failed++;
                        got = 0;
                    }
                    if (!W.file_ok) { memset(ra, 0, want); got = want; }
                    W.ra_len = got;
                    W.ra_pos = 0;
                }
                UINT got = W.ra_len - W.ra_pos;
                if (got > (UINT)(max - n)) got = (UINT)(max - n);
                if (got > left) got = (UINT)left;
                memcpy(out + n, ra + W.ra_pos, got);
                W.ra_pos += got;
                W.crc = (uint32_t)crc32(W.crc, out + n, got);
                W.sent += got;
                W.off += got;
                n += (int)got;
                continue;
            }
            if (W.is_file) {                            // after a file: its CRC and sizes, and note the CRC
                if (W.file_ok) { f_close(&wf); W.file_ok = false; }
                uint8_t *d = wpend;
                put32(d, 0x08074b50);
                put32(d + 4, W.crc);
                if (W.big) { put64(d + 8, W.size); put64(d + 16, W.size); W.pend_len = 24; }
                else { put32(d + 8, (uint32_t)W.size); put32(d + 12, (uint32_t)W.size); W.pend_len = 16; }
                W.pend_pos = 0;
                UINT put;
                if (f_write(&wc, &W.crc, 4, &put) != FR_OK || put != 4) return -1;
                W.is_file = false;
                continue;
            }
            if (next_entry()) { W.entries++; if (!W.is_file) { uint32_t z = 0; UINT put; f_write(&wc, &z, 4, &put); } continue; }
            // the list is done: the directory, from the list again and the CRCs
            W.phase = 1;
            W.cd_off = W.off;
            W.local_off = 0;
            if (f_lseek(&wl, 0) != FR_OK || f_lseek(&wc, 0) != FR_OK) return -1;
            continue;
        }
        if (W.phase == 1) {
            rec_t r;
            if (!read_rec(&r, zname)) { W.cd_size = W.off - W.cd_off; end_records(); W.phase = 2; continue; }
            uint32_t crc = 0;
            UINT got;
            if (f_read(&wc, &crc, 4, &got) != FR_OK || got != 4) return -1;
            size_t nlen = strlen(zname);
            uint64_t off = W.local_off;
            W.local_off += local_len(&r);
            bool big_size = r.size >= Z64, big_off = off >= Z64;
            uint8_t *h = wpend, *x;
            memset(h, 0, 46);
            put32(h, 0x02014b50);
            put16(h + 4, (big_size || big_off) ? 45 : 20);
            put16(h + 6, (big_size || big_off) ? 45 : 20);
            put16(h + 8, (r.attr & AM_DIR) ? 0 : 0x0008);
            put16(h + 12, r.time);
            put16(h + 14, r.date);
            put32(h + 16, crc);
            put32(h + 20, big_size ? 0xFFFFFFFFu : (uint32_t)r.size);
            put32(h + 24, big_size ? 0xFFFFFFFFu : (uint32_t)r.size);
            put16(h + 28, (uint32_t)nlen);
            put32(h + 38, r.attr & (AM_RDO | AM_HID | AM_SYS | AM_DIR | AM_ARC));
            put32(h + 42, big_off ? 0xFFFFFFFFu : (uint32_t)off);
            memcpy(h + 46, zname, nlen);
            x = h + 46 + nlen;
            int xl = 0;
            if (big_size) { put64(x + 4 + xl, r.size); put64(x + 4 + xl + 8, r.size); xl += 16; }
            if (big_off) { put64(x + 4 + xl, off); xl += 8; }
            if (xl) { put16(x, 0x0001); put16(x + 2, (uint32_t)xl); xl += 4; }
            put16(h + 30, (uint32_t)xl);
            W.pend_len = 46 + (uint32_t)nlen + (uint32_t)xl;
            W.pend_pos = 0;
            continue;
        }
        if (W.phase == 2) { W.phase = 3; break; }       // (the end records have gone out)
        break;
    }
    return n;
}

uint32_t backup_zip_failed(void) { return W.failed; }
