#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "sdcard.h"
#include "console.h"
#include "fs.h"

static FATFS    fatfs;
static bool     mounted = false;
static uint32_t mounted_gen = 0xFFFFFFFFu;  // sdcard_changes() when last mounted/tried
static FRESULT  mount_result = FR_NOT_READY;
static char     cwd[128] = "/";             // current folder, for the prompt

#define COPY_BUF    4096                    // cp, fsbench (taken from the heap while running)

// File objects (~560 bytes each) are static, not on the 2 KB core-0 stack;
// only one command runs at a time
static FIL     f_a, f_b;
static DIR     dir_a;
static FILINFO fi_a;
static char    io_buf[256];
#define MAX_ARGS    3

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static const char *fr_text(FRESULT r) {
    switch (r) {
        case FR_OK:                  return "OK";
        case FR_DISK_ERR:            return "card read/write error";
        case FR_INT_ERR:             return "internal error (file system may be damaged)";
        case FR_NOT_READY:           return "no SD card";
        case FR_NO_FILE:             return "file not found";
        case FR_NO_PATH:             return "folder not found";
        case FR_INVALID_NAME:        return "invalid name";
        case FR_DENIED:              return "denied (folder not empty, full, or read-only)";
        case FR_EXIST:               return "already exists";
        case FR_INVALID_OBJECT:      return "invalid object";
        case FR_WRITE_PROTECTED:     return "write-protected";
        case FR_INVALID_DRIVE:       return "invalid drive";
        case FR_NOT_ENABLED:         return "not mounted";
        case FR_NO_FILESYSTEM:       return "no FAT32/exFAT file system on the card";
        case FR_TIMEOUT:             return "timeout";
        case FR_LOCKED:              return "file is open";
        case FR_NOT_ENOUGH_CORE:     return "not enough memory";
        case FR_TOO_MANY_OPEN_FILES: return "too many open files";
        case FR_INVALID_PARAMETER:   return "invalid parameter";
        default:                     return "unknown error";
    }
}

static void fail(const char *what, const char *name, FRESULT r) {
    if (name) printf(ANSI_RED "%s %s: %s" ANSI_RESET "\n", what, name, fr_text(r));
    else      printf(ANSI_RED "%s: %s" ANSI_RESET "\n", what, fr_text(r));
}

static const char *fs_type_name(BYTE t) {
    switch (t) {
        case FS_FAT12: return "FAT12";
        case FS_FAT16: return "FAT16";
        case FS_FAT32: return "FAT32";
        case FS_EXFAT: return "exFAT";
        default:       return "FAT";
    }
}

// Mount if a card has appeared (or changed) since the last try
static FRESULT do_mount(void) {
    uint32_t gen = sdcard_changes();
    if (gen == mounted_gen) return mount_result;
    mounted_gen = gen;
    if (mounted) f_unmount("");
    mounted = false;
    if (!sdcard_present()) return mount_result = FR_NOT_READY;
    mount_result = f_mount(&fatfs, "", 1);
    mounted = (mount_result == FR_OK);
    if (mounted) { f_chdir("/"); strcpy(cwd, "/"); }
    return mount_result;
}

static void print_mount_line(void) {
    char label[24] = "";
    DWORD serial = 0;
    f_getlabel("", label, &serial);
    uint32_t cluster_kb = (uint32_t)fatfs.csize * SD_SECTOR_SIZE / 1024;
    uint64_t total = (uint64_t)(fatfs.n_fatent - 2) * fatfs.csize * SD_SECTOR_SIZE;
    printf("\x1b[38;5;244mSD: %s volume%s%s%s, %lu MB, %lu KB clusters\x1b[0m\n",
           fs_type_name(fatfs.fs_type), label[0] ? " '" : "", label, label[0] ? "'" : "",
           (unsigned long)(total >> 20), (unsigned long)cluster_kb);
}

static bool need_fs(void) {
    FRESULT r = do_mount();
    if (r == FR_OK) return true;
    if (r == FR_NOT_READY) printf(ANSI_RED "No SD card" ANSI_RESET "\n");
    else fail("SD card", NULL, r);
    return false;
}

// Split args into up to max words; double quotes keep spaces in a word.
// Modifies buf. Returns the number of words.
static int split_args(char *buf, char *argv[], int max) {
    int n = 0;
    char *p = buf;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (n == max) return max + 1;               // too many words
        if (*p == '"') {
            argv[n++] = ++p;
            while (*p && *p != '"') p++;
        } else {
            argv[n++] = p;
            while (*p && *p != ' ') p++;
        }
        if (*p) *p++ = '\0';
    }
    return n;
}

