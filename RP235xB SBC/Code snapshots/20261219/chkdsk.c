// 'chkdsk [thumbN] [/f]': check the SD card's (or a thumb drive's) FAT file
// system. See chkdsk.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "diskio.h"
#include "console.h"
#include "app.h"
#include "shredos.h"            // SHRED_APP_BASE: the program area, borrowed for the cluster map
#include "chkdsk.h"

#ifdef SHRED_HOST
#define CK_PSRAM
extern uint8_t host_app_area[];
#define MAP_BASE    host_app_area
#else
#include "pico/platform/sections.h"
#include "ppool.h"
#define CK_PSRAM    __uninitialized_psram("chkdsk")
static uint8_t *map_mem;                            // 1 MB from the PSRAM pool while it runs
#define MAP_BASE    map_mem
#endif
#define MAP_BYTES   SHRED_APP_REGION                // 1 MB: 8 million clusters

#define MAX_DEPTH   16
#define PATH_MAX_B  520
#define FAT_CACHE   32                              // FAT sectors read at a time (16 KB)
#define MAX_SHOWN   12                              // problems listed (the rest are counted)

extern DWORD ff_readdir_clust;                      // ff.c: the first cluster of the entry f_readdir gave
FRESULT ff_chk_put_fat(FATFS *fs, DWORD clst, DWORD val);
FRESULT ff_chk_sync(FATFS *fs);

static DIR     CK_PSRAM dirs[MAX_DEPTH];
static FILINFO CK_PSRAM fi;
static char    CK_PSRAM path[PATH_MAX_B + 16];
static uint8_t CK_PSRAM fat_buf[FAT_CACHE * 512];

static FATFS *fs;
static uint8_t *map;                                // a bit for each cluster: in use by a file or folder
static LBA_t cache_at;                              // the first FAT sector in fat_buf
static bool cache_ok;
static bool disk_failed;
static void (*idle)(void);

typedef struct {
    uint32_t files, folders, problems, shown;
    uint64_t file_bytes;
    uint32_t used_clusters, lost, bad, free_count, freed;
    uint32_t cross, broken, wrong_size, out_of_range;
    uint64_t slack;                                 // clusters past files' ends (allocated, not needed)
} result_t;
static result_t R;

static bool map_get(DWORD c) { return map[c >> 3] & (1u << (c & 7)); }
static void map_set(DWORD c) { map[c >> 3] |= (uint8_t)(1u << (c & 7)); }

// ---------------------------------------------------------------------------
// The FAT, read here (several sectors a read: much quicker over USB than one
// at a time through FatFs)
// ---------------------------------------------------------------------------

static bool load(LBA_t sect) {
    LBA_t end = fs->fatbase + fs->fsize;
    UINT n = FAT_CACHE;
    if (sect + n > end) n = (UINT)(end - sect);
    if (disk_read(fs->pdrv, fat_buf, sect, n) != RES_OK) { disk_failed = true; return false; }
    cache_at = sect;
    cache_ok = true;
    return true;
}

static uint8_t fat_byte(uint32_t off) {             // a byte of the FAT, from its start
    LBA_t sect = fs->fatbase + off / 512;
    if (!cache_ok || sect < cache_at || sect >= cache_at + FAT_CACHE) {
        if (!load(sect)) return 0;
    }
    return fat_buf[(sect - cache_at) * 512 + off % 512];
}

// The FAT entry of cluster c (0xFFFFFFFF if the card couldn't be read)
static DWORD fat(DWORD c) {
    if (disk_failed) return 0xFFFFFFFF;
    DWORD v;
    switch (fs->fs_type) {
        case FS_FAT12: {
            uint32_t o = c + c / 2;
            v = fat_byte(o) | (DWORD)fat_byte(o + 1) << 8;
            v = (c & 1) ? v >> 4 : v & 0xFFF;
            break;
        }
        case FS_FAT16: {
            uint32_t o = c * 2;
            v = fat_byte(o) | (DWORD)fat_byte(o + 1) << 8;
            break;
        }
        default: {
            uint32_t o = c * 4;
            v = (fat_byte(o) | (DWORD)fat_byte(o + 1) << 8 | (DWORD)fat_byte(o + 2) << 16 | (DWORD)fat_byte(o + 3) << 24) & 0x0FFFFFFF;
        }
    }
    return disk_failed ? 0xFFFFFFFF : v;
}

