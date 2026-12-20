#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "sdcard.h"
#include "console.h"
#include "vterm.h"
#include "fs.h"
#include "usbdisk.h"
#ifdef FS_HOST_TEST
#define FS_PSRAM
#define FS_PSRAM_READY()    true
#else
#include "psramctl.h"
#define FS_PSRAM    __uninitialized_psram("fs")     // big buffers live in PSRAM: internal RAM is scarce
#include "ppool.h"
#define FS_PSRAM_READY()    psramctl_ready()
#endif

static FATFS    fatfs;
static bool     mounted = false;
static uint32_t mounted_gen = 0xFFFFFFFFu;  // sdcard_changes() when last mounted/tried
static FRESULT  mount_result = FR_NOT_READY;
static char     cwd[128] = "/";             // current folder, for the prompt

#define COPY_BUF    4096                    // copy (taken from the heap while running); fsbench's default write size

// File objects (~560 bytes each), names and work buffers are static, not on the
// 4 KB core-0 stack; only one command runs at a time
// They live in PSRAM (about 4.5 KB), so the file commands need PSRAM; mounting
// the card doesn't. PSRAM isn't cleared at start-up: fs_init() clears them.
static FIL     FS_PSRAM f_a, f_b;
static FIL     FS_PSRAM f_redir;            // 'command > file'
static DIR     FS_PSRAM dir_a;
static FILINFO FS_PSRAM fi_a, fi_b;
static char    FS_PSRAM io_buf[256];
static char    FS_PSRAM line_buf[256];      // find: the line being put together
static char    FS_PSRAM path_a[256], path_b[256];   // full names built from folder + name
static char    FS_PSRAM pat_dir[256];       // folder part of "folder/pattern"
static char    FS_PSRAM walk_path[256];     // folder being visited by walk()

#define MAX_ARGS    6
#define MAX_SW      6
static char  argbuf[160];
static char *argv[MAX_ARGS];                // words that aren't switches
static char line_sep = '/';                 // the separator the command line used: paths printed back match it
static char *sw[MAX_SW];                    // switches, without the '/' ("s", "on", "o-d")
static int   n_sw;

#define IS_SEP(c)   ((c) == '/' || (c) == '\\')
#define P(path)     ((path)[0] ? (path) : ".")      // "" means the current folder

extern volatile int fs_diskio_busy;         // fs_diskio.c: inside a card read or write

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
    if (mounted) f_unmount("0:");               // (drive 0 is the SD card; 1 and 2 are \thumb1, \thumb2)
    mounted = false;
    if (!sdcard_present()) return mount_result = FR_NOT_READY;
    mount_result = f_mount(&fatfs, "0:", 1);
    mounted = (mount_result == FR_OK);
    if (mounted) { f_chdir("/"); strcpy(cwd, "/"); }
    return mount_result;
}

static void print_mount_line(void) {
    char label[24] = "";
    DWORD serial = 0;
    f_getlabel("0:", label, &serial);
    uint32_t cluster_kb = (uint32_t)fatfs.csize * SD_SECTOR_SIZE / 1024;
    uint64_t total = (uint64_t)(fatfs.n_fatent - 2) * fatfs.csize * SD_SECTOR_SIZE;
    printf("\x1b[38;5;244mSD: %s volume%s%s%s, %lu MB, %lu KB clusters\x1b[0m\n",
           fs_type_name(fatfs.fs_type), label[0] ? " '" : "", label, label[0] ? "'" : "",
           (unsigned long)(total >> 20), (unsigned long)cluster_kb);
}

static bool need_fs(void) {
    if (!FS_PSRAM_READY()) {
        printf(ANSI_RED "The file commands keep their buffers in PSRAM, which wasn't found" ANSI_RESET " (see 'psram')\n");
        return false;
    }
    FRESULT r = do_mount();
    if (r == FR_OK) return true;
    if (r == FR_NOT_READY) printf(ANSI_RED "No SD card" ANSI_RESET "\n");
    else fail("SD card", NULL, r);
    return false;
}

// Is this word a switch for a command whose switch letters are 'letters'?
// Switches are DOS-style: "/s", "/w" ... are one letter; the sort switch is
// "/o" with at most one key ("/on", "/o-d", "/o:s"). Anything else that starts
// with '/' is a path. A folder really called "/s" can be written \s or "/s".
static bool is_switch(const char *w, const char *letters) {
    if (w[0] != '/' || !w[1]) return false;
    char c = (char)tolower((unsigned char)w[1]);
    if (!strchr(letters, c)) return false;
    if (c != 'o') return w[2] == '\0';
    const char *p = w + 2;
    if (*p == ':') p++;
    if (*p == '-') p++;
    if (*p && strchr("nsdegNSDEG", *p)) p++;
    return *p == '\0';
}

// Split 'args' into words (double quotes keep spaces in a word, and a quoted
// word is never a switch). Words go to argv[], switches to sw[]. Returns the
// number of words, or -1 if there are too many.
static int parse_args(const char *args, const char *letters) {
    strncpy(argbuf, args, sizeof argbuf - 1);
    argbuf[sizeof argbuf - 1] = '\0';
    int n = 0;
    n_sw = 0;
    line_sep = 0;
    char *p = argbuf;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        bool quoted = (*p == '"');
        char *w;
        if (quoted) {
            w = ++p;
            while (*p && *p != '"') p++;
        } else {
            w = p;
            while (*p && *p != ' ') p++;
        }
        if (*p) *p++ = '\0';
        if (!quoted && is_switch(w, letters)) {
            if (n_sw < MAX_SW) sw[n_sw++] = w + 1;
        } else {
            if (n == MAX_ARGS) return -1;
            for (const char *c = w; *c && !line_sep; c++) if (IS_SEP(*c)) line_sep = *c;   // the first one typed
            argv[n++] = w;
        }
    }
    if (!line_sep) line_sep = '/';
    return n;
}

// The switch that starts with this letter (text after the letter), or NULL
static const char *has_sw(char letter) {
    for (int i = 0; i < n_sw; i++)
        if (tolower((unsigned char)sw[i][0]) == letter) return sw[i] + 1;
    return NULL;
}

static bool has_wild(const char *s) { return strpbrk(s, "*?") != NULL; }

// Last part of a path ("docs/a.txt" -> "a.txt")
static const char *base_name(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++) if (IS_SEP(*p)) b = p + 1;
    return b;
}

// out = folder + separator + name ("" or "." as the folder gives just the
// name). The separator is the folder's own last one, else the command line's.
static bool join_path(char *out, size_t n, const char *folder, const char *name) {
    size_t fl = strlen(folder);
    if (fl == 1 && folder[0] == '.') fl = 0;
    bool sep = fl > 0 && !IS_SEP(folder[fl - 1]);
    if (fl + (sep ? 1 : 0) + strlen(name) >= n) return false;
    char use = line_sep;
    for (size_t i = 0; i < fl; i++) if (IS_SEP(folder[i])) use = folder[i];
    memcpy(out, folder, fl);
    if (sep) out[fl++] = use;
    strcpy(out + fl, name);
    return true;
}

// Split "folder/pattern": the folder goes into pat_dir ("" = current folder),
// and the pattern is returned. DOS's "*.*" means every name, so it becomes "*".
static const char *split_spec(const char *spec) {
    const char *b = base_name(spec);
    size_t fl = (size_t)(b - spec);
    if (fl >= sizeof pat_dir) fl = sizeof pat_dir - 1;
    memcpy(pat_dir, spec, fl);
    pat_dir[fl] = '\0';
    if (fl > 1 && IS_SEP(pat_dir[fl - 1])) pat_dir[fl - 1] = '\0';   // "docs/" -> "docs"; "/" stays
    return strcmp(b, "*.*") == 0 ? "*" : b;
}