static void fmt_size(char *out, size_t n, FSIZE_t v) {
    // 1,234,567
    char tmp[24];
    snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)v);
    int len = (int)strlen(tmp), o = 0;
    for (int i = 0; i < len && o < (int)n - 1; i++) {
        out[o++] = tmp[i];
        int left = len - 1 - i;
        if (left > 0 && left % 3 == 0 && o < (int)n - 1) out[o++] = ',';
    }
    out[o] = '\0';
}

static void fmt_time(char *out, size_t n, WORD d, WORD t) {
    snprintf(out, n, "%04u-%02u-%02u %02u:%02u",
             (unsigned)((d >> 9) + 1980), (unsigned)((d >> 5) & 15), (unsigned)(d & 31),
             (unsigned)(t >> 11), (unsigned)((t >> 5) & 63));
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

static void cmd_ls(const char *path) {
    FRESULT r = f_opendir(&dir_a, path[0] ? path : ".");
    if (r != FR_OK) { fail("ls", path[0] ? path : ".", r); return; }
    unsigned files = 0, dirs = 0;
    FSIZE_t bytes = 0;
    for (;;) {
        r = f_readdir(&dir_a, &fi_a);
        if (r != FR_OK) { fail("ls", NULL, r); break; }
        if (fi_a.fname[0] == '\0') break;
        if (fi_a.fattrib & (AM_HID | AM_SYS)) continue;   // e.g. "System Volume Information"
        char when[20], size[20];
        fmt_time(when, sizeof when, fi_a.fdate, fi_a.ftime);
        bool is_dir = (fi_a.fattrib & AM_DIR) != 0;
        if (is_dir) { strcpy(size, "<DIR>"); dirs++; }
        else        { fmt_size(size, sizeof size, fi_a.fsize); files++; bytes += fi_a.fsize; }
        // 16 + 2 + 13 + 2 = 33 columns before the name; names cut to fit 79
        const int name_max = 79 - 33;
        if ((int)strlen(fi_a.fname) > name_max)
            printf("  %s %13s  %.*s...\n", when, size, name_max - 3, fi_a.fname);
        else
            printf("  %s %13s  %s\n", when, size, fi_a.fname);
        if (console_key_pressed()) { printf("(stopped)\n"); break; }
    }
    f_closedir(&dir_a);
    char total[20];
    fmt_size(total, sizeof total, bytes);
    printf("  %u file%s (%s bytes), %u folder%s\n",
           files, files == 1 ? "" : "s", total, dirs, dirs == 1 ? "" : "s");
}

static void cmd_cat(const char *name) {
    FRESULT r = f_open(&f_a, name, FA_READ);
    if (r != FR_OK) { fail("cat", name, r); return; }
    UINT got;
    bool stopped = false, last_nl = true;
    while (!stopped && (r = f_read(&f_a, io_buf, sizeof io_buf, &got)) == FR_OK && got > 0) {
        for (UINT i = 0; i < got; i++) {
            unsigned char c = (unsigned char)io_buf[i];
            if (c == '\r') continue;                        // CRLF -> LF
            if (c != '\n' && c != '\t' && (c < 0x20 || c > 0x7E)) c = '.';
            putchar(c);
            last_nl = (c == '\n');
        }
        if (console_key_pressed()) stopped = true;
    }
    if (!last_nl) putchar('\n');
    if (r != FR_OK) fail("cat", name, r);
    if (stopped) printf("(stopped)\n");
    f_close(&f_a);
}

// write / append: the text is the rest of the line after the file name
static void cmd_write(const char *args, bool append) {
    const char *cmd = append ? "append" : "write";
    while (*args == ' ') args++;
    char name[128];
    size_t n = 0;
    if (*args == '"') {
        args++;
        while (*args && *args != '"' && n < sizeof name - 1) name[n++] = *args++;
        if (*args == '"') args++;
    } else {
        while (*args && *args != ' ' && n < sizeof name - 1) name[n++] = *args++;
    }
    name[n] = '\0';
    if (*args == ' ') args++;
    if (!name[0]) { printf("Usage: %s FILE TEXT\n", cmd); return; }

    FRESULT r = f_open(&f_a, name, FA_WRITE | (append ? FA_OPEN_APPEND : FA_CREATE_ALWAYS));
    if (r != FR_OK) { fail(cmd, name, r); return; }
    UINT put;
    size_t len = strlen(args);
    r = f_write(&f_a, args, (UINT)len, &put);
    if (r == FR_OK) r = f_write(&f_a, "\n", 1, &put);
    FRESULT rc = f_close(&f_a);
    if (r == FR_OK) r = rc;
    if (r != FR_OK) fail(cmd, name, r);
    else printf("%s: %u bytes %s\n", name, (unsigned)len + 1, append ? "added" : "written");
}

static void cmd_cp(const char *src, const char *dst) {
    uint8_t *buf = malloc(COPY_BUF);
    if (!buf) { printf(ANSI_RED "cp: not enough memory" ANSI_RESET "\n"); return; }
    FRESULT r = f_open(&f_a, src, FA_READ);
    if (r != FR_OK) { fail("cp", src, r); free(buf); return; }
    r = f_open(&f_b, dst, FA_WRITE | FA_CREATE_NEW);
    if (r != FR_OK) { fail("cp", dst, r); f_close(&f_a); free(buf); return; }
    FSIZE_t total = 0;
    UINT got, put;
    while ((r = f_read(&f_a, buf, COPY_BUF, &got)) == FR_OK && got > 0) {
        r = f_write(&f_b, buf, got, &put);
        if (r == FR_OK && put < got) r = FR_DENIED;         // card full
        if (r != FR_OK) break;
        total += got;
    }
    f_close(&f_a);
    FRESULT rc = f_close(&f_b);
    if (r == FR_OK) r = rc;
    free(buf);
    if (r != FR_OK) { fail("cp", NULL, r); f_unlink(dst); return; }
    char sz[20];
    fmt_size(sz, sizeof sz, total);
    printf("Copied %s bytes\n", sz);
}

static void cmd_df(void) {
    DWORD free_clusters;
    FATFS *fs;
    printf("Counting free space...\r");
    FRESULT r = f_getfree("", &free_clusters, &fs);
    printf("\x1b[K");
    if (r != FR_OK) { fail("df", NULL, r); return; }
    char label[24] = "";
    DWORD serial = 0;
    f_getlabel("", label, &serial);
    uint64_t csize = (uint64_t)fs->csize * SD_SECTOR_SIZE;
    uint64_t total = (uint64_t)(fs->n_fatent - 2) * csize;
    uint64_t freeb = (uint64_t)free_clusters * csize;
    printf("Volume : %s, label '%s', serial %04lX-%04lX\n", fs_type_name(fs->fs_type), label,
           (unsigned long)(serial >> 16), (unsigned long)(serial & 0xFFFF));
    printf("Size   : %llu MB in %lu KB clusters\n",
           (unsigned long long)(total >> 20), (unsigned long)(csize / 1024));
    printf("Free   : %llu MB (%.1f%%)\n", (unsigned long long)(freeb >> 20),
           total ? 100.0 * (double)freeb / (double)total : 0.0);
}

static void cmd_fsbench(const char *arg) {
    int kb = arg[0] ? atoi(arg) : 1024;
    if (kb < 4 || kb > 65536) { printf("Usage: fsbench [KB]  (4-65536, default 1024)\n"); return; }
    const char *name = "/fsbench.tmp";
    uint8_t *buf = malloc(COPY_BUF);
    if (!buf) { printf(ANSI_RED "fsbench: not enough memory" ANSI_RESET "\n"); return; }
    for (int i = 0; i < COPY_BUF; i++) buf[i] = (uint8_t)(i * 7 + 3);
    UINT n;
    int chunks = kb * 1024 / COPY_BUF;
    printf("File speed test: %d KB to %s, %d-byte writes and reads\n", chunks * COPY_BUF / 1024,
           name, COPY_BUF);

    FRESULT r = f_open(&f_a, name, FA_WRITE | FA_CREATE_ALWAYS);
    uint64_t t0 = time_us_64();
    for (int i = 0; r == FR_OK && i < chunks; i++) {
        r = f_write(&f_a, buf, COPY_BUF, &n);
        if (r == FR_OK && n < COPY_BUF) r = FR_DENIED;
    }
    if (r == FR_OK) r = f_close(&f_a); else f_close(&f_a);
    uint64_t t1 = time_us_64();
    if (r != FR_OK) { fail("fsbench write", NULL, r); f_unlink(name); free(buf); return; }

    uint32_t bad = 0;
    r = f_open(&f_a, name, FA_READ);
    uint64_t t2 = time_us_64();
    for (int i = 0; r == FR_OK && i < chunks; i++) {
        r = f_read(&f_a, buf, COPY_BUF, &n);
        if (r == FR_OK && n < COPY_BUF) r = FR_INT_ERR;
        for (int k = 0; r == FR_OK && k < COPY_BUF; k++) if (buf[k] != (uint8_t)(k * 7 + 3)) bad++;
    }
    uint64_t t3 = time_us_64();
    f_close(&f_a);
    f_unlink(name);
    free(buf);
    if (r != FR_OK) { fail("fsbench read", NULL, r); return; }
    float mb = chunks * (float)COPY_BUF / (1024.0f * 1024.0f);
    printf("  Write : %6.0f KB/s\n", mb * 1024.0f / ((t1 - t0) / 1e6f));
    printf("  Read  : %6.0f KB/s (includes checking the data)\n", mb * 1024.0f / ((t3 - t2) / 1e6f));
    if (bad) printf(ANSI_RED "  %lu bytes read back wrong" ANSI_RESET "\n", (unsigned long)bad);
    else     printf("  Data  : read back correctly\n");
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

void fs_init(void) {
    if (!sdcard_present()) return;              // sdcard_init() has said so already
    FRESULT r = do_mount();
    if (r == FR_OK) print_mount_line();
    else printf("\x1b[38;5;244mSD: %s\x1b[0m\n", fr_text(r));
}

void fs_task(void) {
    if (sdcard_changes() == mounted_gen) return;
    bool present = sdcard_present();
    FRESULT r = do_mount();
    if (!present) return;                       // removal: sdcard.c printed it
    if (r == FR_OK) print_mount_line();
    else printf("SD: %s\n", fr_text(r));
}

bool fs_mounted(void) {
    return mounted && mounted_gen == sdcard_changes();
}

const char *fs_prompt_path(void) {
    return fs_mounted() ? cwd : NULL;
}

static bool word_is(const char *line, const char *name, const char **args) {
    size_t n = strlen(name);
    if (strncmp(line, name, n) != 0 || (line[n] != '\0' && line[n] != ' ')) return false;
    *args = line + n;
    while (**args == ' ') (*args)++;
    return true;
}

bool fs_handle(const char *line) {
    const char *a;
    char buf[160];
    char *argv[MAX_ARGS];
    int argc;

    #define ARGS() (strncpy(buf, a, sizeof buf - 1), buf[sizeof buf - 1] = '\0', \
                    argc = split_args(buf, argv, MAX_ARGS))

    if (word_is(line, "ls", &a) || word_is(line, "dir", &a)) {
        if (!need_fs()) return true;
        ARGS();
        cmd_ls(argc >= 1 ? argv[0] : "");
    } else if (word_is(line, "cd", &a)) {
        if (!need_fs()) return true;
        ARGS();
        const char *path = argc >= 1 ? argv[0] : "/";
        FRESULT r = f_chdir(path);
        if (r != FR_OK) fail("cd", path, r);
        else if (f_getcwd(cwd, sizeof cwd) != FR_OK) strcpy(cwd, "/");
    } else if (strcmp(line, "pwd") == 0) {
        if (!need_fs()) return true;
        FRESULT r = f_getcwd(buf, sizeof buf);
        if (r != FR_OK) fail("pwd", NULL, r);
        else printf("%s\n", buf);
    } else if (word_is(line, "cat", &a) || word_is(line, "type", &a)) {
        if (!need_fs()) return true;
        ARGS();
        if (argc != 1) { printf("Usage: cat FILE\n"); return true; }
        cmd_cat(argv[0]);
    } else if (word_is(line, "write", &a)) {
        if (need_fs()) cmd_write(a, false);
    } else if (word_is(line, "append", &a)) {
        if (need_fs()) cmd_write(a, true);
    } else if (word_is(line, "mkdir", &a)) {
        if (!need_fs()) return true;
        ARGS();
        if (argc != 1) { printf("Usage: mkdir DIR\n"); return true; }
        FRESULT r = f_mkdir(argv[0]);
        if (r != FR_OK) fail("mkdir", argv[0], r);
    } else if (word_is(line, "rm", &a) || word_is(line, "del", &a)) {
        if (!need_fs()) return true;
        ARGS();
        if (argc != 1) { printf("Usage: rm FILE  (or an empty folder)\n"); return true; }
        FRESULT r = f_unlink(argv[0]);
        if (r != FR_OK) fail("rm", argv[0], r);
    } else if (word_is(line, "mv", &a) || word_is(line, "ren", &a)) {
        if (!need_fs()) return true;
        ARGS();
        if (argc != 2) { printf("Usage: mv OLD NEW\n"); return true; }
        FRESULT r = f_rename(argv[0], argv[1]);
        if (r != FR_OK) fail("mv", argv[0], r);
    } else if (word_is(line, "cp", &a) || word_is(line, "copy", &a)) {
        if (!need_fs()) return true;
        ARGS();
        if (argc != 2) { printf("Usage: cp SRC DST  (DST must not exist)\n"); return true; }
        cmd_cp(argv[0], argv[1]);
    } else if (strcmp(line, "df") == 0) {
        if (need_fs()) cmd_df();
    } else if (word_is(line, "fsbench", &a)) {
        if (need_fs()) cmd_fsbench(a);
    } else {
        return false;
    }
    #undef ARGS
    return true;
}