static DWORD bad_mark(void) { return fs->fs_type == FS_FAT12 ? 0xFF7 : fs->fs_type == FS_FAT16 ? 0xFFF7 : 0x0FFFFFF7; }
static bool is_end(DWORD v) { return v > bad_mark() && v != 0xFFFFFFFF; }

// ---------------------------------------------------------------------------
// Problems
// ---------------------------------------------------------------------------

static void problem(const char *what, const char *where) {
    R.problems++;
    if (R.shown++ >= MAX_SHOWN) return;
    printf("\r\x1b[K  " ANSI_YELLOW "%s" ANSI_RESET "%s%s\n", what, where && where[0] ? ": " : "", where ? where : "");
}

// Follow a file's or folder's clusters, marking them. Returns how many.
static uint32_t follow(DWORD start, const char *where) {
    uint32_t n = 0;
    DWORD c = start;
    for (;;) {
        if (c < 2 || c >= fs->n_fatent) { R.out_of_range++; problem("points past the end of the drive", where); break; }
        if (map_get(c)) { R.cross++; problem("shares clusters with another file or folder", where); break; }
        map_set(c);
        n++;
        DWORD v = fat(c);
        if (v == 0xFFFFFFFF) break;
        if (is_end(v)) break;
        if (v == bad_mark()) { R.broken++; problem("runs into a cluster marked bad", where); break; }
        if (v == 0) { R.broken++; problem("its chain breaks off (a free cluster in it)", where); break; }
        if (n > fs->n_fatent) break;
        c = v;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Pass 1: every file and folder
// ---------------------------------------------------------------------------

static FRESULT walk(const char *top) {
    int depth = 0;
    size_t len[MAX_DEPTH];
    strcpy(path, top);
    len[0] = strlen(path);
    uint32_t csize_bytes = (uint32_t)fs->csize * 512;
    FRESULT r = f_opendir(&dirs[0], path);
    if (r != FR_OK) return r;
    uint64_t shown_at = 0;
    for (;;) {
        r = f_readdir(&dirs[depth], &fi);
        if (r != FR_OK || !fi.fname[0]) {
            f_closedir(&dirs[depth]);
            if (r != FR_OK) { while (depth-- > 0) f_closedir(&dirs[depth]); return r; }
            if (depth == 0) return FR_OK;
            depth--;
            path[len[depth]] = '\0';
            continue;
        }
        if (fs->pdrv == 0 && depth == 0 && (!strcasecmp(fi.fname, "thumb1") || !strcasecmp(fi.fname, "thumb2"))) continue;
        DWORD start = ff_readdir_clust;
        size_t at = len[depth], n = strlen(fi.fname);
        if (at + n + 2 >= PATH_MAX_B) continue;
        if (path[at - 1] != '/') path[at++] = '/';
        memcpy(path + at, fi.fname, n + 1);
        bool dir = fi.fattrib & AM_DIR;
        if (dir) {
            R.folders++;
            if (start) follow(start, path);
            else { R.broken++; problem("a folder with no clusters", path); }
        } else {
            R.files++;
            R.file_bytes += fi.fsize;
            uint32_t need = (uint32_t)((fi.fsize + csize_bytes - 1) / csize_bytes);
            uint32_t problems_before = R.problems;
            uint32_t got = start ? follow(start, path) : 0;
            if (!start && fi.fsize) { R.wrong_size++; problem("has a size but no clusters", path); }
            else if (got < need && R.problems == problems_before) { R.wrong_size++; problem("is shorter on the drive than its size says", path); }
            else if (got > need) R.slack += got - need;
        }
        if (time_us_64() - shown_at > 300000) {
            shown_at = time_us_64();
            printf("\r  Checking files: %lu files, %lu folders\x1b[K", (unsigned long)R.files, (unsigned long)R.folders);
            fflush(stdout);
            if (idle) idle();
        }
        if (dir && depth + 1 < MAX_DEPTH && f_opendir(&dirs[depth + 1], path) == FR_OK) {
            depth++;
            len[depth] = strlen(path);
            continue;
        }
        path[len[depth]] = '\0';
    }
}

// ---------------------------------------------------------------------------
// The command
// ---------------------------------------------------------------------------

static void usage(void) {
    printf("Usage: chkdsk [thumbN] [/f]\n");
    printf("  Checks the SD card's file system (or thumb drive N's): every file's and\n");
    printf("  folder's clusters, clusters in use by nothing (lost), and the free space.\n");
    printf("  /f frees lost clusters and corrects the free space count; other problems\n");
    printf("  are reported (copy what you can off the drive, then fix it on a PC).\n");
}

static const char *kb(uint64_t bytes, char *out) {
    if (bytes >= (100ull << 20)) snprintf(out, 24, "%llu MB", (unsigned long long)(bytes >> 20));
    else snprintf(out, 24, "%llu KB", (unsigned long long)((bytes + 1023) >> 10));
    return out;
}

static void run(int drive, bool fix) {
    char top[12], name[24], t1[24], t2[24];
    if (drive) { snprintf(top, sizeof top, "/thumb%d", drive); snprintf(name, sizeof name, "thumb%d", drive); }
    else { strcpy(top, "/"); strcpy(name, "the SD card"); }
#ifndef SHRED_HOST
    if (!map_mem) { printf("chkdsk: not enough free PSRAM for its work (1 MB): close a window or a program\n"); return; }
#endif
    DIR d;
    FRESULT r = f_opendir(&d, top);
    if (r != FR_OK) { printf(ANSI_RED "chkdsk: %s isn't there (error %d)" ANSI_RESET "\n", name, (int)r); return; }
    fs = d.obj.fs;
    f_closedir(&d);
    if (fs->fs_type == FS_EXFAT) { printf("chkdsk: %s is exFAT, which isn't checked yet (only FAT)\n", name); return; }
    uint32_t nclust = fs->n_fatent - 2;
    if (fs->n_fatent / 8 + 1 > MAP_BYTES) { printf("chkdsk: %s has too many clusters to check here\n", name); return; }
    uint32_t cbytes = (uint32_t)fs->csize * 512;
    char csz[16];
    if (cbytes < 1024) snprintf(csz, sizeof csz, "%lu bytes", (unsigned long)cbytes);
    else snprintf(csz, sizeof csz, "%lu KB", (unsigned long)(cbytes / 1024));
    printf("Checking %s: %s, %lu clusters of %s%s\n", name, fs->fs_type == FS_FAT32 ? "FAT32" : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12",
           (unsigned long)nclust, csz, fix ? " (fixing what it safely can)" : "");
    memset(&R, 0, sizeof R);
    map = MAP_BASE;
    memset(map, 0, fs->n_fatent / 8 + 1);
    cache_ok = disk_failed = false;
    idle = fix ? NULL : idle;                       // (with /f, nothing else may write meanwhile)
    uint64_t t0 = time_us_64();

    if (fs->fs_type == FS_FAT32) follow((DWORD)fs->dirbase, "the top folder");
    r = walk(top);
    printf("\r\x1b[K");
    if (r != FR_OK || disk_failed) { printf(ANSI_RED "chkdsk: the drive couldn't be read (error %d)" ANSI_RESET "\n", (int)r); return; }

    // Pass 2: the whole FAT, for lost and free clusters
    uint64_t shown_at = 0;
    DWORD bad = bad_mark();
    for (DWORD c = 2; c < fs->n_fatent; c++) {
        DWORD v = fat(c);
        if (v == 0xFFFFFFFF) { printf(ANSI_RED "chkdsk: the FAT couldn't be read" ANSI_RESET "\n"); return; }
        if (map_get(c)) R.used_clusters++;
        else if (v == 0) R.free_count++;
        else if (v == bad) R.bad++;
        else {
            R.lost++;
            if (fix && ff_chk_put_fat(fs, c, 0) == FR_OK) { R.freed++; R.free_count++; }
        }
        if ((c & 0xFFF) == 0 && time_us_64() - shown_at > 300000) {
            shown_at = time_us_64();
            printf("\r  Checking the FAT: %lu%%\x1b[K", (unsigned long)((uint64_t)c * 100 / fs->n_fatent));
            fflush(stdout);
            if (idle) idle();
        }
    }
    printf("\r\x1b[K");
    bool count_wrong = fs->free_clst < nclust && fs->free_clst != R.free_count;
    DWORD kept = fs->free_clst;                     // (the drive's own count, before any fixing)
    if (fix && (R.freed || count_wrong || fs->free_clst >= nclust)) {
        fs->free_clst = R.free_count;
        fs->fsi_flag |= 1;
        ff_chk_sync(fs);
    }

    // The report
    printf("  %lu files (%s) in %lu folders\n", (unsigned long)R.files, kb(R.file_bytes, t1), (unsigned long)R.folders);
    printf("  %s in use, %s free", kb((uint64_t)R.used_clusters * cbytes, t1), kb((uint64_t)R.free_count * cbytes, t2));
    if (R.bad) printf(", %lu clusters marked bad", (unsigned long)R.bad);
    printf("\n");
    if (R.slack) printf("  %lu clusters past files' ends (allocated but not needed)\n", (unsigned long)R.slack);
    if (R.lost) {
        printf("  " ANSI_YELLOW "%lu lost clusters (%s) in use by no file" ANSI_RESET "%s\n", (unsigned long)R.lost,
               kb((uint64_t)R.lost * cbytes, t1), fix ? (R.freed == R.lost ? ": freed" : ": not all could be freed") : " ('chkdsk /f' frees them)");
        R.problems++;
    }
    if (count_wrong) printf("  The drive's free space count was wrong (%lu clusters, not %lu)%s\n", (unsigned long)kept,
                            (unsigned long)R.free_count, fix ? ": corrected" : " ('chkdsk /f' corrects it)");
    if (R.shown > MAX_SHOWN) printf("  ... and %lu more problems\n", (unsigned long)(R.shown - MAX_SHOWN));
    double secs = (double)(time_us_64() - t0) / 1e6;
    if (!R.problems && !count_wrong) printf(ANSI_BGREEN "No problems found" ANSI_RESET " (%.1f s)\n", secs);
    else if (R.cross || R.broken || R.wrong_size || R.out_of_range)
        printf(ANSI_YELLOW "Problems found" ANSI_RESET " (%.1f s): copy what you need off %s, then repair or format it\n"
               "  on a PC (chkdsk /f there, or 'format' for a thumb drive).\n", secs, name);
    else printf("Done (%.1f s)\n", secs);
}

bool chkdsk_handle(const char *line, void (*idle_fn)(void)) {
    if (strncmp(line, "chkdsk", 6) != 0 || (line[6] != '\0' && line[6] != ' ')) return false;
    const char *a = line + 6;
    int drive = 0;
    bool fix = false, bad = false;
    char word[16];
    while (*a) {
        while (*a == ' ') a++;
        if (!*a) break;
        int n = 0;
        while (*a && *a != ' ' && n < (int)sizeof word - 1) word[n++] = *a++;
        word[n] = '\0';
        if (!strcasecmp(word, "/f")) fix = true;
        else if (!strcasecmp(word, "/?")) bad = true;
        else if (!strncasecmp(word, "thumb", 5) || !strncasecmp(word, "\\thumb", 6)) {
            int d = atoi(word + (word[0] == '\\' ? 6 : 5));
            if (d == 1 || d == 2) drive = d; else bad = true;
        } else if (!strcasecmp(word, "sd") || !strcmp(word, "\\") || !strcmp(word, "/")) drive = 0;
        else bad = true;
    }
    if (bad) { usage(); return true; }
    idle = idle_fn;
#ifndef SHRED_HOST
    map_mem = ppool_alloc(MAP_BYTES, PP_SYS);
    ppool_label(map_mem, "chkdsk");
#endif
    run(drive, fix);
#ifndef SHRED_HOST
    ppool_free(map_mem);
    map_mem = NULL;
#endif
    return true;
}