// Wildcards are only handled in the last part of a path
static bool wild_folder(const char *cmd, const char *spec) {
    const char *b = base_name(spec);
    for (const char *p = spec; p < b; p++) {
        if (*p == '*' || *p == '?') {
            printf(ANSI_RED "%s: wildcards work in the file name only, not the folder" ANSI_RESET "\n", cmd);
            return true;
        }
    }
    return false;
}

static bool is_dir(const char *path) {
    if (!path[0] || strcmp(path, ".") == 0 || strcmp(path, "..") == 0) return true;
    if (IS_SEP(path[0]) && !path[1]) return true;                       // the top folder
    return f_stat(path, &fi_b) == FR_OK && (fi_b.fattrib & AM_DIR);
}

static bool hidden(BYTE attr) { return (attr & (AM_HID | AM_SYS)) != 0; }   // e.g. "System Volume Information"

// ---------------------------------------------------------------------------
// Paging (/p) and "any key stops"
// ---------------------------------------------------------------------------

static bool pager_on;
static int  pager_rows, pager_count;

static void pager_begin(bool want) {
    pager_on = want && !console_redirected();
    pager_count = 0;
    pager_rows = 24;                                    // serial terminal: assume 24 lines
    if (console_current_session() == CONSOLE_LOCAL) {
        int cols, rows;
        vterm_size(&cols, &rows);
        if (rows > 4) pager_rows = rows;
    }
}

// Call after each line of a listing. False = stop (the user quit, or pressed
// a key when not paging).
static bool out_line(void) {
    if (!pager_on) {
        if (console_key_pressed()) { printf("(stopped)\n"); return false; }
        return true;
    }
    if (++pager_count < pager_rows - 1) return true;
    printf("-- More --  Space: next page, Enter: next line, Q: quit ");
    fflush(stdout);
    bool go = true;
    for (;;) {
        int c = console_raw_getc(-1);
        if (c == ' ')                       { pager_count = 0; break; }
        if (c == '\r' || c == '\n')         { pager_count = pager_rows - 2; break; }
        if (c == 'q' || c == 'Q' || c == 3) { go = false; break; }
    }
    printf("\r\x1b[K");
    return go;
}

