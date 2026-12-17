// sched.c - scheduled tasks from \CONFIG\SCHEDULE.CFG (see sched.h)

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "batch.h"
#include "fs.h"
#include "rtc.h"
#include "sched.h"

#ifdef SCHED_HOST_TEST
#define SCHED_PSRAM
#define SCHED_READY()   true
#else
#include "psramctl.h"
#define SCHED_PSRAM     __uninitialized_psram("sched")  // internal RAM is scarce (and the stack small)
#define SCHED_READY()   psramctl_ready()
#endif

#define CMD_MAX     120

typedef struct {
    bool    every;              // every N minutes (else at a time of day)
    uint16_t minute;            // at: minutes after midnight; every: N
    uint8_t days;               // at: bit 0 = Sunday ... bit 6 = Saturday
    int     line;               // line number in the file (for 'sched del')
    int32_t last;               // at: the day it last ran; every: the slot it last ran in
    char    cmd[CMD_MAX];
} task_t;

static task_t SCHED_PSRAM tasks[SCHED_MAX];
static task_t SCHED_PSRAM old[SCHED_MAX];          // load(): what had already run
static int    ntasks;
static bool   loaded;                       // tasks[] matches the file below
static FSIZE_t f_size;
static WORD   f_date, f_time;
static bool   f_exists;
static absolute_time_t next_check, next_stat;
static FIL    SCHED_PSRAM file;
static FILINFO SCHED_PSRAM finfo;
static char   SCHED_PSRAM linebuf[160];

static const char *const day_names[7] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };

// ---------------------------------------------------------------------------
// Parsing a line
// ---------------------------------------------------------------------------

static const char *skip_spaces(const char *s) { while (*s == ' ' || *s == '\t') s++; return s; }

// "2:00am", "14:30", "7:05 pm" (am/pm may follow a space). Minutes after midnight, or -1.
static int parse_time(const char **sp) {
    const char *s = *sp;
    if (!isdigit((unsigned char)*s)) return -1;
    int h = 0, m = 0, n = 0;
    while (isdigit((unsigned char)*s) && n < 2) { h = h * 10 + (*s++ - '0'); n++; }
    if (*s++ != ':') return -1;
    if (!isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1])) return -1;
    m = (s[0] - '0') * 10 + (s[1] - '0');
    s += 2;
    const char *t = skip_spaces(s);
    if ((tolower((unsigned char)t[0]) == 'a' || tolower((unsigned char)t[0]) == 'p') &&
        tolower((unsigned char)t[1]) == 'm' && (t[2] == '\0' || t[2] == ' ' || t[2] == '\t')) {
        if (h < 1 || h > 12) return -1;
        bool pm = tolower((unsigned char)t[0]) == 'p';
        h = (h % 12) + (pm ? 12 : 0);
        s = t + 2;
    }
    if (h > 23 || m > 59 || (*s && *s != ' ' && *s != '\t')) return -1;
    *sp = s;
    return h * 60 + m;
}

static int day_index(const char *s, size_t n) {
    if (n < 3) return -1;
    for (int i = 0; i < 7; i++) if (strncasecmp(s, day_names[i], 3) == 0) return i;
    return -1;
}

// "daily", "weekdays", "weekends", "mon-fri,sun". Bit mask, or 0 if not days.
static uint8_t parse_days(const char **sp) {
    const char *s = *sp;
    size_t n = strcspn(s, " \t");
    uint8_t mask = 0;
    if (n == 5 && strncasecmp(s, "daily", 5) == 0) mask = 0x7F;
    else if (n == 8 && strncasecmp(s, "weekdays", 8) == 0) mask = 0x3E;
    else if (n == 8 && strncasecmp(s, "weekends", 8) == 0) mask = 0x41;
    else {
        const char *p = s, *end = s + n;
        while (p < end) {
            size_t k = strcspn(p, ",");
            if (p + k > end) k = (size_t)(end - p);
            const char *dash = memchr(p, '-', k);
            int a, b;
            if (dash) { a = day_index(p, (size_t)(dash - p)); b = day_index(dash + 1, (size_t)(p + k - dash - 1)); }
            else a = b = day_index(p, k);
            if (a < 0 || b < 0) return 0;
            for (int d = a; ; d = (d + 1) % 7) { mask |= (uint8_t)(1 << d); if (d == b) break; }
            p += k;
            if (p < end && *p == ',') p++;
        }
    }
    if (mask) *sp = s + n;
    return mask;
}

