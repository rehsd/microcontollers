// Security log: see seclog.h

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "fs.h"
#include "rtc.h"
#include "console.h"
#include "seclog.h"

#ifdef SHRED_HOST
#define LOG_PSRAM
#else
#include "psramctl.h"
#define LOG_PSRAM   __uninitialized_psram("seclog")     // internal RAM is scarce
#endif

#define QUEUE_LEN   32
#define LINE_LEN    160
#define ROTATE_AT   SECLOG_MAX_BYTES
#define WARN_AT     (ROTATE_AT - ROTATE_AT / 10)        // the "nearly full" warning

static char LOG_PSRAM queue[QUEUE_LEN][LINE_LEN];
static int  q_head, q_count, lost, failures;
static FIL  LOG_PSRAM file;                     // off core 0's 4 KB stack
static bool warned;                             // "nearly full" said (once before each wrap)
static char rotated[LINE_LEN];                  // the log line about a wrap, written first in the new log

// "2026-12-15 20:05:31", or the time since start-up if the clock isn't set
static void stamp(char *out, size_t n) {
    rtc_datetime_t t;
    if (rtc_present() && !rtc_lost_power() && rtc_get(&t)) {
        snprintf(out, n, "%04u-%02u-%02u %02u:%02u:%02u", t.year, t.month, t.day, t.hour, t.minute, t.second);
    } else {
        uint32_t s = (uint32_t)(time_us_64() / 1000000);
        snprintf(out, n, "(up %4lu:%02lu:%02lu)", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    }
}

void seclog(const char *kind, const char *fmt, ...) {
    if (strcmp(kind, SEC_FAIL) == 0) failures++;
    if (q_count == QUEUE_LEN) {                 // full (no SD card for a while): drop the oldest
        q_head = (q_head + 1) % QUEUE_LEN;
        q_count--;
        lost++;
    }
    char *line = queue[(q_head + q_count) % QUEUE_LEN];
    char when[24];
    stamp(when, sizeof when);
    int n = snprintf(line, LINE_LEN, "%-19s  %-8s ", when, kind);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, LINE_LEN - (size_t)n, fmt, ap);
    va_end(ap);
    // one line: no colors, no line breaks
    char *o = line;
    for (const char *p = line; *p; p++) {
        if (*p == '\x1b') { while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) p++; if (!*p) break; continue; }
        *o++ = (*p == '\n' || *p == '\r') ? ' ' : *p;
    }
    while (o > line && o[-1] == ' ') o--;
    *o = '\0';
    q_count++;
}

int seclog_failures(void) { return failures; }

// The date and time on a log file's first line ("2026-12-15 20:05:31"), or "" if none
static void first_stamp(const char *path, char *out, size_t n) {
    out[0] = '\0';
    if (f_open(&file, path, FA_READ) != FR_OK) return;
    char line[20];
    UINT got = 0;
    f_read(&file, line, sizeof line - 1, &got);
    f_close(&file);
    line[got] = '\0';
    if (got >= 19 && line[4] == '-' && line[7] == '-') snprintf(out, n, "%.19s", line);
}

// Full: the log becomes security.old (the one before that is deleted), and
// the consoles are told
static void rotate(void) {
    static FILINFO LOG_PSRAM old;
    bool had_old = f_stat(SECLOG_OLD, &old) == FR_OK;
    char from[24], to[24], when[24];
    first_stamp(SECLOG_OLD, from, sizeof from);
    first_stamp(SECLOG_FILE, to, sizeof to);
    f_unlink(SECLOG_OLD);
    f_rename(SECLOG_FILE, SECLOG_OLD);
    stamp(when, sizeof when);
    if (had_old) {
        console_notify(ANSI_YELLOW "Security log full (%d KB): its oldest entries were deleted%s%s%s%s.\n"
                       "The %d KB before now are in \\Reports\\security.old." ANSI_RESET "\n",
                       ROTATE_AT / 1024, from[0] ? ", from " : "", from, to[0] ? " to " : "", to, ROTATE_AT / 1024);
        snprintf(rotated, sizeof rotated, "%-19s  %-8s log full: entries%s%s%s%s deleted; the %d KB before this are in security.old",
                 when, "NOTE", from[0] ? " from " : "", from, to[0] ? " to " : "", to, ROTATE_AT / 1024);
    } else {
        console_notify(ANSI_YELLOW "Security log full (%d KB): moved to \\Reports\\security.old and a new one started.\n"
                       "Next time it fills, its oldest entries will be deleted." ANSI_RESET "\n", ROTATE_AT / 1024);
        snprintf(rotated, sizeof rotated, "%-19s  %-8s log full: the %d KB before this are in security.old",
                 when, "NOTE", ROTATE_AT / 1024);
    }
    warned = false;
}

bool seclog_status(long *bytes, long *old_bytes, char *oldest, int n) {
    static FILINFO LOG_PSRAM fi;
    *bytes = *old_bytes = 0;
    oldest[0] = '\0';
    if (!fs_mounted()) return false;
    if (f_stat(SECLOG_FILE, &fi) == FR_OK) *bytes = (long)fi.fsize;
    if (f_stat(SECLOG_OLD, &fi) == FR_OK) *old_bytes = (long)fi.fsize;
    first_stamp(*old_bytes ? SECLOG_OLD : SECLOG_FILE, oldest, (size_t)n);
    return true;
}

bool seclog_flush(void) {
    if (q_count == 0 && lost == 0) return true;
    if (!fs_mounted()) return false;
    f_mkdir(SECLOG_DIR);
    static FILINFO LOG_PSRAM fi;                // off core 0's 4 KB stack
    if (f_stat(SECLOG_FILE, &fi) == FR_OK) {
        if (fi.fsize >= ROTATE_AT) rotate();
        else if (fi.fsize >= WARN_AT && !warned && f_stat(SECLOG_OLD, &fi) == FR_OK) {
            warned = true;                      // the next wrap will delete entries: say so once
            console_notify(ANSI_YELLOW "Security log nearly full: soon its oldest entries will be deleted.\n"
                           "Copy \\Reports\\security.old off the card if you want to keep them." ANSI_RESET "\n");
        }
    }
    if (f_open(&file, SECLOG_FILE, FA_WRITE | FA_OPEN_APPEND) != FR_OK) return false;
    UINT put;
    bool ok = true;
    if (rotated[0]) {
        ok = f_write(&file, rotated, (UINT)strlen(rotated), &put) == FR_OK && f_write(&file, "\r\n", 2, &put) == FR_OK;
        if (ok) rotated[0] = '\0';
    }
    if (lost) {
        char note[LINE_LEN], when[24];
        stamp(when, sizeof when);
        int n = snprintf(note, sizeof note, "%-19s  %-8s %d events lost (the queue filled while the SD card was out)\r\n", when, "NOTE", lost);
        ok = f_write(&file, note, (UINT)n, &put) == FR_OK;
        if (ok) lost = 0;
    }
    while (ok && q_count) {
        const char *line = queue[q_head];
        ok = f_write(&file, line, (UINT)strlen(line), &put) == FR_OK && f_write(&file, "\r\n", 2, &put) == FR_OK;
        if (!ok) break;
        q_head = (q_head + 1) % QUEUE_LEN;
        q_count--;
    }
    f_close(&file);
    return ok;
}

void seclog_task(void) {
    static absolute_time_t next;
    if (q_count == 0 && lost == 0) return;
    if (!time_reached(next)) return;
    if (!seclog_flush()) next = make_timeout_time_ms(2000);     // no card: try again in a while
}