// Ask a yes/no question on the terminal (even when output goes to a file)
static bool confirm(const char *question) {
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
    // 12-hour clock: 00:xx is 12:xx AM, 12:xx is 12:xx PM
    unsigned h = (unsigned)(t >> 11) % 24;
    unsigned h12 = h % 12 ? h % 12 : 12;
    snprintf(out, n, "%04u-%02u-%02u %02u:%02u %s",
             (unsigned)((d >> 9) + 1980), (unsigned)((d >> 5) & 15), (unsigned)(d & 31),
             h12, (unsigned)((t >> 5) & 63), h < 12 ? "AM" : "PM");
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Visiting folders and their subfolders (dir /s, tree, where, find /s)
// ---------------------------------------------------------------------------
// No recursion (the stack is small): one heap block per level holds the open
// folder and the entry read ahead, which is how 'last entry' is known for
// tree's lines. walk_path holds the folder or entry being visited.

#define WALK_DEPTH  12

typedef struct {
    DIR     d;
    size_t  plen;                   // length of this folder's path in walk_path
    bool    has;                    // an entry has been read ahead
    BYTE    attr;
    FSIZE_t size;
    char    name[FF_LFN_BUF + 1];
} level_t;

typedef bool (*walk_folder_fn)(const char *folder);     // false = stop
typedef bool (*walk_entry_fn)(const char *path, const char *name, BYTE attr, FSIZE_t size,
                              int depth, bool last);    // false = stop

static bool walk_all;               // include hidden and system entries
static bool walk_files;             // on_entry is called for files too, not only folders
static bool walk_skipped;           // something was too deep or its name too long

static void level_next(level_t *L) {
    L->has = false;
    while (f_readdir(&L->d, &fi_a) == FR_OK && fi_a.fname[0]) {
        if (!walk_all && hidden(fi_a.fattrib)) continue;
        if (!walk_files && !(fi_a.fattrib & AM_DIR)) continue;
        L->has = true;
        L->attr = fi_a.fattrib;
        L->size = fi_a.fsize;
        strcpy(L->name, fi_a.fname);
        return;
    }
}

static void walk(const char *root, walk_folder_fn on_folder, walk_entry_fn on_entry) {
    static level_t *lv[WALK_DEPTH];
    int depth = -1;
    bool enter = true;              // walk_path is a folder to go into
    walk_skipped = false;
    strncpy(walk_path, (root[0] == '.' && !root[1]) ? "" : root, sizeof walk_path - 1);
    walk_path[sizeof walk_path - 1] = '\0';

    for (;;) {
        if (enter) {
            enter = false;
            if (on_folder && !on_folder(walk_path)) break;
            level_t *L = depth + 1 < WALK_DEPTH ? malloc(sizeof *L) : NULL;
            if (!L) {
                walk_skipped = true;
            } else if (f_opendir(&L->d, P(walk_path)) != FR_OK) {
                free(L);
            } else {
                L->plen = strlen(walk_path);
                lv[++depth] = L;
                level_next(L);
            }
        }
        if (depth < 0) break;
        level_t *L = lv[depth];
        walk_path[L->plen] = '\0';                  // back to this folder's own path
        if (!L->has) {
            f_closedir(&L->d);
            free(L);
            depth--;
            continue;
        }
        BYTE attr = L->attr;
        FSIZE_t size = L->size;
        size_t pl = L->plen;
        bool sep = pl > 0 && !IS_SEP(walk_path[pl - 1]);
        if (pl + (sep ? 1 : 0) + strlen(L->name) >= sizeof walk_path) {
            walk_skipped = true;
            level_next(L);
            continue;
        }
        if (sep) walk_path[pl++] = '/';
        strcpy(walk_path + pl, L->name);
        level_next(L);                              // read ahead: is this the last one here?
        if (on_entry && !on_entry(walk_path, walk_path + pl, attr, size, depth, !L->has)) break;
        if (attr & AM_DIR) enter = true;
    }
    while (depth >= 0) {
        f_closedir(&lv[depth]->d);
        free(lv[depth--]);
    }
}

// ---------------------------------------------------------------------------
// dir
// ---------------------------------------------------------------------------

typedef struct {
    bool sub, wide, bare, all;      // /s /w /b /a
    bool sort, rev, group;          // /o: sorted, reversed, folders first
    char key;                       // n name, s size, d date, e extension
} dir_opts_t;

typedef struct {
    FSIZE_t size;
    WORD    date, time;
    BYTE    attr;
    char   *name;
} ent_t;

static dir_opts_t  dopt;
static const char *dir_pat;         // "*" or the pattern asked for
static struct { unsigned files, dirs, folders; FSIZE_t bytes; } dir_total;

static int ent_cmp(const ent_t *a, const ent_t *b) {
    if (dopt.group) {
        bool da = (a->attr & AM_DIR) != 0, db = (b->attr & AM_DIR) != 0;
        if (da != db) return da ? -1 : 1;
    }
    int c = 0;
    if (dopt.key == 's') {
        c = (a->size > b->size) - (a->size < b->size);
    } else if (dopt.key == 'd') {
        c = (a->date > b->date) - (a->date < b->date);
        if (c == 0) c = (a->time > b->time) - (a->time < b->time);
    } else if (dopt.key == 'e') {
        const char *ea = strrchr(a->name, '.'), *eb = strrchr(b->name, '.');
        c = strcasecmp(ea ? ea : "", eb ? eb : "");
    }
    if (c == 0) c = strcasecmp(a->name, b->name);
    return dopt.rev ? -c : c;
}

static void ent_sort(ent_t *e, unsigned n) {            // shell sort: no recursion, no extra memory
    for (unsigned gap = n / 2; gap > 0; gap /= 2) {
        for (unsigned i = gap; i < n; i++) {
            ent_t t = e[i];
            unsigned j = i;
            for (; j >= gap && ent_cmp(&e[j - gap], &t) > 0; j -= gap) e[j] = e[j - gap];
            e[j] = t;
        }
    }
}

static bool dir_header(const char *folder, bool *headed) {
    if (*headed) return true;
    *headed = true;
    if (!dopt.sub || dopt.bare) return true;
    if (folder[0]) printf("\n Folder: %s\n", folder);
    else printf("\n Folder: %s\n", f_getcwd(path_b, sizeof path_b) == FR_OK ? path_b : ".");
    if (pager_on) pager_count += 1;
    return out_line();
}

// Colors by kind of file, so programs, pictures, sound and so on stand out.
// Plain when the listing goes to a file ('dir > list.txt') or with /b.
static const struct { const char *ext; const char *color; } kind_color[] = {
    { "BIN",  "\x1b[92m" },              // programs: bright green
    { "BINX", "\x1b[96m" },              // shredx (desktop) programs: bright cyan
    { "BAS",  "\x1b[93m" },              // QBasic: bright yellow
    { "BAT",  "\x1b[38;5;214m" },        // batch files: amber
    { "UF2",  "\x1b[91m" },              // firmware: bright red
    { "PNG",  "\x1b[95m" }, { "JPG", "\x1b[95m" }, { "JPEG", "\x1b[95m" },
    { "BMP",  "\x1b[95m" }, { "GIF", "\x1b[95m" },             // pictures: bright magenta
    { "MP3",  "\x1b[38;5;208m" }, { "WAV", "\x1b[38;5;208m" },  // sound: orange
    { "DIP",  "\x1b[38;5;208m" }, { "AVT", "\x1b[38;5;208m" },  // voices, avatars
    { "ZIP",  "\x1b[31m" }, { "GZ", "\x1b[31m" },               // archives: red
    { "TXT",  "\x1b[37m" }, { "MD", "\x1b[37m" }, { "LOG", "\x1b[37m" },
    { "CFG",  "\x1b[37m" }, { "INI", "\x1b[37m" }, { "CSV", "\x1b[37m" },
    { "HTM",  "\x1b[37m" }, { "HTML", "\x1b[37m" },             // text: white (as other files)
};
#define DIR_COLOR_DIR    "\x1b[94m"      // folders: bright blue
#define DIR_COLOR_HIDDEN "\x1b[38;5;244m" // hidden and system: gray

static bool dir_colors(void) { return !dopt.bare && !console_redirected(); }

static const char *name_color(const char *name, BYTE attr) {
    if (!dir_colors()) return NULL;
    if (attr & (AM_HID | AM_SYS)) return DIR_COLOR_HIDDEN;
    if (attr & AM_DIR) return DIR_COLOR_DIR;
    const char *dot = strrchr(name, '.');
    if (!dot) return NULL;
    for (size_t i = 0; i < sizeof kind_color / sizeof kind_color[0]; i++)
        if (!strcasecmp(dot + 1, kind_color[i].ext)) return kind_color[i].color;
    return NULL;
}

// One line of a listing
static bool dir_print(const char *folder, const char *name, BYTE attr, FSIZE_t fsize, WORD d, WORD t) {
    if (dopt.bare) {
        if (dopt.sub && join_path(path_a, sizeof path_a, folder, name)) printf("%s\n", path_a);
        else printf("%s\n", name);
        return out_line();
    }
    char when[24], size[20];
    fmt_time(when, sizeof when, d, t);
    if (attr & AM_DIR) strcpy(size, "<DIR>");
    else fmt_size(size, sizeof size, fsize);
    // 2 + 19 + 1 + 13 + 2 = 37 columns before the name; names cut to fit 79
    const int name_max = 79 - 37;
    const char *c = name_color(name, attr);
    printf("  %s %13s  %s", when, size, c ? c : "");
    if ((int)strlen(name) > name_max) printf("%.*s...", name_max - 3, name);
    else printf("%s", name);
    printf("%s\n", c ? ANSI_RESET : "");
    return out_line();
}

// Names only, in columns; folders in [brackets]
static bool dir_print_wide(const ent_t *e, unsigned n) {
    size_t widest = 1;
    for (unsigned i = 0; i < n; i++) {
        size_t l = strlen(e[i].name) + ((e[i].attr & AM_DIR) ? 2 : 0);
        if (l > widest) widest = l;
    }
    if (widest > 76) widest = 76;
    unsigned cols = (unsigned)(79 / (widest + 2));
    if (cols < 1) cols = 1;
    for (unsigned i = 0; i < n; i++) {
        bool d = (e[i].attr & AM_DIR) != 0;
        const char *c = name_color(e[i].name, e[i].attr);
        if (c) printf("%s", c);
        int used = printf(d ? "  [%.*s]" : "  %.*s", (int)(widest - (d ? 2 : 0)), e[i].name);
        if (c) printf(ANSI_RESET);
        bool row_end = (i % cols == cols - 1) || i == n - 1;
        if (row_end) {
            printf("\n");
            if (!out_line()) return false;
        } else {
            printf("%*s", (int)(widest + 2) - used, "");
        }
    }
    return true;
}

// List one folder. False = stop (walk() calls this for each folder with /s).
static bool dir_folder(const char *folder) {
    bool collect = dopt.sort || dopt.wide;      // these need the whole folder in memory
    bool go = true;
    for (;;) {
        ent_t *ents = NULL;
        unsigned n = 0, cap = 0, files = 0, dirs = 0;
        FSIZE_t bytes = 0;
        bool headed = false, no_mem = false;
        FRESULT r = f_findfirst(&dir_a, &fi_a, P(folder), dir_pat);
        if (r != FR_OK) { fail("dir", P(folder), r); return true; }
        for (; r == FR_OK && fi_a.fname[0] && go; r = f_findnext(&dir_a, &fi_a)) {
            if (!dopt.all && hidden(fi_a.fattrib)) continue;
            if (fi_a.fattrib & AM_DIR) dirs++;
            else { files++; bytes += fi_a.fsize; }
            if (!collect) {
                go = dir_header(folder, &headed) &&
                     dir_print(folder, fi_a.fname, fi_a.fattrib, fi_a.fsize, fi_a.fdate, fi_a.ftime);
                continue;
            }
            if (n == cap) {
                ent_t *bigger = realloc(ents, (cap + 64) * sizeof *ents);
                if (!bigger) { no_mem = true; break; }
                ents = bigger;
                cap += 64;
            }
            char *copy = malloc(strlen(fi_a.fname) + 1);
            if (!copy) { no_mem = true; break; }
            strcpy(copy, fi_a.fname);
            ents[n++] = (ent_t){ fi_a.fsize, fi_a.fdate, fi_a.ftime, fi_a.fattrib, copy };
        }
        f_closedir(&dir_a);
        if (r != FR_OK) fail("dir", P(folder), r);

        if (collect && !no_mem && n > 0) {
            if (dopt.sort) ent_sort(ents, n);
            go = dir_header(folder, &headed);
            if (go && dopt.wide && !dopt.bare) go = dir_print_wide(ents, n);
            else for (unsigned i = 0; i < n && go; i++)
                go = dir_print(folder, ents[i].name, ents[i].attr, ents[i].size, ents[i].date, ents[i].time);
        }
        for (unsigned i = 0; i < n; i++) free(ents[i].name);
        free(ents);
        if (no_mem) {                           // too big to hold: list it as it comes instead
            printf("  (too many entries to sort or show wide; listed as stored)\n");
            collect = false;
            continue;
        }

        if (files + dirs > 0) {
            dir_total.files += files;
            dir_total.dirs += dirs;
            dir_total.bytes += bytes;
            dir_total.folders++;
        }
        if (go && !dopt.bare && (files + dirs > 0 || !dopt.sub)) {
            char total[20];
            fmt_size(total, sizeof total, bytes);
            if (files + dirs == 0 && strcmp(dir_pat, "*") != 0)
                printf("  Nothing matches %s\n", dir_pat);
            else
                printf("  %u file%s (%s bytes), %u folder%s\n",
                       files, files == 1 ? "" : "s", total, dirs, dirs == 1 ? "" : "s");
            go = out_line();
        }
        return go;
    }
}

// The last line of a listing, as in DOS: space left on the card
static void dir_free_line(const char *folder) {
    DWORD free_clusters;
    FATFS *fs;
    if (f_getfree(folder, &free_clusters, &fs) != FR_OK) return;      // (the drive the folder is on)
    uint64_t freeb = (uint64_t)free_clusters * fs->csize * SD_SECTOR_SIZE;
    char text[24];
    fmt_size(text, sizeof text, (FSIZE_t)freeb);
    if (freeb >= (1ull << 30)) printf("  %s bytes free (%.1f GB)\n", text, (double)freeb / (double)(1ull << 30));
    else if (freeb >= (1ull << 20)) printf("  %s bytes free (%.1f MB)\n", text, (double)freeb / (double)(1ull << 20));
    else printf("  %s bytes free\n", text);
    out_line();
}

static void cmd_dir(int argc) {
    memset(&dopt, 0, sizeof dopt);
    dopt.sub  = has_sw('s') != NULL;
    dopt.wide = has_sw('w') != NULL;
    dopt.bare = has_sw('b') != NULL;
    dopt.all  = has_sw('a') != NULL;
    const char *o = has_sw('o');
    if (o) {
        dopt.sort = true;
        if (*o == ':') o++;
        if (*o == '-') { dopt.rev = true; o++; }
        dopt.key = *o ? (char)tolower((unsigned char)*o) : 'n';
        if (dopt.key == 'g' || !*o) { dopt.group = true; dopt.key = 'n'; }     // /o alone: folders first, by name
    }

    const char *spec = argc >= 1 ? argv[0] : "";
    const char *folder;
    if (!spec[0]) {
        folder = "";
        dir_pat = "*";
    } else if (wild_folder("dir", spec)) {
        return;
    } else if (!has_wild(spec) && is_dir(spec)) {
        folder = spec;
        dir_pat = "*";
    } else {                                    // a pattern, or one file's name
        dir_pat = split_spec(spec);
        folder = pat_dir;
    }

    memset(&dir_total, 0, sizeof dir_total);
    pager_begin(has_sw('p') != NULL);
    if (!dopt.sub) {
        if (dir_folder(folder) && !dopt.bare) dir_free_line(folder);
        return;
    }
    walk_all = dopt.all;
    walk_files = false;
    walk(folder, dir_folder, NULL);
    if (!dopt.bare) {
        char total[20];
        fmt_size(total, sizeof total, dir_total.bytes);
        if (dir_total.folders == 0) printf("  Nothing matches %s\n", dir_pat);
        else printf("\n  Total: %u file%s (%s bytes) and %u folder%s, from %u folder%s listed\n",
                    dir_total.files, dir_total.files == 1 ? "" : "s", total,
                    dir_total.dirs, dir_total.dirs == 1 ? "" : "s",
                    dir_total.folders, dir_total.folders == 1 ? "" : "s");
        if (out_line()) dir_free_line(folder);
    }
    if (walk_skipped) printf("  (some folders were too deep or their names too long, and were skipped)\n");
}

// ---------------------------------------------------------------------------
// tree
// ---------------------------------------------------------------------------

static uint32_t tree_last;          // bit d set: the entry at depth d was its folder's last
static unsigned tree_dirs, tree_files;

static bool tree_entry(const char *path, const char *name, BYTE attr, FSIZE_t size, int depth, bool last) {
    (void)path; (void)size;
    for (int d = 0; d < depth; d++) printf((tree_last >> d) & 1 ? "    " : "|   ");
    bool is_folder = (attr & AM_DIR) != 0;
    printf("%s%s%s\n", last ? "\\---" : "+---", name, (is_folder && walk_files) ? "/" : "");
    if (last) tree_last |= 1u << depth;
    else      tree_last &= ~(1u << depth);
    if (is_folder) tree_dirs++; else tree_files++;
    return out_line();
}

static void cmd_tree(int argc) {
    const char *root = argc >= 1 ? argv[0] : "";
    if (root[0] && !is_dir(root)) { fail("tree", root, FR_NO_PATH); return; }
    if (root[0]) printf("%s\n", root);
    else if (f_getcwd(path_a, sizeof path_a) == FR_OK) printf("%s\n", path_a);
    tree_last = 0;
    tree_dirs = tree_files = 0;
    walk_all = has_sw('a') != NULL;
    walk_files = has_sw('f') != NULL;
    pager_begin(has_sw('p') != NULL);
    walk(root, NULL, tree_entry);
    if (walk_files) printf("%u folder%s, %u file%s\n", tree_dirs, tree_dirs == 1 ? "" : "s",
                           tree_files, tree_files == 1 ? "" : "s");
    else            printf("%u folder%s\n", tree_dirs, tree_dirs == 1 ? "" : "s");
    if (walk_skipped) printf("(some folders were too deep or their names too long, and were skipped)\n");
}

// ---------------------------------------------------------------------------
// where: find files by name in a folder and everything under it
// ---------------------------------------------------------------------------

static const char *where_pat;
static unsigned    where_found;

static bool where_folder(const char *folder) {
    FRESULT r = f_findfirst(&dir_a, &fi_a, P(folder), where_pat);
    bool go = true;
    for (; r == FR_OK && fi_a.fname[0] && go; r = f_findnext(&dir_a, &fi_a)) {
        if (!walk_all && hidden(fi_a.fattrib)) continue;
        if (!join_path(path_a, sizeof path_a, folder, fi_a.fname)) continue;
        printf("%s%s\n", path_a, (fi_a.fattrib & AM_DIR) ? "/" : "");
        where_found++;
        go = out_line();
    }
    f_closedir(&dir_a);
    return go;
}

static void cmd_where(int argc) {
    if (argc < 1 || argc > 2) { printf("Usage: where NAME [FOLDER]   (wildcards * and ?; looks in subfolders too)\n"); return; }
    where_pat = strcmp(argv[0], "*.*") == 0 ? "*" : argv[0];
    const char *root = argc == 2 ? argv[1] : "";
    if (root[0] && !is_dir(root)) { fail("where", root, FR_NO_PATH); return; }
    where_found = 0;
    walk_all = has_sw('a') != NULL;
    walk_files = false;
    pager_begin(has_sw('p') != NULL);
    walk(root, where_folder, NULL);
    if (where_found == 0) printf("Nothing matches %s\n", where_pat);
    else printf("%u found\n", where_found);
}

// ---------------------------------------------------------------------------
// find: lines of text in files
// ---------------------------------------------------------------------------

static struct {
    const char *text;
    size_t      text_len;
    bool        nocase, numbers, count_only;    // /i /n /c
    const char *pat;
    unsigned    files, lines;
} fnd;

static bool find_match(const char *line) {
    if (!fnd.nocase) return strstr(line, fnd.text) != NULL;
    for (; *line; line++)
        if (strncasecmp(line, fnd.text, fnd.text_len) == 0) return true;
    return false;
}

// False = stop
static bool find_in_file(const char *name) {
    FRESULT r = f_open(&f_a, name, FA_READ);
    if (r != FR_OK) { fail("find", name, r); return true; }
    fnd.files++;
    unsigned line_no = 0, hits = 0;
    size_t len = 0;
    bool go = true, more = true;
    UINT got;
    while (go && more) {
        r = f_read(&f_a, io_buf, sizeof io_buf, &got);
        if (r != FR_OK) { fail("find", name, r); break; }
        more = got > 0;
        for (UINT i = 0; go && i <= got; i++) {
            bool at_end = (i == got);
            if (at_end && (more || len == 0)) break;        // the last line may have no line ending
            char c = at_end ? '\n' : io_buf[i];
            if (c == '\r') continue;
            if (c != '\n' && len < sizeof line_buf - 1) {
                unsigned char u = (unsigned char)c;
                line_buf[len++] = (u == '\t' || (u >= 0x20 && u <= 0x7E)) ? c : '.';
                continue;
            }
            line_buf[len] = '\0';                            // a full line (or one too long: cut here)
            line_no++;
            if (find_match(line_buf)) {
                if (!fnd.count_only) {
                    if (hits == 0) { printf("---------- %s\n", name); go = out_line(); }
                    if (go) {
                        if (fnd.numbers) printf("[%u]%s\n", line_no, line_buf);
                        else             printf("%s\n", line_buf);
                        go = out_line();
                    }
                }
                hits++;
            }
            len = 0;
            if (c != '\n') line_buf[len++] = c;
        }
    }
    f_close(&f_a);
    fnd.lines += hits;
    if (fnd.count_only && go) { printf("---------- %s: %u\n", name, hits); go = out_line(); }
    return go;
}

static bool find_folder(const char *folder) {
    FRESULT r = f_findfirst(&dir_a, &fi_a, P(folder), fnd.pat);
    bool go = true;
    for (; r == FR_OK && fi_a.fname[0] && go; r = f_findnext(&dir_a, &fi_a)) {
        if ((fi_a.fattrib & AM_DIR) || hidden(fi_a.fattrib)) continue;
        if (!join_path(path_b, sizeof path_b, folder, fi_a.fname)) continue;
        go = find_in_file(path_b);
    }
    f_closedir(&dir_a);
    return go;
}

static void cmd_find(int argc) {
    if (argc < 2 || !argv[0][0]) {
        printf("Usage: find \"TEXT\" FILE...   (wildcards * and ? in the file name)\n");
        printf("       /i ignore case  /n line numbers  /c count only  /s subfolders  /p pause\n");
        return;
    }
    memset(&fnd, 0, sizeof fnd);
    fnd.text = argv[0];
    fnd.text_len = strlen(argv[0]);
    fnd.nocase = has_sw('i') != NULL;
    fnd.numbers = has_sw('n') != NULL;
    fnd.count_only = has_sw('c') != NULL;
    bool sub = has_sw('s') != NULL;
    pager_begin(has_sw('p') != NULL);
    for (int i = 1; i < argc; i++) {
        const char *spec = argv[i];
        if (wild_folder("find", spec)) return;
        unsigned before = fnd.files;
        bool go;
        if (sub || has_wild(spec)) {
            fnd.pat = split_spec(spec);
            if (sub) {
                walk_all = false;
                walk_files = false;
                strcpy(path_a, pat_dir);                    // walk() uses its own copy; pat_dir is reused
                walk(path_a, find_folder, NULL);
                go = true;
            } else {
                go = find_folder(pat_dir);
            }
            if (fnd.files == before) printf("Nothing matches %s\n", spec);
        } else {
            go = find_in_file(spec);
        }
        if (!go) break;
    }
}

// ---------------------------------------------------------------------------
// hexdump, type
// ---------------------------------------------------------------------------

static void cmd_hexdump(int argc) {
    if (argc < 1 || argc > 3) {
        printf("Usage: hexdump FILE [OFFSET [LENGTH]]   (0x.. for hex; /p pauses each page)\n");
        return;
    }
    char *end;
    FSIZE_t offset = 0, length = (FSIZE_t)-1;
    if (argc >= 2) {
        offset = strtoull(argv[1], &end, 0);
        if (end == argv[1] || *end) { printf("hexdump: bad offset %s\n", argv[1]); return; }
    }
    if (argc == 3) {
        length = strtoull(argv[2], &end, 0);
        if (end == argv[2] || *end) { printf("hexdump: bad length %s\n", argv[2]); return; }
    }
    FRESULT r = f_open(&f_a, argv[0], FA_READ);
    if (r != FR_OK) { fail("hexdump", argv[0], r); return; }
    FSIZE_t fsize = f_size(&f_a);
    if (offset > fsize) offset = fsize;
    if (length > fsize - offset) length = fsize - offset;
    r = f_lseek(&f_a, offset);
    pager_begin(has_sw('p') != NULL);
    FSIZE_t done = 0;
    bool go = true;
    while (r == FR_OK && go && done < length) {
        UINT want = (length - done) > 16 ? 16 : (UINT)(length - done), got;
        r = f_read(&f_a, io_buf, want, &got);
        if (r != FR_OK || got == 0) break;
        // 8 + 2 + 49 + 1 + 18 = 78 columns
        printf("%08llx  ", (unsigned long long)(offset + done));
        for (UINT i = 0; i < 16; i++) {
            if (i < got) printf("%02x ", (unsigned char)io_buf[i]);
            else         printf("   ");
            if (i == 7) printf(" ");
        }
        printf(" |");
        for (UINT i = 0; i < got; i++) {
            unsigned char c = (unsigned char)io_buf[i];
            putchar(c >= 0x20 && c <= 0x7E ? c : '.');
        }
        printf("|\n");
        done += got;
        go = out_line();
    }
    if (r != FR_OK) fail("hexdump", argv[0], r);
    f_close(&f_a);
    if (go) {
        char a[20], b[20];
        fmt_size(a, sizeof a, done);
        fmt_size(b, sizeof b, fsize);
        printf("%s of %s bytes\n", a, b);
    }
}

static void cmd_type(const char *name) {
    FRESULT r = f_open(&f_a, name, FA_READ);
    if (r != FR_OK) { fail("type", name, r); return; }
    pager_begin(has_sw('p') != NULL);
    UINT got;
    bool go = true, last_nl = true;
    while (go && (r = f_read(&f_a, io_buf, sizeof io_buf, &got)) == FR_OK && got > 0) {
        for (UINT i = 0; i < got && go; i++) {
            unsigned char c = (unsigned char)io_buf[i];
            if (c == '\r') continue;                        // CRLF -> LF
            if (c != '\n' && c != '\t' && (c < 0x20 || c > 0x7E)) c = '.';
            putchar(c);
            last_nl = (c == '\n');
            if (last_nl && pager_on) go = out_line();
        }
        if (!pager_on) go = out_line();                     // any key stops
    }
    if (!last_nl) putchar('\n');
    if (r != FR_OK) fail("type", name, r);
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

// Copy one file. overwrite = replace dst if it exists. Returns FR_OK, an
// error, or FR_INVALID_OBJECT when src and dst are the same file.
static FRESULT copy_file(const char *src, const char *dst, bool overwrite, FSIZE_t *bytes) {
    uint8_t *buf = malloc(COPY_BUF);
    if (!buf) return FR_NOT_ENOUGH_CORE;
    FRESULT r = f_open(&f_a, src, FA_READ);
    if (r != FR_OK) { free(buf); return r; }
    if (f_open(&f_b, dst, FA_READ) == FR_OK) {
        // A file copied onto itself (with /y it would be emptied first): same data start = same file
        bool same = f_a.obj.sclust != 0 && f_a.obj.sclust == f_b.obj.sclust;
        f_close(&f_b);
        if (same) { f_close(&f_a); free(buf); return FR_INVALID_OBJECT; }
    }
    r = f_open(&f_b, dst, FA_WRITE | (overwrite ? FA_CREATE_ALWAYS : FA_CREATE_NEW));
    if (r != FR_OK) { f_close(&f_a); free(buf); return r; }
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
    if (r != FR_OK) f_unlink(dst);
    else if (bytes) *bytes += total;
    return r;
}

static void copy_fail(const char *cmd, const char *name, FRESULT r) {
    if (r == FR_INVALID_OBJECT) printf(ANSI_RED "%s %s: source and destination are the same file" ANSI_RESET "\n", cmd, name);
    else if (r == FR_EXIST)     printf(ANSI_RED "%s %s: already exists (add /y to replace it)" ANSI_RESET "\n", cmd, name);
    else fail(cmd, name, r);
}

// copy, and move (ren):
//   SRC DST          one file; if DST is a folder, the file goes into it
//   PATTERN FOLDER   every matching file goes into the folder
// Move a file: renamed if it stays on the same drive, else (between the SD
// card and a thumb drive) copied and the original deleted
static FRESULT move_file(const char *src, const char *dst, bool overwrite, FSIZE_t *bytes) {
    FRESULT r = f_rename(src, dst);
    if (r != FR_INVALID_DRIVE) return r;
    r = copy_file(src, dst, overwrite, bytes);
    if (r == FR_OK) r = f_unlink(src);
    return r;
}

static void cmd_cp_mv(int argc, bool move) {
    const char *cmd = move ? "move" : "copy";
    if (!move && argc == 1) argv[argc++] = (char *)".";     // like DOS: "copy FILE" copies it into the current folder
    if (argc != 2) {
        if (move) printf("Usage: move OLD NEW        rename or move (also ren)\n"
                         "       move FILES FOLDER   move files into a folder (wildcards * and ?)\n");
        else      printf("Usage: copy SRC [DST] [/y]  copy a file (/y replaces DST if it exists;\n"
                         "                            no DST: into the current folder)\n"
                         "       copy FILES FOLDER   copy files into a folder (wildcards * and ?)\n");
        return;
    }
    const char *src = argv[0], *dst = argv[1];
    bool overwrite = has_sw('y') != NULL;
    if (wild_folder(cmd, src)) return;
    bool to_folder = is_dir(dst);

    if (!has_wild(src)) {
        if (to_folder) {
            if (!join_path(path_b, sizeof path_b, dst, base_name(src))) { fail(cmd, dst, FR_INVALID_NAME); return; }
            dst = path_b;
        }
        if (move) {
            FSIZE_t moved = 0;
            FRESULT r = move_file(src, dst, overwrite, &moved);
            if (r != FR_OK) fail(cmd, r == FR_EXIST ? dst : src, r);
            return;
        }
        FSIZE_t bytes = 0;
        FRESULT r = copy_file(src, dst, overwrite, &bytes);
        if (r != FR_OK) { copy_fail(cmd, r == FR_EXIST ? dst : src, r); return; }
        char sz[20];
        fmt_size(sz, sizeof sz, bytes);
        printf("Copied %s bytes\n", sz);
        return;
    }

    if (!to_folder) { printf(ANSI_RED "%s: with wildcards, the destination must be an existing folder" ANSI_RESET "\n", cmd); return; }
    const char *pat = split_spec(src);
    unsigned done = 0, failed = 0;
    FSIZE_t bytes = 0;
    FRESULT r = f_findfirst(&dir_a, &fi_a, P(pat_dir), pat);
    if (r != FR_OK) { fail(cmd, P(pat_dir), r); return; }
    for (; r == FR_OK && fi_a.fname[0]; r = f_findnext(&dir_a, &fi_a)) {
        if ((fi_a.fattrib & AM_DIR) || hidden(fi_a.fattrib)) continue;
        if (!join_path(path_a, sizeof path_a, pat_dir, fi_a.fname) ||
            !join_path(path_b, sizeof path_b, dst, fi_a.fname)) { failed++; continue; }
        FRESULT rr = move ? move_file(path_a, path_b, overwrite, &bytes) : copy_file(path_a, path_b, overwrite, &bytes);
        if (rr == FR_OK) { printf("  %s\n", path_a); done++; }
        else { copy_fail(cmd, rr == FR_EXIST ? path_b : path_a, rr); failed++; }
        if (console_key_pressed()) { printf("(stopped)\n"); break; }
    }
    f_closedir(&dir_a);
    if (done + failed == 0) { printf("Nothing matches %s\n", src); return; }
    if (move) printf("Moved %u file%s", done, done == 1 ? "" : "s");
    else {
        char sz[20];
        fmt_size(sz, sizeof sz, bytes);
        printf("Copied %u file%s (%s bytes)", done, done == 1 ? "" : "s", sz);
    }
    if (failed) printf(", %u not %s", failed, move ? "moved" : "copied");
    printf("\n");
}

// del: one file or empty folder, or every file matching a pattern
static void cmd_rm(int argc) {
    if (argc != 1) {
        printf("Usage: del FILE    delete a file or an empty folder\n"
               "       del FILES   delete matching files (wildcards * and ?; del * asks first)\n");
        return;
    }
    const char *spec = argv[0];
    if (wild_folder("del", spec)) return;
    if (!has_wild(spec)) {
        FRESULT r = f_unlink(spec);
        if (r != FR_OK) fail("del", spec, r);
        return;
    }
    const char *pat = split_spec(spec);
    if (strcmp(pat, "*") == 0 && !has_sw('y')) {
        snprintf(io_buf, sizeof io_buf, "Delete every file in %.200s", P(pat_dir));
        if (!confirm(io_buf)) return;
    }
    unsigned done = 0, failed = 0;
    FRESULT r = f_findfirst(&dir_a, &fi_a, P(pat_dir), pat);
    if (r != FR_OK) { fail("del", P(pat_dir), r); return; }
    for (; r == FR_OK && fi_a.fname[0]; r = f_findnext(&dir_a, &fi_a)) {
        if ((fi_a.fattrib & AM_DIR) || hidden(fi_a.fattrib)) continue;     // files only
        if (!join_path(path_a, sizeof path_a, pat_dir, fi_a.fname)) { failed++; continue; }
        FRESULT rr = f_unlink(path_a);
        if (rr == FR_OK) { printf("  %s\n", path_a); done++; }
        else { fail("del", path_a, rr); failed++; }
    }
    f_closedir(&dir_a);
    if (done + failed == 0) { printf("Nothing matches %s\n", spec); return; }
    printf("Deleted %u file%s", done, done == 1 ? "" : "s");
    if (failed) printf(", %u not deleted", failed);
    printf("\n");
}

static void cmd_vol(void) {
    DWORD free_clusters;
    FATFS *fs;
    printf("Counting free space...\r");
    FRESULT r = f_getfree("", &free_clusters, &fs);
    printf("\x1b[K");
    if (r != FR_OK) { fail("vol", NULL, r); return; }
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

#define BENCH_MAX_KB    64                      // the largest write size fsbench can try
#ifdef FS_HOST_TEST
static uint8_t bench_mem[BENCH_MAX_KB * 1024], *bench_buf = bench_mem;
#else
static uint8_t *bench_buf;                      // (64 KB from the PSRAM pool while fsbench runs)
#endif

// fsbench [KB [WRITE_KB]]: time writing and reading a file of KB kilobytes in
// pieces of WRITE_KB kilobytes. Bigger pieces give the card longer runs of
// sectors per command, up to the volume's cluster size.
static void fsbench_run(const char *arg);
static void cmd_fsbench(const char *arg) {
#ifndef FS_HOST_TEST
    bench_buf = ppool_alloc(BENCH_MAX_KB * 1024, PP_SYS);
    ppool_label(bench_buf, "fs bench");
    if (!bench_buf) { printf("fsbench: not enough free PSRAM (64 KB)\n"); return; }
    fsbench_run(arg);
    ppool_free(bench_buf);
    bench_buf = NULL;
#else
    fsbench_run(arg);
#endif
}

static void fsbench_run(const char *arg) {
    int kb = 1024, piece_kb = COPY_BUF / 1024;
    char extra;
    int got = arg[0] ? sscanf(arg, "%d %d %c", &kb, &piece_kb, &extra) : 0;
    if ((arg[0] && got < 1) || got > 2 || kb < 4 || kb > 65536 ||
        piece_kb < 1 || piece_kb > BENCH_MAX_KB) {
        printf("Usage: fsbench [KB [WRITE_KB]]\n"
               "  KB        size of the test file, 4-65536 (default 1024)\n"
               "  WRITE_KB  size of each write and read, 1-%d (default %d)\n",
               BENCH_MAX_KB, COPY_BUF / 1024);
        return;
    }
    const char *name = "/fsbench.tmp";
    uint8_t *buf = bench_buf;
    const UINT piece = (UINT)piece_kb * 1024;
    int chunks = kb / piece_kb;
    if (chunks < 1) chunks = 1;
    UINT n;
    printf("File speed test: %d KB to %s, %d KB writes and reads\n", chunks * piece_kb, name, piece_kb);

    for (UINT i = 0; i < piece; i++) buf[i] = (uint8_t)(i * 7 + 3);
    FRESULT r = f_open(&f_a, name, FA_WRITE | FA_CREATE_ALWAYS);
    uint64_t t0 = time_us_64();
    for (int i = 0; r == FR_OK && i < chunks; i++) {
        memcpy(buf, &i, sizeof i);              // each piece carries its number, so the check below
                                                // can tell a real read from data left in the buffer
        r = f_write(&f_a, buf, piece, &n);
        if (r == FR_OK && n < piece) r = FR_DENIED;
    }
    if (r == FR_OK) r = f_close(&f_a); else f_close(&f_a);
    uint64_t t1 = time_us_64();
    if (r != FR_OK) { fail("fsbench write", NULL, r); f_unlink(name); return; }

    uint32_t bad = 0;
    memset(buf, 0, piece);                      // nothing of what was written stays in memory
    r = f_open(&f_a, name, FA_READ);
    uint64_t t2 = time_us_64();
    for (int i = 0; r == FR_OK && i < chunks; i++) {
        r = f_read(&f_a, buf, piece, &n);
        if (r == FR_OK && n < piece) r = FR_INT_ERR;
        int stamp = -1;
        memcpy(&stamp, buf, sizeof stamp);
        if (r == FR_OK && stamp != i) bad += sizeof stamp;
        for (UINT k = sizeof stamp; r == FR_OK && k < piece; k++) if (buf[k] != (uint8_t)(k * 7 + 3)) bad++;
    }
    uint64_t t3 = time_us_64();
    f_close(&f_a);
    f_unlink(name);
    if (r != FR_OK) { fail("fsbench read", NULL, r); return; }
    float total_kb = (float)chunks * (float)piece_kb;
    printf("  Write : %6.0f KB/s\n", total_kb / ((t1 - t0) / 1e6f));
    printf("  Read  : %6.0f KB/s (includes checking the data)\n", total_kb / ((t3 - t2) / 1e6f));
    if (bad) printf(ANSI_RED "  %lu bytes read back wrong" ANSI_RESET "\n", (unsigned long)bad);
    else     printf("  Data  : read back correctly\n");
}

// ---------------------------------------------------------------------------
// Tab completion (console.c)
// ---------------------------------------------------------------------------

// Find a name in 'folder' ("" = the current folder) that starts with 'start'
// (upper and lower case alike), for the Tab key. Names are offered in
// alphabetical order: with 'after' NULL the first one (the last if
// 'backward'), otherwise the one that follows 'after' (or comes before it),
// going round from the end to the beginning. Hidden and system entries are
// left out, and with 'dirs_only' so are files. Returns false if nothing
// matches or there is no card.
bool fs_complete(const char *folder, const char *start, const char *after,
                 bool backward, bool dirs_only, char *out, size_t n) {
    if (!mounted || n == 0 || !FS_PSRAM_READY()) return false;
    size_t fl = strlen(folder);
    if (fl >= sizeof pat_dir) return false;
    memcpy(pat_dir, folder, fl + 1);
    if (fl > 1 && IS_SEP(pat_dir[fl - 1])) pat_dir[fl - 1] = '\0';      // "docs/" -> "docs"; "/" stays
    if (f_opendir(&dir_a, P(pat_dir)) != FR_OK) return false;

    size_t sl = strlen(start);
    char *best = path_a, *edge = path_b;        // best: the neighbor of 'after'; edge: where to go round to
    best[0] = edge[0] = '\0';
    while (f_readdir(&dir_a, &fi_a) == FR_OK && fi_a.fname[0]) {
        if (fi_a.fattrib & (AM_HID | AM_SYS)) continue;
        if (dirs_only && !(fi_a.fattrib & AM_DIR)) continue;
        if (strncasecmp(fi_a.fname, start, sl) != 0) continue;
        const char *name = fi_a.fname;
        if (strlen(name) >= sizeof path_a) continue;
        // 'edge' is the first name of all (the last, going backward)
        int c = edge[0] ? strcasecmp(name, edge) : 0;
        if (!edge[0] || (backward ? c > 0 : c < 0)) strcpy(edge, name);
        if (after) {
            c = strcasecmp(name, after);
            if (backward ? c < 0 : c > 0) {                             // on the right side of 'after' ...
                int d = best[0] ? strcasecmp(name, best) : 0;
                if (!best[0] || (backward ? d > 0 : d < 0)) strcpy(best, name);     // ... and the nearest so far
            }
        }
    }
    f_closedir(&dir_a);
    const char *pick = best[0] ? best : edge;
    if (!pick[0] || strlen(pick) >= n) return false;
    strcpy(out, pick);
    return true;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

void fs_init(void) {
    if (FS_PSRAM_READY()) {                     // PSRAM holds whatever was there before the reset
        memset(&f_a, 0, sizeof f_a);         memset(&f_b, 0, sizeof f_b);
        memset(&f_redir, 0, sizeof f_redir); memset(&dir_a, 0, sizeof dir_a);
        memset(&fi_a, 0, sizeof fi_a);       memset(&fi_b, 0, sizeof fi_b);
        io_buf[0] = line_buf[0] = path_a[0] = path_b[0] = pat_dir[0] = walk_path[0] = '\0';
    }
    if (!sdcard_present()) return;              // sdcard_init() has said so already
    FRESULT r = do_mount();
    if (r == FR_OK) print_mount_line();
    else printf("\x1b[38;5;244mSD: %s\x1b[0m\n", fr_text(r));
}

void fs_task(void) {
    usbdisk_fs_task();                          // USB thumb drives arriving and leaving
    if (sdcard_changes() == mounted_gen) return;
    bool present = sdcard_present();
    FRESULT r = do_mount();
    if (!present) return;                       // removal: sdcard.c printed it
    if (r == FR_OK) print_mount_line();
    else printf("SD: %s\n", fr_text(r));
}

// A thumb drive has gone (pulled out or ejected): if the current folder was on
// it, go back to the SD card's top folder
void fs_drive_gone(int vol) {
    char name[10];
    snprintf(name, sizeof name, "/thumb%d", vol);
    size_t n = strlen(name);
    if (strncasecmp(cwd, name, n) == 0 && (cwd[n] == '\0' || cwd[n] == '/')) {
        f_chdir("/");
        strcpy(cwd, "/");
    }
}

bool fs_mounted(void) {
    return mounted && mounted_gen == sdcard_changes();
}

const char *fs_prompt_path(void) {
    return fs_mounted() ? cwd : NULL;
}

// ---------------------------------------------------------------------------
// 'command > file' and 'command >> file' (console.c sends the output here)
// ---------------------------------------------------------------------------
// Output is taken a line at a time: color codes are dropped, and a line that
// is rewritten in place ("Counting...\r") keeps only its final text.

static bool   redir_open = false, redir_failed = false;
static char   FS_PSRAM redir_line[256];
static size_t redir_len;
static enum { RD_TEXT, RD_ESC, RD_CSI } redir_state;
static bool   redir_cr;

bool fs_redirect_begin(const char *name, bool append) {
    if (!need_fs()) return false;
    FRESULT r = f_open(&f_redir, name, FA_WRITE | (append ? FA_OPEN_APPEND : FA_CREATE_ALWAYS));
    if (r != FR_OK) { fail(append ? ">>" : ">", name, r); return false; }
    redir_open = true;
    redir_failed = false;
    redir_len = 0;
    redir_state = RD_TEXT;
    redir_cr = false;
    return true;
}

static void redir_flush(bool newline) {
    if (newline && redir_len < sizeof redir_line) redir_line[redir_len++] = '\n';
    UINT put;
    if (redir_len && !redir_failed) {
        if (f_write(&f_redir, redir_line, (UINT)redir_len, &put) != FR_OK || put < redir_len) redir_failed = true;
    }
    redir_len = 0;
}

void fs_redirect_write(const char *buf, int len) {
    // FatFs can't be entered twice: drop text printed from the other core, or
    // from inside a card read or write (an error message from sdcard.c)
    if (!redir_open || get_core_num() != 0 || fs_diskio_busy) return;
    for (int i = 0; i < len; i++) {
        char c = buf[i];
        if (redir_state == RD_ESC) { redir_state = (c == '[') ? RD_CSI : RD_TEXT; continue; }
        if (redir_state == RD_CSI) { if (c >= 0x40 && c <= 0x7E) redir_state = RD_TEXT; continue; }
        if (c == 0x1B) { redir_state = RD_ESC; continue; }
        if (c == '\r') { redir_cr = true; continue; }
        if (redir_cr) {                         // "\r" then more text: the line starts over
            redir_cr = false;
            if (c != '\n') redir_len = 0;
        }
        if (c == '\n') { redir_flush(true); continue; }
        if (c == '\b') { if (redir_len) redir_len--; continue; }
        if (redir_len >= sizeof redir_line - 1) redir_flush(false);
        redir_line[redir_len++] = c;
    }
}

void fs_redirect_end(void) {
    if (!redir_open) return;
    redir_flush(false);
    redir_open = false;
    FRESULT r = f_close(&f_redir);
    if (redir_failed || r != FR_OK)
        printf(ANSI_RED "Writing the output file failed (card full or removed?)" ANSI_RESET "\n");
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
    int argc;
    #define TOO_MANY() (argc < 0 ? (printf("Too many names on the line\n"), true) : false)

    if (word_is(line, "dir", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "swpbao");
        if (TOO_MANY()) return true;
        if (argc > 1) { printf("Usage: dir [PATH or FILES] [/s] [/w] [/b] [/p] [/a] [/o[-]KEY]   ('help files')\n"); return true; }
        cmd_dir(argc);
    } else if (word_is(line, "tree", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "fap");
        if (TOO_MANY()) return true;
        if (argc > 1) { printf("Usage: tree [FOLDER] [/f] [/a] [/p]   (/f shows files too)\n"); return true; }
        cmd_tree(argc);
    } else if (word_is(line, "where", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "ap");
        if (TOO_MANY()) return true;
        cmd_where(argc);
    } else if (word_is(line, "find", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "incsp");
        if (TOO_MANY()) return true;
        cmd_find(argc);
    } else if (word_is(line, "hexdump", &a) || word_is(line, "hd", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "p");
        if (TOO_MANY()) return true;
        cmd_hexdump(argc);
    } else if (word_is(line, "cd", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "");
        const char *path = argc >= 1 ? argv[0] : "/";
        FRESULT r = f_chdir(path);
        if (r != FR_OK) fail("cd", path, r);
        else if (f_getcwd(cwd, sizeof cwd) != FR_OK) strcpy(cwd, "/");
    } else if (strcmp(line, "pwd") == 0) {
        if (!need_fs()) return true;
        FRESULT r = f_getcwd(path_a, sizeof path_a);
        if (r != FR_OK) fail("pwd", NULL, r);
        else printf("%s\n", path_a);
    } else if (word_is(line, "type", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "p");
        if (argc != 1) { printf("Usage: type FILE [/p]   (/p pauses each page)\n"); return true; }
        cmd_type(argv[0]);
    } else if (word_is(line, "write", &a)) {
        if (need_fs()) cmd_write(a, false);
    } else if (word_is(line, "append", &a)) {
        if (need_fs()) cmd_write(a, true);
    } else if (word_is(line, "md", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "");
        if (argc != 1) { printf("Usage: md DIR\n"); return true; }
        FRESULT r = f_mkdir(argv[0]);
        if (r != FR_OK) fail("md", argv[0], r);
    } else if (word_is(line, "del", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "y");
        cmd_rm(argc);
    } else if (word_is(line, "ren", &a) || word_is(line, "move", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "");
        cmd_cp_mv(argc, true);
    } else if (word_is(line, "copy", &a)) {
        if (!need_fs()) return true;
        argc = parse_args(a, "y");
        cmd_cp_mv(argc, false);
    } else if (strcmp(line, "vol") == 0) {
        if (need_fs()) cmd_vol();
    } else if (word_is(line, "fsbench", &a)) {
        if (need_fs()) cmd_fsbench(a);
    } else {
        return false;
    }
    #undef TOO_MANY
    return true;
}
