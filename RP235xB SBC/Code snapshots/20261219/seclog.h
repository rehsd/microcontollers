#ifndef SECLOG_H
#define SECLOG_H

// Security log: sign-ins, wrong passwords, locks, and changes to security
// settings, one line each, in \Reports\security.log on the SD card:
//
//   2026-12-15 20:05:31  FAIL     Web: 192.168.55.20 gave a wrong password (1 of 5)
//
// Events are queued in PSRAM and written between commands (main.c), since
// the file system can't be used from the middle of another file operation.
// Without an SD card they wait in the queue (the oldest are dropped if it
// fills, and the log says how many). At 256 KB the log becomes security.old
// and a new one starts, so the two never take more than 512 KB of the card.
// From the second time on that deletes the oldest entries (the old
// security.old): the consoles are told each time, and warned once before
// each of those, when the log is within 10% of it.
//
// The SD card can be edited on a PC (or through the web file manager), so the
// log shows what happened; it can't prove that nothing did.
//
// Console: 'security log [N]' shows the last N lines (security.c).
// Core 0.

#include <stdbool.h>

#define SECLOG_DIR          "/Reports"
#define SECLOG_FILE         SECLOG_DIR "/security.log"
#define SECLOG_OLD          SECLOG_DIR "/security.old"
#ifndef SECLOG_MAX_BYTES
#define SECLOG_MAX_BYTES    (256 * 1024)    // per file: the log never takes more than twice this
#endif

// Event kinds (the second column)
#define SEC_START   "START"         // shred OS started
#define SEC_SIGNIN  "SIGN-IN"       // a password was accepted
#define SEC_FAIL    "FAIL"          // a password was refused, or checks paused
#define SEC_LOCK    "LOCK"          // a console locked
#define SEC_CHANGE  "CHANGE"        // a security setting changed (service on/off, password, login, certificate)
#define SEC_REPORT  "REPORT"        // 'security report' ran
#define SEC_FILE    "FILE"          // a file changed over the network (SFTP)
#define SEC_FIRMWARE "FIRMWARE"     // a firmware update or rollback was asked for (fwupdate.c, httpd.c)

// Queue an event (like printf; no newline needed). Safe anywhere on core 0.
void seclog(const char *kind, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

// Between commands (main.c): write what is queued
void seclog_task(void);

// Write what is queued now (from a command: 'security log'). False if no SD card.
bool seclog_flush(void);

// Wrong passwords since start-up, for 'security report'
int seclog_failures(void);

// The log's size, security.old's size, and the date of the oldest entry kept
// ("" if unknown), for 'security report'. False without an SD card.
bool seclog_status(long *bytes, long *old_bytes, char *oldest, int n);

#endif // SECLOG_H