// One line of the file. True if it is a task (filled in); 'why' says what is
// wrong with a line that isn't a comment but isn't a task either.
static bool parse_line(const char *s, task_t *t, const char **why) {
    *why = NULL;
    s = skip_spaces(s);
    if (*s == '\0' || *s == '#' || (s[0] == ':' && s[1] == ':') ||
        (strncasecmp(s, "rem", 3) == 0 && (s[3] == '\0' || s[3] == ' '))) return false;
    memset(t, 0, sizeof *t);
    t->last = -1;
    if (strncasecmp(s, "every", 5) == 0 && (s[5] == ' ' || s[5] == '\t')) {
        s = skip_spaces(s + 5);
        char *end;
        long n = strtol(s, &end, 10);
        if (end == s || n < 1 || n > 1440) { *why = "every N: N must be 1 to 1440 minutes"; return false; }
        s = end;
        if (strncasecmp(skip_spaces(s), "min", 3) == 0) {             // "every 15 min(utes)" reads well too
            s = skip_spaces(s);
            s += strcspn(s, " \t");
        }
        t->every = true;
        t->minute = (uint16_t)n;
    } else {
        int m = parse_time(&s);
        if (m < 0) { *why = "a time (2:00am, 14:30) or 'every N' first"; return false; }
        s = skip_spaces(s);
        uint8_t days = parse_days(&s);
        if (!days) { *why = "then the days: daily, weekdays, weekends, or mon-fri,sun"; return false; }
        t->minute = (uint16_t)m;
        t->days = days;
    }
    s = skip_spaces(s);
    if (*s == '\0') { *why = "no command"; return false; }
    if (strlen(s) >= CMD_MAX) { *why = "the command is too long"; return false; }
    strcpy(t->cmd, s);
    size_t n = strlen(t->cmd);
    while (n && (t->cmd[n - 1] == ' ' || t->cmd[n - 1] == '\t')) t->cmd[--n] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// The file
// ---------------------------------------------------------------------------

static bool read_line(void) {
    int n = 0;
    bool any = false;
    for (;;) {
        char c;
        UINT got;
        if (f_read(&file, &c, 1, &got) != FR_OK || got == 0) break;
        any = true;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (n < (int)sizeof linebuf - 1) linebuf[n++] = c;
    }
    linebuf[n] = '\0';
    return any;
}

// Read the file again if it has changed (or the card has). 'loud' reports
// lines that aren't understood.
static void load(bool loud) {
    bool exists = fs_mounted() && f_stat(SCHED_FILE, &finfo) == FR_OK && !(finfo.fattrib & AM_DIR);
    if (loaded && exists == f_exists && (!exists || (finfo.fsize == f_size && finfo.fdate == f_date && finfo.ftime == f_time)))
        return;
    // Keep what has already run, so reading the file again doesn't run a task twice
    int nold = ntasks;
    memcpy(old, tasks, sizeof(task_t) * (size_t)ntasks);
    ntasks = 0;
    f_exists = exists;
    loaded = true;
    if (!exists) return;
    f_size = finfo.fsize; f_date = finfo.fdate; f_time = finfo.ftime;
    if (f_open(&file, SCHED_FILE, FA_READ) != FR_OK) return;
    int lineno = 0;
    while (read_line()) {
        lineno++;
        static task_t t;
        const char *why;
        if (!parse_line(linebuf, &t, &why)) {
            if (why && loud) printf(ANSI_YELLOW "%s line %d not used: %s" ANSI_RESET "\n", SCHED_SHOWN, lineno, why);
            continue;
        }
        if (ntasks == SCHED_MAX) {
            if (loud) printf(ANSI_YELLOW "%s: only the first %d tasks are used" ANSI_RESET "\n", SCHED_SHOWN, SCHED_MAX);
            break;
        }
        t.line = lineno;
        for (int i = 0; i < nold; i++)
            if (old[i].every == t.every && old[i].minute == t.minute && old[i].days == t.days && strcmp(old[i].cmd, t.cmd) == 0) {
                t.last = old[i].last;
                break;
            }
        tasks[ntasks++] = t;
    }
    f_close(&file);
}

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------

static int32_t day_number(const rtc_datetime_t *t) {        // days since 2000-01-01
    int y = t->year, m = t->month;
    if (m <= 2) { y--; m += 12; }
    return (int32_t)(365L * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + t->day) - 730426;
}

static void fmt_minute(char *out, size_t n, int m) {
    int h = m / 60;
    snprintf(out, n, "%d:%02d %s", h % 12 ? h % 12 : 12, m % 60, h < 12 ? "AM" : "PM");
}

static void fmt_days(char *out, size_t n, uint8_t d) {
    if (d == 0x7F) { snprintf(out, n, "daily"); return; }
    if (d == 0x3E) { snprintf(out, n, "weekdays"); return; }
    if (d == 0x41) { snprintf(out, n, "weekends"); return; }
    out[0] = '\0';
    for (int i = 0; i < 7; ) {                              // Monday first; runs of 3+ days as mon-fri
        if (!(d & (1 << ((i + 1) % 7)))) { i++; continue; }
        int j = i;
        while (j + 1 < 7 && (d & (1 << ((j + 2) % 7)))) j++;
        size_t l = strlen(out);
        if (j - i >= 2) snprintf(out + l, n - l, "%s%s-%s", l ? "," : "", day_names[(i + 1) % 7], day_names[(j + 1) % 7]);
        else for (int k = i; k <= j; k++) { l = strlen(out); snprintf(out + l, n - l, "%s%s", l ? "," : "", day_names[(k + 1) % 7]); }
        i = j + 1;
    }
}

static void run_task(const task_t *t, const char *why) {
    printf(ANSI_BBLUE "%s: %s" ANSI_RESET "\n", why, t->cmd);
    if (!batch_try_run(t->cmd)) console_run_line(t->cmd);
}

void sched_poll(void) {
    if (!time_reached(next_check) || !SCHED_READY()) return;
    next_check = make_timeout_time_ms(1000);
    if (time_reached(next_stat) || !loaded) {           // has the file changed?
        next_stat = make_timeout_time_ms(30000);
        load(false);
    }
    if (ntasks == 0 || !rtc_present() || rtc_lost_power()) return;
    rtc_datetime_t now;
    if (!rtc_get(&now)) return;
    int32_t today = day_number(&now);
    int minute = now.hour * 60 + now.minute;
    int wd = rtc_weekday(&now);
    for (int i = 0; i < ntasks; i++) {
        task_t *t = &tasks[i];
        char label[32];
        if (t->every) {
            int slot_start = minute - minute % t->minute;
            int32_t slot = today * (1440 / t->minute + 1) + minute / t->minute;
            if (slot == t->last || minute - slot_start > SCHED_LATE_MIN) continue;
            t->last = slot;
            snprintf(label, sizeof label, "Scheduled (every %u min)", t->minute);
        } else {
            if (!(t->days & (1 << wd)) || t->last == today) continue;
            if (minute < t->minute || minute - t->minute > SCHED_LATE_MIN) continue;
            t->last = today;
            char tm[12];
            fmt_minute(tm, sizeof tm, t->minute);
            snprintf(label, sizeof label, "Scheduled (%s)", tm);
        }
        run_task(t, label);
        return;                                         // one a turn: the console gets a look in between
    }
}

// ---------------------------------------------------------------------------
// Command
// ---------------------------------------------------------------------------

// When task t runs next, from 'now' (minutes after midnight, weekday)
static void fmt_next(char *out, size_t n, const task_t *t, int minute, int wd) {
    char tm[12];
    if (t->every) {
        int next = (minute / t->minute + 1) * t->minute;
        if (next >= 1440) { fmt_minute(tm, sizeof tm, 0); snprintf(out, n, "tomorrow %s", tm); }
        else { fmt_minute(tm, sizeof tm, next); snprintf(out, n, "%s", tm); }
        return;
    }
    fmt_minute(tm, sizeof tm, t->minute);
    for (int k = 0; k < 8; k++) {
        int d = (wd + k) % 7;
        if (!(t->days & (1 << d))) continue;
        if (k == 0 && t->minute <= minute) continue;
        if (k == 0) snprintf(out, n, "today %s", tm);
        else if (k == 1) snprintf(out, n, "tomorrow %s", tm);
        else snprintf(out, n, "%s %s", day_names[d], tm);
        return;
    }
    snprintf(out, n, "-");
}

static void list(void) {
    load(true);
    if (!fs_mounted()) { printf("No SD card: the schedule lives in \\CONFIG\\SCHEDULE.CFG on it\n"); return; }
    if (!f_exists || ntasks == 0) {
        printf("No scheduled tasks%s.\nAdd one with, e.g.:  sched add 2:00am daily ntp\n",
               f_exists ? "" : " (no \\CONFIG\\SCHEDULE.CFG)");
        return;
    }
    rtc_datetime_t now;
    bool clock = rtc_present() && rtc_get(&now) && !rtc_lost_power();
    int minute = clock ? now.hour * 60 + now.minute : 0, wd = clock ? rtc_weekday(&now) : 0;
    printf("Scheduled tasks (\\CONFIG\\SCHEDULE.CFG)%s\n", clock ? "" : ANSI_YELLOW ": the clock isn't set, so none run" ANSI_RESET);
    printf("  #  When                   Next              Command\n");
    for (int i = 0; i < ntasks; i++) {
        const task_t *t = &tasks[i];
        char when[32], next[24], d[32], tm[12];
        if (t->every) snprintf(when, sizeof when, "every %u min", t->minute);
        else { fmt_minute(tm, sizeof tm, t->minute); fmt_days(d, sizeof d, t->days); snprintf(when, sizeof when, "%s %s", tm, d); }
        if (clock) fmt_next(next, sizeof next, t, minute, wd); else snprintf(next, sizeof next, "-");
        printf(" %2d  %-22.22s %-17.17s %.29s%s\n", i + 1, when, next, t->cmd, strlen(t->cmd) > 29 ? "..." : "");
    }
}

// Rewrite the file without line 'skip' (1-based), or with 'add' on the end
static FRESULT rewrite(int skip, const char *add) {
    static const char *const tmp = CONFIG_DIR "/SCHEDULE.$$$";
    static FIL SCHED_PSRAM out;
    FRESULT r = f_mkdir(CONFIG_DIR);                    // the first task: make the folder
    if (r != FR_OK && r != FR_EXIST) return r;
    r = f_open(&out, tmp, FA_WRITE | FA_CREATE_ALWAYS);
    if (r != FR_OK) return r;
    UINT w;
    if (f_open(&file, SCHED_FILE, FA_READ) == FR_OK) {
        int lineno = 0;
        while (read_line()) {
            if (++lineno == skip) continue;
            f_write(&out, linebuf, (UINT)strlen(linebuf), &w);
            f_write(&out, "\r\n", 2, &w);
        }
        f_close(&file);
    } else if (add) {
        static const char head[] = "# Scheduled tasks: TIME DAYS COMMAND, or every N COMMAND ('sched ?')\r\n";
        f_write(&out, head, sizeof head - 1, &w);
    }
    if (add) { f_write(&out, add, (UINT)strlen(add), &w); f_write(&out, "\r\n", 2, &w); }
    r = f_close(&out);
    if (r != FR_OK) { f_unlink(tmp); return r; }
    f_unlink(SCHED_FILE);
    r = f_rename(tmp, SCHED_FILE);
    loaded = false;
    return r;
}

// ---------------------------------------------------------------------------
// For Settings: the tasks whose command starts with a word (like "backup")
// ---------------------------------------------------------------------------

static bool cmd_is(const char *cmd, const char *word) {
    size_t n = strlen(word);
    return strncasecmp(cmd, word, n) == 0 && (cmd[n] == '\0' || cmd[n] == ' ');
}

bool sched_find(const char *word, char *out, size_t n) {
    if (!SCHED_READY() || !fs_mounted()) return false;
    load(false);
    for (int i = 0; i < ntasks; i++) {
        if (!cmd_is(tasks[i].cmd, word)) continue;
        char when[24], days[40];
        if (tasks[i].every) snprintf(out, n, "Every %u min: %s", tasks[i].minute, tasks[i].cmd);
        else {
            fmt_minute(when, sizeof when, tasks[i].minute);
            fmt_days(days, sizeof days, tasks[i].days);
            snprintf(out, n, "%s %s: %s", when, days, tasks[i].cmd);
        }
        return true;
    }
    return false;
}

const char *sched_add(const char *spec) {
    static task_t t;
    const char *why;
    if (!SCHED_READY()) return "scheduled tasks need PSRAM";
    if (!fs_mounted()) return "there's no SD card";
    if (!parse_line(spec, &t, &why)) return why ? why : "not a task";
    load(false);
    if (ntasks >= SCHED_MAX) return "the schedule is full";
    return rewrite(-1, spec) == FR_OK ? NULL : "writing " SCHED_SHOWN " failed";
}

const char *sched_remove(const char *word) {
    if (!SCHED_READY() || !fs_mounted()) return "there's no SD card";
    for (int guard = 0; guard < SCHED_MAX; guard++) {
        load(false);
        int i = 0;
        while (i < ntasks && !cmd_is(tasks[i].cmd, word)) i++;
        if (i == ntasks) return NULL;
        if (rewrite(tasks[i].line, NULL) != FR_OK) return "writing " SCHED_SHOWN " failed";
    }
    return NULL;
}

static int task_number(const char *s) {
    char *end;
    long n = strtol(skip_spaces(s), &end, 10);
    load(true);
    if (end == s || n < 1 || n > ntasks || *skip_spaces(end)) {
        printf("No task %s (see 'sched' for the numbers)\n", skip_spaces(s));
        return -1;
    }
    return (int)n - 1;
}

static void usage(void) {
    printf("Usage: sched                        the tasks and when each runs next\n");
    printf("       sched add TIME DAYS COMMAND  e.g. sched add 2:00am daily ntp\n");
    printf("       sched add every N COMMAND    every N minutes from midnight\n");
    printf("       sched del N / sched run N    remove task N / run it now\n");
    printf("DAYS: daily, weekdays, weekends, or a list like mon-fri,sun.\n");
    printf("Tasks are kept in \\CONFIG\\SCHEDULE.CFG ('edit' can change it too).\n");
}

bool sched_handle(const char *line) {
    if (strncmp(line, "sched", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;
    const char *a = skip_spaces(line + 5);
    if (*a == '\0' && SCHED_READY()) { list(); return true; }
    if (strcmp(a, "?") == 0 || strcmp(a, "help") == 0) { usage(); return true; }
    if (!SCHED_READY()) { printf(ANSI_RED "Scheduled tasks need PSRAM, which wasn't found" ANSI_RESET "\n"); return true; }
    if (!fs_mounted()) { printf(ANSI_RED "No SD card" ANSI_RESET ": the schedule is kept in \\CONFIG\\SCHEDULE.CFG on it\n"); return true; }

    if (strncmp(a, "add ", 4) == 0) {
        static task_t t;
        const char *why;
        const char *spec = skip_spaces(a + 4);
        if (!parse_line(spec, &t, &why)) { printf("Not a task: %s\n", why ? why : "nothing given"); return true; }
        load(true);
        if (ntasks >= SCHED_MAX) { printf("Already %d tasks: remove one first\n", SCHED_MAX); return true; }
        FRESULT r = rewrite(-1, spec);
        if (r != FR_OK) { printf(ANSI_RED "Writing %s failed (%d)" ANSI_RESET "\n", SCHED_SHOWN, (int)r); return true; }
        list();
    } else if (strncmp(a, "del ", 4) == 0) {
        int i = task_number(a + 4);
        if (i < 0) return true;
        FRESULT r = rewrite(tasks[i].line, NULL);
        if (r != FR_OK) { printf(ANSI_RED "Writing %s failed (%d)" ANSI_RESET "\n", SCHED_SHOWN, (int)r); return true; }
        list();
    } else if (strncmp(a, "run ", 4) == 0) {
        int i = task_number(a + 4);
        if (i < 0) return true;
        static task_t t;
        t = tasks[i];
        printf("Task %d: %s\n", i + 1, t.cmd);
        if (!batch_try_run(t.cmd)) console_run_line(t.cmd);
    } else {
        usage();
    }
    return true;
}
