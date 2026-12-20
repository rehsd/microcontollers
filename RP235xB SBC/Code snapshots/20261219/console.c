#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "pico/stdio_usb.h"
#include "pico/stdio/driver.h"
#ifndef SHRED_HOST
#include "tusb.h"
#endif
#include "login.h"
#include "pwstore.h"
#include "seclog.h"
#include "console.h"
#include "gui.h"
#include "remote.h"
#include "fs.h"
#include "vterm.h"
#include "psramctl.h"
#include "cpuload.h"

#define CON_PSRAM   __uninitialized_psram("console")    // internal RAM is scarce

#define RX_QUEUE_LEN 512                // room for text pasted into the editor
#define LINE_MAX     128
#define HISTORY_LEN  8

// One console session per terminal. Each has its own input queue, line
// editor, history and output: the serial session talks to Tera Term over USB;
// the local session takes the USB keyboard and prints on the HDMI console.
typedef struct {
    queue_t         rx;
    volatile bool   ready;
    char            line[LINE_MAX];
    size_t          len;
    size_t          cur;            // the cursor: where the next key goes (0..len)
    bool            overwrite;      // Insert key: typing replaces instead of inserting
    char          (*history)[LINE_MAX];     // HISTORY_LEN lines, in PSRAM (history_store); without
                                            // PSRAM nothing is remembered
    int             hist_count;     // entries stored (up to HISTORY_LEN)
    int             hist_head;      // slot the next entry goes into
    int             hist_pos;       // -1 = new line; 0 = newest, 1 = one older, ...
    enum { ESC_NONE, ESC_START, ESC_CSI } esc;  // keys sent as ESC [ ... (arrows, Home, Delete...)
    uint8_t         esc_p[2];       // its numbers: ESC [ 3 ~ (Delete), ESC [ 1 ; 5 D (Ctrl+Left)
    uint8_t         esc_n;
    stdio_driver_t *out;            // where this session's output goes (NULL = everywhere)
    bool            gone;           // its terminal went away (telnet closed) while its command runs
    uint8_t         gone_step;
    bool            locked;         // waiting for the console password (login.c): its output is off
    char            pw[PWSTORE_PASSWORD_MAX + 1];   // the password being typed
    uint8_t         pwlen;
    uint64_t        last_key;       // for the idle lock
} session_t;

static session_t sessions[CONSOLE_SESSIONS];
// Only entries counted by hist_count are read, so this needs no clearing
static char CON_PSRAM history_store[CONSOLE_SESSIONS][HISTORY_LEN][LINE_MAX];

// Prompt: "/folder> " (the SD card's current folder, from main.c's source) or "> "
static console_prompt_fn prompt_source = NULL;
static bool prompt_shown[CONSOLE_SESSIONS];     // a prompt is the last thing on that screen
static volatile bool need_reprompt = false;     // a message erased the prompts: show them again
static session_t *current = NULL;   // session whose input is being handled (its command, if any)
static console_line_handler_t line_handler = NULL;

static bool redirecting = false;     // 'command > file' is running
static void redir_out_chars(const char *buf, int len) { fs_redirect_write(buf, len); }
static stdio_driver_t redir_driver = { .out_chars = redir_out_chars };

// Point stdio at a session's output (NULL = all outputs)
static void route_output(stdio_driver_t *drv) {
    fflush(stdout);
    stdio_filter_driver(drv);
}

// ---------------------------------------------------------------------------
// Prompt
// ---------------------------------------------------------------------------

#define PROMPT_PATH_MAX 28                      // longer folder paths show their end

static void print_prompt(session_t *s) {
    if (s->locked) return;                                // it has the password prompt instead
    const char *path = prompt_source ? prompt_source() : NULL;
    if (path && path[0]) {
        size_t n = strlen(path);
        if (n > PROMPT_PATH_MAX) printf(ANSI_CYAN "...%s" ANSI_RESET "> ", path + n - (PROMPT_PATH_MAX - 3));
        else                     printf(ANSI_CYAN "%s" ANSI_RESET "> ", path);
    } else {
        printf("> ");
    }
    if (s->len) {                                         // what had been typed, if anything
        printf("%.*s", (int)s->len, s->line);
        for (size_t i = s->cur; i < s->len; i++) putchar('\b');
    }
    prompt_shown[s - sessions] = true;
}

// Messages that print by themselves (card inserted, song finished, keyboard
// connected...) go to every output with no session selected. This driver is
// first in stdio's list, so it sees each one before the real outputs do: it
// erases the prompt lines first, and console_poll() puts them back after.
static void watcher_out_chars(const char *buf, int len) {
    (void)buf; (void)len;
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        if (!prompt_shown[i] || !sessions[i].out) continue;
        sessions[i].out->out_chars("\r\x1b[K", 4);       // straight to that output
        prompt_shown[i] = false;
        need_reprompt = true;
    }
}

static stdio_driver_t watcher = { .out_chars = watcher_out_chars };

// Put the watcher at the front of stdio's driver list
static void watcher_first(void) {
    stdio_driver_t *outs[CONSOLE_SESSIONS];
    int n = 0;
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        if (sessions[i].out) {
            outs[n++] = sessions[i].out;
            stdio_set_driver_enabled(sessions[i].out, false);
        }
    }
    stdio_set_driver_enabled(&watcher, false);
    stdio_set_driver_enabled(&watcher, true);
    for (int i = 0; i < n; i++) {
        bool locked = false;                                // a locked console's output stays off
        for (int k = 0; k < CONSOLE_SESSIONS; k++) if (sessions[k].out == outs[i] && sessions[k].locked) locked = true;
        if (!locked) stdio_set_driver_enabled(outs[i], true);
    }
}

void console_set_prompt_source(console_prompt_fn fn) { prompt_source = fn; }

// ---------------------------------------------------------------------------
// Raw mode, for full-screen programs (the text editor): keys one at a time,
// output straight to this session's terminal, and messages that would print
// by themselves held back meanwhile (shown when raw mode ends)
// ---------------------------------------------------------------------------

#define HELD_MAX 1024
static char  held[HELD_MAX];
static int   held_len;
static bool  held_lost;
static int gone_key(session_t *s);
static void check_serial_terminal(void);
static void (*idle_hook)(void) = NULL;
static void (*input_poll)(void) = NULL;

static void hold_out_chars(const char *buf, int len) {
    for (int i = 0; i < len; i++) {
        if (held_len < HELD_MAX - 1) held[held_len++] = buf[i];
        else held_lost = true;
    }
}
static stdio_driver_t hold_driver = { .out_chars = hold_out_chars };

void console_set_idle_hook(void (*fn)(void)) { idle_hook = fn; }
void console_set_input_poll(void (*fn)(void)) { input_poll = fn; }

static bool raw_active = false;

// ---------------------------------------------------------------------------
// Capture: what a command prints, into a buffer (for shredx's Settings, which
// runs 'telnet on' and the like and shows the answer in its window)
// ---------------------------------------------------------------------------

static char  *cap_buf;
static size_t cap_size, cap_len;
static bool   capturing;
static int    cap_esc;                  // inside an ANSI escape sequence: 1 after ESC, 2 in [...]

static void cap_out_chars(const char *buf, int len) {
    for (int i = 0; i < len; i++) {
        char c = buf[i];
        if (cap_esc == 1) { cap_esc = c == '[' ? 2 : 0; continue; }
        if (cap_esc == 2) { if ((c >= '@' && c <= '~')) cap_esc = 0; continue; }
        if (c == 0x1B) { cap_esc = 1; continue; }
        if (c == '\r') continue;
        if (cap_len + 1 < cap_size) cap_buf[cap_len++] = c;
    }
    if (cap_size) cap_buf[cap_len] = '\0';
}
static stdio_driver_t cap_driver = { .out_chars = cap_out_chars };

void console_capture_begin(char *buf, size_t size) {
    if (capturing || !buf || size == 0) return;
    fflush(stdout);
    cap_buf = buf;
    cap_size = size;
    cap_len = 0;
    cap_esc = 0;
    buf[0] = '\0';
    capturing = true;
    stdio_set_driver_enabled(&cap_driver, true);
    stdio_filter_driver(&cap_driver);
}

size_t console_capture_end(void) {
    if (!capturing) return 0;
    fflush(stdout);
    capturing = false;
    stdio_set_driver_enabled(&cap_driver, false);
    stdio_filter_driver(raw_active ? &hold_driver : redirecting ? &redir_driver : (current ? current->out : NULL));
    return cap_len;
}

bool console_raw_begin(void) {
    if (!current || !current->out) return false;
    raw_active = true;
    fflush(stdout);
    held_len = 0;
    held_lost = false;
    stdio_set_driver_enabled(&hold_driver, true);
    stdio_filter_driver(&hold_driver);          // everything printed now is held back
    return true;
}

void console_raw_write(const char *buf, int len) {
    if (current && current->out && len > 0) current->out->out_chars(buf, len);
}

// Next byte typed in this session, waiting up to timeout_ms (-1 = forever);
// -1 if none. Background work (music, card detection...) keeps running.
int console_raw_getc(int timeout_ms) {
    if (!current) return -1;
    check_serial_terminal();
    if (current->gone) return gone_key(current);
    absolute_time_t end = timeout_ms < 0 ? at_the_end_of_time : make_timeout_time_ms((uint32_t)timeout_ms);
    uint32_t next_idle = 0;
    for (;;) {
        uint8_t ch;
        check_serial_terminal();
        if (current->gone) return gone_key(current);
        if (queue_try_remove(&current->rx, &ch)) return ch;
        if (time_reached(end)) return -1;
        uint32_t now = time_us_32();
        if (idle_hook && (int32_t)(now - next_idle) >= 0) {
            idle_hook();
            next_idle = now + 5000;
        }
        cpuload_sleep_us(200);          // waiting for a key is idle time
    }
}

bool console_raw_pending(void) { return current && !queue_is_empty(&current->rx); }

int console_raw_session(void) { return current ? (int)(current - sessions) : -1; }

void console_raw_end(void) {
    raw_active = false;
    stdio_set_driver_enabled(&hold_driver, false);
    if (held_len > 0) {                         // what arrived meanwhile, to every console as usual
        stdio_filter_driver(NULL);
        held[held_len] = '\0';
        printf("%s", held);
        if (held_lost) printf("(more messages were lost)\n");
        fflush(stdout);
        held_len = 0;
    }
    stdio_filter_driver(redirecting ? &redir_driver : (current ? current->out : NULL));
}

// Show a prompt on every console (end of start-up)
void console_prompt_all(void) {
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->ready || !s->out) continue;
        route_output(s->out);
        print_prompt(s);
        route_output(NULL);
    }
    need_reprompt = false;
}

// Runs in interrupt context: keep it short, no printf.
// Reads straight from the USB serial driver: getchar() only reads from the
// output stdio is currently filtered to, so while the HDMI session runs a
// command (or the editor holds output back) it would read nothing.
static void usb_rx_callback(void *param) {
    (void)param;
    char buf[32];
    int n;
    while ((n = stdio_usb.in_chars(buf, sizeof buf)) > 0) {
        for (int i = 0; i < n; i++) {
            uint8_t ch = (uint8_t)buf[i];
            queue_try_add(&sessions[CONSOLE_SERIAL].rx, &ch);   // drops the byte if the queue is full
        }
    }
}

static void history_add(session_t *s, const char *line) {
    if (line[0] == '\0') return;                            // skip empty lines
    if (!psramctl_ready()) return;                          // nowhere to keep it
    s->history = history_store[s - sessions];
    int newest = (s->hist_head + HISTORY_LEN - 1) % HISTORY_LEN;
    if (s->hist_count > 0 && strcmp(s->history[newest], line) == 0) return;   // skip repeats
    strncpy(s->history[s->hist_head], line, LINE_MAX - 1);
    s->history[s->hist_head][LINE_MAX - 1] = '\0';
    s->hist_head = (s->hist_head + 1) % HISTORY_LEN;
    if (s->hist_count < HISTORY_LEN) s->hist_count++;
}

// ---------------------------------------------------------------------------
// Line editing. Only plain characters and backspaces move the terminal's
// cursor, so it works on every console (HDMI, Tera Term, telnet, the web
// page) without knowing the screen's width.
// ---------------------------------------------------------------------------

// Move the cursor to 'to' (0..len)
static void cursor_to(session_t *s, size_t to) {
    while (s->cur > to) { putchar('\b'); s->cur--; }
    while (s->cur < to) putchar(s->line[s->cur++]);         // moving right: write over what's there
}

// The line from the cursor on changed: show it again, blank 'gone' characters
// after its end (it got shorter), and put the cursor back
static void redraw_tail(session_t *s, size_t gone) {
    printf("%.*s", (int)(s->len - s->cur), s->line + s->cur);
    for (size_t i = 0; i < gone; i++) putchar(' ');
    for (size_t i = s->cur; i < s->len + gone; i++) putchar('\b');
}

static void insert_char(session_t *s, char ch) {
    if (s->overwrite && s->cur < s->len) {
        s->line[s->cur++] = ch;
        putchar(ch);
        return;
    }
    if (s->len >= LINE_MAX - 1) return;
    memmove(s->line + s->cur + 1, s->line + s->cur, s->len - s->cur);
    s->line[s->cur] = ch;
    s->len++;
    putchar(ch);
    s->cur++;
    if (s->cur < s->len) redraw_tail(s, 0);
}

// Remove n characters starting at the cursor
static void delete_chars(session_t *s, size_t n) {
    if (n > s->len - s->cur) n = s->len - s->cur;
    if (n == 0) return;
    memmove(s->line + s->cur, s->line + s->cur + n, s->len - s->cur - n);
    s->len -= n;
    redraw_tail(s, n);
}

static bool is_word(char c) { return c != ' '; }

// Ctrl+Left / Ctrl+Right: to the start of the word before / after (words are
// what's between spaces, as the Windows command prompt does it)
static size_t word_left(const session_t *s) {
    size_t i = s->cur;
    while (i > 0 && !is_word(s->line[i - 1])) i--;
    while (i > 0 && is_word(s->line[i - 1])) i--;
    return i;
}

static size_t word_right(const session_t *s) {
    size_t i = s->cur;
    while (i < s->len && is_word(s->line[i])) i++;
    while (i < s->len && !is_word(s->line[i])) i++;
    return i;
}

// Erase what's been typed and show 'text' as the current line instead
static void replace_line(session_t *s, const char *text) {
    cursor_to(s, s->len);
    while (s->len > 0) {
        printf("\b \b");
        s->len--;
    }
    strncpy(s->line, text, LINE_MAX - 1);
    s->line[LINE_MAX - 1] = '\0';
    s->len = s->cur = strlen(s->line);
    printf("%s", s->line);
}

static const char *history_entry(session_t *s, int pos) {
    return s->history[(s->hist_head - 1 - pos + 2 * HISTORY_LEN) % HISTORY_LEN];
}

// Up arrow: step back to an older command
static void history_up(session_t *s) {
    if (s->hist_pos + 1 >= s->hist_count) return;           // already at the oldest
    s->hist_pos++;
    replace_line(s, history_entry(s, s->hist_pos));
}

// Down arrow: step forward to a newer command; past the newest gives an empty line
static void history_down(session_t *s) {
    if (s->hist_pos < 0) return;                            // already on a new line
    s->hist_pos--;
    replace_line(s, s->hist_pos < 0 ? "" : history_entry(s, s->hist_pos));
}

// ---------------------------------------------------------------------------
// Tab: complete the file or folder name being typed, the way the Windows
// command prompt does. Each press shows the next name that starts with what
// was typed, in alphabetical order (Shift+Tab: the one before), going round
// at the end. A name with a space in it is put in double quotes. Only the
// last part of a path is completed ("nes/ma" -> "nes/mario.nes"), and only
// arguments: the command word itself is left alone. After cd, md and tree
// only folders are offered.
// ---------------------------------------------------------------------------

static struct {
    session_t *owner;               // the session cycling through names (NULL = nobody)
    size_t  start;                  // where the word being completed begins in the line
    size_t  len_after;              // the line's length after the last name was put in
    bool    dirs_only;
} comp;
// In PSRAM; written by complete_begin() / fs_complete() before they are read
static char CON_PSRAM comp_folder[LINE_MAX];    // what was typed: the folder part, with its last separator
static char CON_PSRAM comp_leaf[LINE_MAX];      // ... and the start of the name
static char CON_PSRAM comp_name[256];           // the name showing now

static void complete_reset(session_t *s) {
    if (comp.owner == s) comp.owner = NULL;
}

static bool complete_begin(session_t *s) {
    // The word under the cursor: after the last space or '>' that isn't in quotes
    size_t start = 0, first = 0;
    bool quoted = false, seen = false;
    while (first < s->len && s->line[first] == ' ') first++;
    for (size_t i = first; i < s->len; i++) {
        char c = s->line[i];
        if (c == '"') quoted = !quoted;
        else if (!quoted && (c == ' ' || c == '>')) { start = i + 1; seen = true; }
    }
    if (!seen) return false;                        // still on the command word

    char word[LINE_MAX];                            // the word without its quotes
    size_t n = 0;
    for (size_t i = start; i < s->len; i++) if (s->line[i] != '"') word[n++] = s->line[i];
    word[n] = '\0';
    size_t cut = 0;                                 // folder part: up to the last separator
    for (size_t i = 0; i < n; i++) if (word[i] == '/' || word[i] == '\\') cut = i + 1;
    memcpy(comp_folder, word, cut);
    comp_folder[cut] = '\0';
    strcpy(comp_leaf, word + cut);

    size_t cl = 0;                                  // the command, to see if it wants folders only
    while (first + cl < s->len && s->line[first + cl] != ' ' && s->line[first + cl] != '>') cl++;
    static const char *const folder_cmds[] = { "cd", "md", "tree" };
    comp.dirs_only = false;
    for (size_t k = 0; k < sizeof folder_cmds / sizeof *folder_cmds; k++)
        if (strlen(folder_cmds[k]) == cl && strncasecmp(s->line + first, folder_cmds[k], cl) == 0)
            comp.dirs_only = true;

    comp.start = start;
    comp.owner = s;
    return true;
}

static void complete(session_t *s, bool backward) {
    if (!psramctl_ready()) return;
    cursor_to(s, s->len);                           // names are completed at the end of the line
    bool cycling = (comp.owner == s && comp.len_after == s->len);
    if (!cycling && !complete_begin(s)) return;
    if (!fs_complete(comp_folder, comp_leaf, cycling ? comp_name : NULL, backward,
                     comp.dirs_only, comp_name, sizeof comp_name)) {
        comp.owner = NULL;                          // nothing starts with that (or no card)
        return;
    }
    comp.len_after = s->len;                        // so the next Tab moves on even if this name can't be shown

    char word[LINE_MAX + 4];
    bool quotes = strchr(comp_folder, ' ') || strchr(comp_name, ' ') || strchr(comp_name, '>');
    int n = snprintf(word, sizeof word, "%s%s%s%s", quotes ? "\"" : "", comp_folder, comp_name, quotes ? "\"" : "");
    if (n < 0 || comp.start + (size_t)n > LINE_MAX - 1) return;     // too long for the command line

    for (size_t i = s->len; i > comp.start; i--) printf("\b \b");
    memcpy(s->line + comp.start, word, (size_t)n);
    s->len = s->cur = comp.start + (size_t)n;
    printf("%.*s", n, word);
    comp.len_after = s->len;
}

// ---------------------------------------------------------------------------
// 'command > file' and 'command >> file': the command's output goes to a file
// on the SD card instead of the screen
// ---------------------------------------------------------------------------


bool console_redirected(void) { return redirecting; }

// Find '>' or '>>' outside double quotes. Cuts the line there and returns the
// file name (NULL if there is no redirection; "" if the name is missing).
static char *split_redirect(char *cmd, bool *append) {
    bool quoted = false;
    char *p = cmd;
    for (; *p; p++) {
        if (*p == '"') quoted = !quoted;
        else if (*p == '>' && !quoted) break;
    }
    if (!*p) return NULL;
    char *end = p;
    *append = (p[1] == '>');
    p += *append ? 2 : 1;
    while (*p == ' ') p++;
    char *name = p;
    if (*p == '"') {
        name = ++p;
        while (*p && *p != '"') p++;
    } else {
        while (*p && *p != ' ') p++;
    }
    if (*p) *p++ = '\0';
    while (*p == ' ') p++;
    if (*p) name = "";                              // something after the file name
    while (end > cmd && end[-1] == ' ') end--;      // trim the command
    *end = '\0';
    return name;
}

// ---------------------------------------------------------------------------
// "Busy": while a command runs, the other consoles' keys wait their turn. A
// console that types meanwhile is told, once, what is running and where.
// ---------------------------------------------------------------------------

static char     busy_cmd[31];               // the command running (cut short: the notice fits 79 columns), and where
static int      busy_at = -1;
static uint64_t busy_since;
static bool     busy_told[CONSOLE_SESSIONS];
static void direct(session_t *s, const char *text);

static const char *session_where(int i) {
    switch (i) {
        case CONSOLE_SERIAL: return "the USB serial console";
        case CONSOLE_LOCAL:  return "the HDMI console";
        case CONSOLE_TELNET: return "the telnet/SSH console";
        default:             return "the web page's console";
    }
}

static void busy_begin(session_t *s, const char *cmd) {
    int n = 0;
    while (cmd[n] == ' ') cmd++;
    for (; cmd[n] && n < (int)sizeof busy_cmd - 1; n++) busy_cmd[n] = cmd[n];
    if (cmd[n] && n > 3) { busy_cmd[n - 3] = busy_cmd[n - 2] = busy_cmd[n - 1] = '.'; }
    busy_cmd[n] = '\0';
    busy_at = (int)(s - sessions);
    busy_since = time_us_64();
    memset(busy_told, 0, sizeof busy_told);
}

// A locked console that typed meanwhile starts clean: what it typed is
// thrown away (who knows how much of a password, and a stray Enter would
// count as a wrong one), and it's told it can go ahead
// For Task Manager: the command running (if one is), and a Ctrl+C for a session
bool console_busy_info(char *cmd, size_t n, int *session) {
    if (busy_at < 0 || !current) return false;
    snprintf(cmd, n, "%s", busy_cmd);
    if (session) *session = busy_at;
    return true;
}

const char *console_session_name(int session) { return session_where(session); }

void console_interrupt(int session) {
    if (session < 0 || session >= CONSOLE_SESSIONS || !sessions[session].ready) return;
    uint8_t c = 0x03;
    queue_try_add(&sessions[session].rx, &c);
}

static void busy_end(void) {
    busy_at = -1;
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!busy_told[i] || !s->locked || !s->out) continue;
        uint8_t ch;
        while (queue_try_remove(&s->rx, &ch)) {}
        memset(s->pw, 0, sizeof s->pw);
        s->pwlen = 0;
        s->esc = ESC_NONE;
        direct(s, "Ready.\r\nPassword: ");
        busy_told[i] = false;
    }
}

// From the background jobs (main.c), which run while a command waits
void console_busy_task(void) {
    if (busy_at < 0 || !current || time_us_64() - busy_since < 1000000) return;    // (quick ones: no notice)
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (i == busy_at || busy_told[i] || !s->ready || !s->out || queue_is_empty(&s->rx)) continue;
        busy_told[i] = true;
        if (s->locked) {                            // not signed in: no word of what or where
            direct(s, "\r\n" ANSI_YELLOW "Busy: something else is running." ANSI_RESET
                      "\r\nWait for \"Ready\", then type your password.\r\n");
            continue;
        }
        char t[160];
        snprintf(t, sizeof t, "\r\n" ANSI_YELLOW "Busy: '%s' is running on %s." ANSI_RESET
                 "\r\nWhat you type here runs when it finishes.\r\n", busy_cmd, session_where(busy_at));
        direct(s, t);
        prompt_shown[i] = false;                    // (the prompt again afterwards)
        need_reprompt = true;
    }
}

static void run_line(stdio_driver_t *back, char *cmd) {
    bool append = false;
    char *file = split_redirect(cmd, &append);
    if (!file) { line_handler(cmd); return; }
    if (!file[0] || !cmd[0]) { printf("Usage: COMMAND > FILE   (>> adds to the end of FILE)\n"); return; }
    if (!fs_redirect_begin(file, append)) return;   // it has said why
    stdio_set_driver_enabled(&redir_driver, true);
    route_output(&redir_driver);
    redirecting = true;
    line_handler(cmd);
    redirecting = false;
    route_output(back);
    stdio_set_driver_enabled(&redir_driver, false);
    fs_redirect_end();
}

// One line from a batch file. With no command running (start-up), output goes
// to every console; from inside a command, to that command's session.
void console_run_line(const char *line) {
    static char cmd[LINE_MAX];
    static bool busy = false;
    if (!line_handler || busy) return;      // a batch line can't start another batch line
    strncpy(cmd, line, LINE_MAX - 1);
    cmd[LINE_MAX - 1] = '\0';
    busy = true;
    run_line(current ? current->out : NULL, cmd);
    busy = false;
}

// A key that arrived as an escape sequence: ESC [ (or ESC O) then numbers, then 'final'
static void process_key(session_t *s, uint8_t final) {
    if (final == 'Z') { complete(s, true); return; }        // Shift+Tab
    complete_reset(s);
    bool ctrl = s->esc_n >= 2 && s->esc_p[1] == 5;          // ESC [ 1 ; 5 C: Ctrl+Right
    switch (final) {
        case 'A': history_up(s); break;
        case 'B': history_down(s); break;
        case 'C': if (s->cur < s->len) cursor_to(s, ctrl ? word_right(s) : s->cur + 1); break;
        case 'D': if (s->cur > 0) cursor_to(s, ctrl ? word_left(s) : s->cur - 1); break;
        case 'H': cursor_to(s, 0); break;                   // Home
        case 'F': cursor_to(s, s->len); break;              // End
        case '~':                                           // ESC [ n ~ (VT keys)
            switch (s->esc_n ? s->esc_p[0] : 0) {
                case 1: case 7: cursor_to(s, 0); break;     // Home (Tera Term, PuTTY)
                case 4: case 8: cursor_to(s, s->len); break;    // End
                case 3: delete_chars(s, 1); break;          // Delete
                case 2: s->overwrite = !s->overwrite; break;    // Insert: overwrite on / off
                default: break;
            }
            break;
        default: break;
    }
}

static void process_char(session_t *s, uint8_t ch) {
    // Arrows and the like arrive as escape sequences: ESC [ A (up), ESC [ 3 ~ (Delete), ...
    if (s->esc == ESC_START) {
        s->esc = (ch == '[' || ch == 'O') ? ESC_CSI : ESC_NONE;
        s->esc_n = 0;
        s->esc_p[0] = s->esc_p[1] = 0;
        return;
    }
    if (s->esc == ESC_CSI) {
        if (ch >= '0' && ch <= '9') {
            if (s->esc_n == 0) s->esc_n = 1;
            if (s->esc_n <= 2) s->esc_p[s->esc_n - 1] = (uint8_t)(s->esc_p[s->esc_n - 1] * 10 + (ch - '0'));
            return;
        }
        if (ch == ';') { if (s->esc_n == 0) s->esc_n = 1; s->esc_n++; return; }
        s->esc = ESC_NONE;
        process_key(s, ch);
        return;
    }
    if (ch == 0x1B) {
        s->esc = ESC_START;
        return;
    }
    if (ch == '\t') {
        complete(s, false);
        return;
    }
    complete_reset(s);                              // any other key ends the Tab cycle

    switch (ch) {                                   // Ctrl keys, as in bash and DOSKEY-era editors
        case 0x01: cursor_to(s, 0); return;                         // Ctrl+A: start of line
        case 0x05: cursor_to(s, s->len); return;                    // Ctrl+E: end of line
        case 0x0B: delete_chars(s, s->len - s->cur); return;        // Ctrl+K: delete to the end
        case 0x15: replace_line(s, ""); return;                     // Ctrl+U: clear the line
        case 0x0C:                                                  // Ctrl+L: clear the screen, keep the line
            printf("\x1b[2J\x1b[H");
            print_prompt(s);
            return;
        case 0x17: {                                                // Ctrl+W: delete the word before
            size_t to = word_left(s);
            size_t n = s->cur - to;
            cursor_to(s, to);
            delete_chars(s, n);
            return;
        }
        default: break;
    }

    if (ch == '\r' || ch == '\n') {
        if (s->len == 0 && ch == '\n') return;    // swallow the \n of a \r\n pair
        printf("\n");
        s->line[s->len] = '\0';
        history_add(s, s->line);                    // remember it for the up arrow
        s->hist_pos = -1;                           // back to a fresh line
        s->len = s->cur = 0;
        s->overwrite = false;                       // each line starts in insert mode, as in DOS
        prompt_shown[s - sessions] = false;
        if (line_handler) {
            static char cmd[LINE_MAX];              // static: commands run one at a time
            strcpy(cmd, s->line);                   // the handler may take a while; keep a copy
            busy_begin(s, cmd);
            run_line(s->out, cmd);
            busy_end();
        }
        print_prompt(s);
    } else if (ch == '\b' || ch == 0x7F) {         // backspace / DEL: the character before the cursor
        if (s->cur > 0) {
            cursor_to(s, s->cur - 1);
            delete_chars(s, 1);
        }
    } else if (ch >= 0x20 && ch < 0x7F) {           // printable characters only
        insert_char(s, (char)ch);
    }
}

// ---------------------------------------------------------------------------
// Locked consoles (login.c): the screen shows only the password prompt
// ---------------------------------------------------------------------------

// Is a terminal program open on the USB serial port? It raises DTR when it
// opens the port and drops it when it closes (Tera Term, PuTTY, screen...).
#ifdef SHRED_HOST
bool host_serial_connected;
static bool serial_connected(void) { return host_serial_connected; }
#else
static bool serial_connected(void) { return tud_cdc_connected(); }
#endif
static bool serial_was_connected;
static void show_locked(session_t *s, const char *why);

// A terminal closing locks the USB serial console (with login on), and the
// next one to open the port is shown the password prompt. Only an actual
// close counts: a terminal that never raises DTR mustn't be locked out after
// signing in. If a command of that console is still running (the editor, say),
// it is given "quit" keys until it ends, as when a telnet client leaves, and
// the console locks after it.
static void check_serial_terminal(void) {
    bool conn = serial_connected();
    if (conn == serial_was_connected) return;
    serial_was_connected = conn;
    session_t *s = &sessions[CONSOLE_SERIAL];
    if (!conn && login_enabled()) {
        if (current == s) { s->gone = true; s->gone_step = 0; }
        else console_lock(CONSOLE_SERIAL, NULL);
    }
    if (conn && s->locked) { s->pwlen = 0; show_locked(s, NULL); }
}

// Straight to the session's terminal: its stdio output is off while locked
static void direct(session_t *s, const char *text) {
    if (s->out) s->out->out_chars(text, (int)strlen(text));
}

// The lock screen goes on the terminal's alternate screen (ESC[?1049h, which
// Tera Term, PuTTY, xterm and the HDMI console all have): what was on the
// screen is kept by the terminal and comes back on unlocking (ESC[?1049l).
static void show_locked(session_t *s, const char *why) {
    direct(s, ANSI_RESET "\x1b[?1049h\x1b[2J\x1b[H");
    direct(s, "shred OS " CURRENT_BUILD_VERSION ": this console is locked.\r\n");
    if (why) { direct(s, why); direct(s, "\r\n"); }
    uint8_t ip[4];
    if (remote_holder(ip)) {                                // (so a lock that comes later still says so)
        char t[80];
        snprintf(t, sizeof t, ANSI_YELLOW "Remote control: this screen is in use from %u.%u.%u.%u" ANSI_RESET "\r\n",
                 ip[0], ip[1], ip[2], ip[3]);
        direct(s, t);
    }
    direct(s, "\r\nPassword: ");
}

void console_lock(int session, const char *why) {
    if (!login_lockable(session)) return;
    session_t *s = &sessions[session];
    if (s->locked) return;
    fflush(stdout);
    complete_reset(s);
    uint8_t ch;
    while (queue_try_remove(&s->rx, &ch)) {}               // keys typed before it locked don't count
    s->len = s->cur = 0;
    s->pwlen = 0;
    s->esc = ESC_NONE;
    s->hist_pos = -1;
    s->locked = true;
    s->last_key = time_us_64();
    prompt_shown[session] = false;
    seclog(SEC_LOCK, "Console: %s locked%s%s", session == CONSOLE_SERIAL ? "the USB serial console" : "the HDMI console",
           why ? ": " : "", why ? why : "");
    if (s->out) {
        stdio_set_driver_enabled(s->out, false);
        show_locked(s, why);
    }
}

void console_unlock(int session) {
    if (session < 0 || session >= CONSOLE_SESSIONS) return;
    session_t *s = &sessions[session];
    if (!s->locked) return;
    s->locked = false;
    memset(s->pw, 0, sizeof s->pw);
    s->pwlen = 0;
    s->last_key = time_us_64();
    watcher_first();                                        // its output back on
    if (!s->out) return;
    stdio_driver_t *back = redirecting ? &redir_driver : (current ? current->out : NULL);
    direct(s, "\x1b[?1049l");                              // the screen as it was before locking
    direct(s, "\r\x1b[K");                                 // the prompt goes on the line the cursor is on
    route_output(s->out);
    print_prompt(s);
    route_output(back);
}

// Something else in use at this session (shredx's mouse and keys): the idle
// lock counts from now
void console_touch(int session) {
    if (session >= 0 && session < CONSOLE_SESSIONS) sessions[session].last_key = time_us_64();
}

bool console_is_locked(int session) {
    return session >= 0 && session < CONSOLE_SESSIONS && sessions[session].locked;
}

// A key at a locked console: the password, shown as *
static void login_char(int i, uint8_t ch) {
    session_t *s = &sessions[i];
    if (s->esc == ESC_START) { s->esc = (ch == '[' || ch == 'O') ? ESC_CSI : ESC_NONE; return; }
    if (s->esc == ESC_CSI) { if ((ch < '0' || ch > '9') && ch != ';') s->esc = ESC_NONE; return; }
    if (ch == 0x1B) { s->esc = ESC_START; return; }
    if (ch == '\r' || ch == '\n') {
        if (ch == '\n' && s->pwlen == 0) return;           // the \n of a \r\n pair
        direct(s, "\r\n");
        if (s->pwlen == 0) { direct(s, "Password: "); return; }
        s->pw[s->pwlen] = '\0';
        int wait_s = 0, r = login_try(i, s->pw, &wait_s);
        memset(s->pw, 0, sizeof s->pw);
        s->pwlen = 0;
        if (r == LOGIN_OK) { console_unlock(i); return; }
        char msg[80];
        if (r == LOGIN_WAIT) snprintf(msg, sizeof msg, "Too many wrong passwords: try again in %d seconds.\r\n", wait_s);
        else snprintf(msg, sizeof msg, "Wrong password.\r\n");
        direct(s, msg);
        direct(s, "Password: ");
        return;
    }
    if (ch == '\b' || ch == 0x7F) {
        if (s->pwlen) { s->pwlen--; direct(s, "\b \b"); }
        return;
    }
    if (ch == 0x03 || ch == 0x15) {                         // Ctrl+C, Ctrl+U: start again
        memset(s->pw, 0, sizeof s->pw);
        s->pwlen = 0;
        direct(s, "\r\nPassword: ");
        return;
    }
    if (ch >= 0x20 && ch < 0x7F && s->pwlen < PWSTORE_PASSWORD_MAX) {
        s->pw[s->pwlen++] = (char)ch;
        direct(s, "*");
    }
}

void console_init(console_line_handler_t handler) {
    line_handler = handler;
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        memset(s, 0, sizeof(*s));
        s->hist_pos = -1;
        queue_init(&s->rx, sizeof(uint8_t), RX_QUEUE_LEN);  // before any input can arrive
        s->ready = true;
    }
    sessions[CONSOLE_SERIAL].out = &stdio_usb;
    sessions[CONSOLE_LOCAL].out  = NULL;                    // set by console_set_output() once the HDMI console exists
    stdio_set_chars_available_callback(usb_rx_callback, NULL);
    watcher_first();
}

void console_set_output(int session, stdio_driver_t *drv) {
    if (session >= 0 && session < CONSOLE_SESSIONS) sessions[session].out = drv;
    watcher_first();
    if (session >= 0 && session < CONSOLE_SESSIONS && drv && sessions[session].locked) {
        stdio_set_driver_enabled(drv, false);
        show_locked(&sessions[session], NULL);
    }
}

// Keys from the USB keyboard (core 1). The queue is safe to use from either
// core; characters before console_init() are dropped.
void console_input_char(uint8_t ch) {
    session_t *s = &sessions[CONSOLE_LOCAL];
    if (s->ready) queue_try_add(&s->rx, &ch);
}

// Input for any session (the telnet server uses this). False if its queue is full.
bool console_session_input(int session, uint8_t ch) {
    if (session < 0 || session >= CONSOLE_SESSIONS || !sessions[session].ready) return false;
    return queue_try_add(&sessions[session].rx, &ch);
}

int console_session_input_room(int session) {
    if (session < 0 || session >= CONSOLE_SESSIONS || !sessions[session].ready) return 0;
    return RX_QUEUE_LEN - (int)queue_get_level(&sessions[session].rx);
}

// A terminal has arrived for a session (a telnet client logged in): start it
// with a banner and a prompt
void console_session_open(int session, stdio_driver_t *drv) {
    if (session < 0 || session >= CONSOLE_SESSIONS) return;
    session_t *s = &sessions[session];
    uint8_t ch;
    while (queue_try_remove(&s->rx, &ch)) {}
    s->len = s->cur = 0;
    s->esc = ESC_NONE;
    s->hist_pos = -1;
    s->out = drv;
    watcher_first();
    stdio_driver_t *back = redirecting ? &redir_driver : (current ? current->out : NULL);
    route_output(drv);
    print_banner();
    print_prompt(s);
    route_output(back);
}

// The terminal has gone (the telnet client left). If one of its commands is
// still running, that command is given "quit" keys until it ends, so it can't
// wait forever for a key nobody can press.
void console_session_close(int session) {
    if (session < 0 || session >= CONSOLE_SESSIONS) return;
    session_t *s = &sessions[session];
    complete_reset(s);
    uint8_t ch;
    while (queue_try_remove(&s->rx, &ch)) {}
    s->len = s->cur = 0;
    prompt_shown[session] = false;
    if (s == current) {
        s->gone = true;             // its output driver stays until the command returns
        s->gone_step = 0;
    } else {
        if (s->out) stdio_set_driver_enabled(s->out, false);
        s->out = NULL;
        watcher_first();
    }
}

// Wrap a notice at spaces so no line is wider than NOTIFY_COLS (the HDMI
// console is 80 columns; one less keeps a full line from also wrapping by
// itself). Colour codes (ESC [ ... letter) take no room. Line breaks already
// in the text start a new line; a word longer than a line is left whole.
#define NOTIFY_COLS 79
static void notify_wrap(char *t) {
    int col = 0, col_at_space = 0;
    char *space = NULL;
    for (char *p = t; *p; p++) {
        if (*p == '\x1b' && p[1] == '[') {                   // colour code: no width
            p += 2;
            while (*p && !(*p >= '@' && *p <= '~')) p++;
            if (!*p) break;
            continue;
        }
        if (*p == '\n' || *p == '\r') { col = 0; space = NULL; continue; }
        if (*p == ' ') { space = p; col_at_space = col; }
        col++;
        if (col > NOTIFY_COLS && space) {
            *space = '\n';
            col -= col_at_space + 1;
            space = NULL;
        }
    }
}

static char notify_text[640];                   // (core 0, as the console's messages are)
static void console_notify_v(const char *fmt, va_list args);
static void notify_print(const char *fmt, ...);

// A message for every console, even while one of them is running a command
// (whose output otherwise goes only to its own session). During a full-screen
// program it is held back and shown when that ends, like other messages; it
// is kept out of a file that output is being redirected to.
// Wrapped at spaces to fit the HDMI console.
void console_notify(const char *fmt, ...) {
    va_list args0;
    va_start(args0, fmt);
    int len = vsnprintf(notify_text, sizeof notify_text, fmt, args0);
    va_end(args0);
    if (len >= 0 && (size_t)len < sizeof notify_text) {
        notify_wrap(notify_text);
        notify_print("%s", notify_text);
        return;
    }
    va_list args;                               // (too long to wrap: as it is)
    va_start(args, fmt);
    console_notify_v(fmt, args);
    va_end(args);
}

static void console_notify_v(const char *fmt, va_list args) {
    fflush(stdout);
    if (raw_active && !capturing) {
        vprintf(fmt, args);                     // held with the others
    } else if (capturing) {                     // a message for everyone, not for the capture
        stdio_set_driver_enabled(&cap_driver, false);
        if (raw_active) { stdio_filter_driver(&hold_driver); vprintf(fmt, args); }
        else {
            if (redirecting) stdio_set_driver_enabled(&redir_driver, false);
            stdio_filter_driver(NULL);
            vprintf(fmt, args);
            fflush(stdout);
            if (redirecting) stdio_set_driver_enabled(&redir_driver, true);
        }
        fflush(stdout);
        stdio_set_driver_enabled(&cap_driver, true);
        stdio_filter_driver(&cap_driver);
    } else {
        if (redirecting) stdio_set_driver_enabled(&redir_driver, false);
        stdio_filter_driver(NULL);
        vprintf(fmt, args);
        fflush(stdout);
        if (redirecting) stdio_set_driver_enabled(&redir_driver, true);
        stdio_filter_driver(redirecting ? &redir_driver : (current ? current->out : NULL));
    }
}

static void notify_print(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    console_notify_v(fmt, args);
    va_end(args);
}

// A notice straight to every console's terminal, past stdio (as the lock
// screen is written): for what someone at the board must see, such as remote
// control of the screen. A locked console shows it on its lock screen (it
// says who and what happened, nothing of what is running), and asks for the
// password afresh. A full-screen program's session gets it when the program
// ends, like console_notify's messages.
void console_alert(const char *fmt, ...) {
    static char text[240], crlf[480];               // (core 0 only; its stack is small)
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    int k = 0;
    for (const char *p = text; *p && k < (int)sizeof crlf - 2; p++) {     // terminals want CR LF
        if (*p == '\n') crlf[k++] = '\r';
        crlf[k++] = *p;
    }
    crlf[k] = '\0';
    fflush(stdout);
    gui_lock_notice(text);                                      // shredx's own lock screen, if that's what shows
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->out || s->gone) continue;
        if (s->locked) {
            int e = k;
            while (e > 0 && (crlf[e - 1] == '\n' || crlf[e - 1] == '\r')) e--;
            char c = crlf[e];
            crlf[e] = '\0';
            s->pwlen = 0;                                       // (the prompt starts again: what was typed is gone)
            show_locked(s, crlf);
            crlf[e] = c;
            continue;
        }
        if (raw_active && s == current) { hold_out_chars(crlf, k); continue; }   // (shown when the program ends)
        if (prompt_shown[i]) {                                  // the prompt line goes, and comes back below
            s->out->out_chars("\r\x1b[K", 4);
            prompt_shown[i] = false;
            need_reprompt = true;
        }
        s->out->out_chars(crlf, k);
    }
}

bool console_session_closing(int session) {
    return session >= 0 && session < CONSOLE_SESSIONS && sessions[session].gone;
}

// Keys for a command whose terminal has gone: Ctrl+C, q, n, Esc, Ctrl+X in
// turn. Between them these end the pager, "any key" loops, yes/no questions
// (as "no"), the games and the editor. Never 'y'.
static int gone_key(session_t *s) {
    static const uint8_t keys[] = { 0x03, 'q', 'n', 0x1B, 0x18 };
    return keys[s->gone_step++ % sizeof keys];
}

void console_poll(void) {
    check_serial_terminal();
    if (current) return;                    // a command is running (it called back in here)
    if (need_reprompt) {                    // a message erased the prompts: put them back
        need_reprompt = false;
        for (int i = 0; i < CONSOLE_SESSIONS; i++) {
            session_t *s = &sessions[i];
            if (!s->ready || !s->out || prompt_shown[i]) continue;
            route_output(s->out);
            print_prompt(s);
            route_output(NULL);
        }
    }
    uint32_t idle_ms = login_idle_ms();     // the idle lock, if login is on
    if (idle_ms) {
        uint64_t now = time_us_64();
        for (int i = 0; i < CONSOLE_SESSIONS; i++) {
            session_t *s = &sessions[i];
            if (login_lockable(i) && s->ready && s->out && !s->locked && now - s->last_key > (uint64_t)idle_ms * 1000)
                console_lock(i, "Locked after a while with no keys.");
        }
    }
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->ready) continue;
        uint8_t ch;
        while (queue_try_remove(&s->rx, &ch)) {
            if (!s->out) continue;          // no terminal for this session (yet): drop keys
            s->last_key = time_us_64();
            if (s->locked) { login_char(i, ch); continue; }
            current = s;
            route_output(s->out);           // echo and command output go to this session only
            process_char(s, ch);
            route_output(NULL);
            current = NULL;
            if (s->gone) {                  // its terminal left while the command ran
                s->gone = false;
                if (i == CONSOLE_SERIAL) console_lock(i, NULL);     // the port stays; the console locks
                else console_session_close(i);
                break;
            }
        }
    }
}

int console_current_session(void) {
    return current ? (int)(current - sessions) : -1;
}

// "Any key stops": keys from the session running the command (or from either
// session when no command is running)
bool console_key_pressed(void) {
    uint8_t ch;
    bool any = false;
    if (input_poll) input_poll();           // sessions with no interrupt behind them (telnet)
    check_serial_terminal();
    if (current && current->gone) return true;
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->ready || s->locked || (current && s != current)) continue;
        while (queue_try_remove(&s->rx, &ch)) {
            any = true;                     // discard it; any key counts
        }
    }
    return any;
}

void print_banner(void) {
    printf("\n\n");
    printf(ANSI_CYAN "************************************************************\n");
    printf("***      " ANSI_BYELLOW ANSI_BOLD "shred OS " CURRENT_BUILD_VERSION ANSI_RESET ANSI_CYAN
           "   by rehsd   |  RP235x           ***\n");
    printf("************************************************************\n" ANSI_RESET);
    printf("\n");
}

// ---------------------------------------------------------------------------
// Help: 'help' shows the topics (fits one 80x30 HDMI screen); 'help TOPIC'
// shows one section; 'help all' shows everything.
// ---------------------------------------------------------------------------

static void help_heading(const char *title) {
    printf("\n" ANSI_CYAN " %s" ANSI_RESET "\n", title);
}

static void help_system(void) {
    help_heading("System");
    printf("  ver           Show version and build date/time\n");
    printf("  status N      Show system status: 0 = terminal (default), 1 = live on LCD\n");
    printf("  clocks        Show all clocks: configured vs. measured, PLL settings\n");
    printf("  stress N      Run a stress test for N seconds (1-600, default 30)\n");
    printf("  selftest      Full system test for regression (selftest quick | loop [N])\n");
    printf("  i2cscan       List devices on the I2C bus\n");
    printf("  date          Show date/time (date set YYYY-MM-DD HH:MM[:SS])\n");
    printf("  sched         Scheduled tasks, e.g. sched add 2:00am daily ntp ('sched ?')\n");
    printf("  temp          Show MCU and ambient (RTC) temperatures\n");
    printf("  eeread ...    Read EEPROM (eeread ADDR [LEN])\n");
    printf("  eewrite ...   Write EEPROM (eewrite ADDR BYTES...)\n");
    printf("  " ANSI_BGREEN "eeprom" ANSI_RESET "        EEPROM command details\n");
    printf("  eeprom size   The chip's real size (shred OS uses its first 4 KB)\n");
    printf("  eeprom backup [FILE]  The whole EEPROM to a password-encrypted file\n");
    printf("  eeprom restore FILE   Put it back, on this chip or a bigger one\n");
    printf("  reboot        Restart the system (closes files, servers and drives first)\n");
    printf("  shutdown      Close everything, then wait: safe to remove power or flash\n");
    printf("  screenshot    The HDMI screen to \\Pictures\\SHOTnnnn.png (or 'screenshot\n"
           "                FILE'); Print Screen on the USB keyboard does the same\n");
    help_heading("Crashes");
    printf("  A crash restarts the board; the next start reports what happened (where,\n"
           "  on which core, which program) and adds it to \\Reports\\crash.log\n"
           "  ('type \\reports\\crash.log'; crash.old holds the one before). A crash\n"
           "  inside a program run from the card only ends that program.\n");
    printf("                (add 'now' to either to skip shredx's unsaved-changes check)\n");
}

static void help_memory(void) {
    help_heading("Memory and registers");
    printf("  peek ...      Read memory/register words\n");
    printf("  poke ...      Write a memory/register word\n");
    printf("  dump ...      Hex dump of memory\n");
    printf("  setbits ...   Set bits in a register\n");
    printf("  clrbits ...   Clear bits in a register\n");
    printf("  " ANSI_BGREEN "mem" ANSI_RESET "           Memory command details and accessible regions\n");
    printf("  memory        Where the RAM and PSRAM go: heap, stacks, programs\n");
    printf("  memtest ...   Test memory: memtest [KB] [P]  (free SRAM)\n");
    printf("                             memtest psram [KB] [P]  (PSRAM, if detected;\n");
    printf("                             not while shredx is on: its windows are there)\n");
    printf("  psram         PSRAM status: size, clock, addresses\n");
    printf("  psram speed S PSRAM clock from the next restart: fast (126 MHz, the default)\n"
           "                or rated (84 MHz, within the chip's 3.3 V rating); saved\n");
    printf("  advanced      Settings > Advanced: the SD card's speed, restart if hung, and\n"
           "                a PSRAM speed on trial ('advanced keep' / 'advanced undo')\n");
    printf("  advanced sd M SD card clock: 21 (the default), 12.6 or 8.4 MHz; tried first\n");
    printf("  advanced hang off|30|60|120   Restart if there's no sign of life that long\n");
    printf("  advanced reset  The network, SD card and hang settings back to how they came\n");
}

static void help_video(void) {
    help_heading("LCD/OLED/DVI/HDMI");
    printf("  lcdtest N     Run LCD test N (default 1):\n");
    printf("                  1 = test pattern, 2 = starfield, 3 = matrix rain\n");
    printf("  " ANSI_BGREEN "video" ANSI_RESET "         Video (DVI/HDMI) output details and tests\n");
    printf("  video test 3  Motion test with Ode to Joy as HDMI audio\n");
    printf("  hdmi          Monitor status: hot-plug, signal type, monitor name\n");
    printf("  hdmi edid     The monitor's EDID, decoded ('hdmi edid raw' for hex)\n");
    printf("  hdmi read     Read the EDID again\n");
    printf("  hdmi mode M   Signal type: dvi, hdmi, or auto (HDMI if the EDID lists it)\n");
    printf("  show FILE     Show a .png picture from the SD card on HDMI (any key returns)\n");
    printf("  show lcd FILE The same on the LCD (16-bit color)\n");
    printf("  screenshot [F] Save the HDMI screen as a PNG file (F, or the next free\n"
           "                \\Pictures\\SHOTnnnn.png); Print Screen on the keyboard too\n");
}

static void help_audio(void) {
    help_heading("Music and audio");
    printf("  playbuzzer mario  Play the Mario tune once on the piezo buzzer\n");
    printf("  playbuzzer stop   Stop it (one short beep also sounds when start-up ends)\n");
    printf("  audio ...     WM8960 audio: tone, demo song, volume (type 'audio')\n");
    printf("  play FILE     Play a .wav or .mp3 file from the SD card (in the background)\n");
    printf("  play          What's playing: position, format, buffer\n");
    printf("  pause         Pause / resume\n");
    printf("  stop          Stop playing ('audio vol N' sets the volume)\n");
    printf("  radio URL     Internet radio: an MP3 stream (http://, Icecast/SHOUTcast)\n");
    printf("  radio         What's on: station, title, buffer; radio stop ends it\n");
    printf("                (in shredx: radio.binx, a station list; plays on after closing)\n");
}

static void help_gpio(void) {
    help_heading("GPIO");
    printf("  gpio ...      GPIO control (type 'gpio help')\n");
    help_heading("NES controllers (header H2: GPIO40-43, powered from 3.3 V)");
    printf("  pad           State of both controllers\n");
    printf("  pad watch     Show the buttons live (any key stops)\n");
    help_heading("7-segment display (MCP23S17 on SPI0 slot 6)");
    printf("  seg           Display status          seg test    Every segment in turn\n");
    printf("  seg 42        Show 0-99               seg x 3F    Show 00-FF in hex\n");
    printf("  seg count [hex] [ms]  Count and wrap (default decimal, 250 ms; any key stops)\n");
    printf("  seg raw LL RR Segment bits (hex)      seg off     Clear the display\n");
}

static void help_sd(void) {
    help_heading("SD card");
    printf("  sdread ...    Read a sector (sdread SECTOR [LEN])\n");
    printf("  sdwrite ...   Write bytes into a sector (sdwrite SECTOR OFFSET BYTES...)\n");
    printf("  sdbench [MB]  Read speed test (default 2 MB, reads only)\n");
    printf("  sdinit        Detect/initialize the card again (insertion is automatic)\n");
    printf("  " ANSI_BGREEN "sd" ANSI_RESET "            SD card details and help\n");
    help_heading("Files (FAT32/exFAT on the SD card; names with spaces in \"quotes\")");
    printf("  Tab           Completes the file or folder name being typed: 'type re' + Tab\n"
           "                gives 'type readme.txt'; Tab again for the next match\n");
    printf("  dir [PATH]    List a folder or matching files (dir *.nes) and the free space\n");
    printf("                /s subfolders  /w wide  /b names only  /p pause  /a hidden too\n");
    printf("                /o sorted: /on name /os size /od date /oe type (/o-s reversed)\n");
    printf("  tree [DIR]    Folders as a diagram (/f files too)\n");
    printf("  where NAME    Find files by name here and in subfolders: where *.sav\n");
    printf("  find \"T\" F    Lines containing text T in file(s) F: find /i \"error\" *.log\n");
    printf("                /i ignore case  /n line numbers  /c count only  /s subfolders\n");
    printf("  hexdump FILE  File contents in hex (also hd): hexdump FILE [OFFSET [LENGTH]]\n");
    printf("  cd [PATH]     Change folder (cd alone: the top); pwd shows the current one\n");
    printf("  type FILE     Show a text file (/p pauses; any key stops)\n");
    printf("  write F TEXT  Create or replace file F with a line of text\n");
    printf("  append F TEXT Add a line of text to file F\n");
    printf("  md DIR        Make a folder\n");
    printf("  del FILES     Delete files or an empty folder: del *.bak\n");
    printf("  move OLD NEW  Rename or move (also ren); move *.txt DIR moves into DIR\n");
    printf("  copy SRC [DST] Copy (/y replaces DST; no DST: here); copy *.nes DIR into DIR\n");
    printf("  edit FILE     Text editor (^S save, ^X exit, ^F find, ^G go to line)\n");
    printf("  vol           Volume type, label, serial number, size and free space\n");
    printf("  backup thumbN The whole SD card to a thumb drive as one ZIP (/copy: a folder)\n");
    printf("  chkdsk [thumbN] Check the file system (/f frees lost clusters)\n");
    printf("  zip Z.zip ITEMS Put files and folders into a ZIP (/0 stores, /9 smallest;\n"
           "                  /p a password: AES-256; /p /c ZipCrypto, weak but opens\n"
           "                  anywhere)\n");
    printf("  unzip Z.zip [DEST] Take a ZIP apart (/l lists it, /t tests it)\n");
    printf("  blank [MIN|now] Blank the screen after MIN minutes idle (0: never)\n");
    printf("  blank sleep on|off  Blank turns the HDMI signal off, so the monitor sleeps\n");
    printf("  fsbench [KB [WRITE_KB]]  File write/read speed test (default 1024 KB\n"
           "                in 4 KB writes; WRITE_KB 1-64, e.g. fsbench 4096 32)\n");
    help_heading("Programs from the SD card");
    printf("  run NAME ...  Run program NAME, NAME.bin or NAME.binx with arguments (looked\n");
    printf("                for here, then in \\BIN, then in \\SHREDX)\n");
    printf("  NAME ...      The same: a program's name works as a command\n");
    printf("  run           How programs are loaded; they are built with the program kit\n");
    printf("                (.binx: desktop programs with their own windows in shredx)\n");
    help_heading("Batch files");
    printf("  NAME          Runs NAME.bat: commands, one per line (here or in \\BIN)\n");
    printf("  AUTOEXEC.BAT  In the top folder: runs at the end of start-up (e.g. telnet on)\n");
    printf("  echo TEXT     Print TEXT (echo off: don't show commands; @CMD: not this one)\n");
    printf("  rem TEXT      A comment; pause waits for a key\n");
    help_heading("Wildcards, switches and output to a file");
    printf("  * and ?       Match any text / any one character, in the file-name part\n");
    printf("  /s /w /on ... Switches go anywhere on the line. A folder really named like\n");
    printf("                one (\"/s\") is written \\s or in quotes.\n");
    printf("  CMD > FILE    Send any command's output to a file; >> adds to the end:\n");
    printf("                dir /s > list.txt     i2cscan >> log.txt\n");
}

static void help_usb(void) {
    help_heading("USB");
    printf("  usb           USB host status and connected devices (keyboards, mice,\n");
    printf("                thumb drives); usb log: what the USB host has reported\n");
    printf("  usb keys      The keyboard's last raw reports (which keys it says are down)\n");
    printf("  eject [thumbN] Finish with a thumb drive so it can be pulled out safely\n");
    printf("                (thumb drives appear as folders \\thumb1 and \\thumb2)\n");
    printf("  format thumbN Erase a thumb drive: [/fs:fat32|/fs:exfat] [/v:LABEL]\n");
    printf("  mouse         The mouse: what's plugged in, the pointer, the speed\n");
    printf("  mouse test    Move, click and roll the wheel to see them live\n");
    printf("  mouse speed N How far the pointer moves (1-32; 8 = one to one; kept)\n");
}

static void help_gui(void) {
    help_heading("shredx (the desktop)");
    printf("  shredx        The desktop on the HDMI screen, with windows and the mouse\n");
    printf("  shredx off    Back to the text console (or Exit in the start menu)\n");
    printf("  Apps          Files, Notepad, Paint, Pictures (BMP, PNG, JPEG, GIF), System\n");
    printf("                monitor, Hardware (the board's parts and what's plugged in),\n");
    printf("                Task Manager, Terminal (the HDMI console), Programs, Media\n");
    printf("                Player (MP3 and WAV, the folder as a playlist), Calculator\n");
    printf("                (decimal, hex, binary), Hex editor (files, the EEPROM, memory),\n");
    printf("                Settings, Help, About\n");
    printf("  Settings      General: volume, pointer, screen blanking, time zone, PSRAM\n");
    printf("                speed. Network: W5500 speed, DHCP or a static address.\n");
    printf("                Services: telnet, FTP, web, SSH. Security: console login,\n"
           "                remote control. Backup: last backup, speeds, nightly backup\n");
    printf("  Taskbar       Click the clock for a calendar, the speaker for the volume\n");
    printf("  Programs      Desktop programs (NAME.binx) in \\shredx, as icons: browser,\n");
    printf("                mines, radio, speak, talk, qbasic from the kit. One at a time.\n");
    printf("  Keys          Windows key or Ctrl+Esc: start menu; Alt+Tab: next window;\n");
    printf("                Alt+F4: close the window; Alt + a menu's underlined letter\n");
    printf("                opens it, then the underlined letter picks an item;\n");
    printf("                Print Screen: the screen to \\Pictures (Alt: the window)\n");
    printf("                F1: Help, at the page for the window in front\n");
    printf("  Serial, SSH and telnet consoles work as usual meanwhile.\n");
}

static void help_network(void) {
    help_heading("Network (W5500 Ethernet)");
    printf("  net           Status: link, address, gateway, DNS\n");
    printf("  net dhcp      Get an address from DHCP (the start-up default)\n");
    printf("  net ip ...    Static address: net ip ADDR[/BITS] [MASK [GATEWAY [DNS]]]\n"
           "                Saved in \\CONFIG\\NETWORK.CFG for start-up; 'net dhcp' undoes it\n");
    printf("  net reset     Reset the W5500 and set it up again\n");
    printf("  wget URL [FILE] Fetch a web page or file (HTTP or HTTPS; /i: an untrusted\n"
           "                certificate is used anyway). Roots: \\CONFIG\\CACERTS.PEM\n");
    printf("  net spi [MHZ] Show or change the W5500's SPI speed: checked, then saved\n"
           "                as the start-up speed ('net spi default' to go back)\n");
    printf("  ping HOST [N] Ping an address or name (default 4; any key stops)\n");
    printf("  netstat [-a]  Connections: each socket's use, ports, remote address, state\n");
    printf("  netscan [R]   Find the devices on this subnet (like nmap -sn); R is a range:\n"
           "                192.168.1.10-50 or 192.168.1.0/24; -r: their names too\n");
    printf("  ntp [SERVER]  Set the clock from a time server (pool.ntp.org); works in\n"
           "                \\AUTOEXEC.BAT, since it waits for the network\n");
    printf("  ntp zone ...  Time zone: ntp zone -6 us (hours from UTC, then us/eu/none)\n");
    printf("  autostart     The servers started at power-on: autostart ssh on, autostart\n"
           "                web https (also in shredx's Settings, Services tab)\n");
    help_heading("SSH server (a console and file transfer over the network, encrypted)");
    printf("  ssh           Status, and the host key fingerprint to check on first connect\n");
    printf("  ssh on        Start it (port 22); ssh off stops it. See autostart.\n");
    printf("  ssh passwd    Set the password, which SSH needs (stored as a salted hash)\n");
    printf("  ssh kick      Disconnect the client; ssh newkey makes a new host key\n");
    printf("  exit          In an SSH or telnet session: sign out\n");
    printf("  Files         sftp, scp, WinSCP or FileZilla (SFTP, port 22): the whole card\n");
    printf("  Two connections at a time: the console on one, files on the other. SSH\n");
    printf("  and telnet share a network socket: only one of them can be on.\n");
    help_heading("Telnet server (a console over the network; not encrypted)");
    printf("  telnet        Status: on or off, who is connected\n");
    printf("  telnet on     Start it (port 23); telnet off stops it. See autostart.\n");
    printf("  telnet passwd Set the password, which telnet needs (stored as a salted hash)\n");
    printf("  telnet kick   Disconnect the client\n");
    help_heading("FTP server (file transfer with a PC; not encrypted)");
    printf("  ftp           Status: on or off, who is connected, transfers so far\n");
    printf("  ftp on        Start it (port 21); ftp off stops it. See autostart.\n");
    printf("  ftp passwd    Set the password, which FTP needs (its own; a salted hash)\n");
    printf("  ftp kick      Disconnect the client\n");
    printf("  The client sees the SD card's \\ftproot folder, with any user name.\n");
    help_heading("Web server (status page and file manager in a browser)");
    printf("  web           The web server's state\n");
    printf("  web on https  Start it encrypted (HTTPS, port 443; the encryption runs on\n"
           "                core 1). 'web on' alone is plain HTTP (port 80, not encrypted);\n"
           "                'web on both' serves both. 'autostart web on' at power-on\n");
    printf("  web off       Stop it\n");
    printf("  web passwd    Set its password (it needs one; kept as a salted hash)\n");
    printf("  web log on    Show each request here (web log off stops it)\n");
    printf("  Open https://ADDRESS/ in a browser: live status, the SD card's files\n"
           "  (browse, upload, download, rename, delete), the HDMI screen, and a\n"
           "  console (its Console tab). Files in \\wwwroot are served too.\n");
    help_heading("Remote control (the web page's Screen tab)");
    printf("  web remote on Let the Screen tab use the HDMI screen's keyboard and mouse\n"
           "                (HTTPS only; off by default; kept in the EEPROM).\n"
           "                'web remote off' turns it off and ends any session\n");
    printf("  web remote    Its setting, who has control, and screen update times\n");
    printf("  web remote end  Cut off whoever has control now\n");
    printf("  On the page: Take control, then type and use the mouse over the picture;\n"
           "  the buttons send Win, Alt+F4, Alt+Tab, Ctrl+W, Ctrl+C and Esc. Let go\n"
           "  ends it, as do 10 s without the page. The consoles, a locked screen\n"
           "  included, say when someone takes control; shredx shows REMOTE on the\n"
           "  taskbar. One controller at a time: a new one takes over.\n");
    help_heading("HTTPS certificate (the key stays in the EEPROM)");
    printf("  cert          The key and certificate: names, dates, fingerprint\n");
    printf("  cert new      A new key and self-signed certificate ('web on https' makes\n"
           "                the first one by itself)\n");
    printf("  cert csr      Write \\CONFIG\\BOARD.CSR for your own certificate authority to\n"
           "                sign; copy the signed BOARD.CRT to \\CONFIG, then 'cert use'\n");
    printf("  cert install  Take BOARD.CRT and BOARD.KEY (P-256) made on a PC from\n"
           "                \\CONFIG; the key moves to the EEPROM and its file is deleted\n");
    help_heading("Console login (USB serial and HDMI)");
    printf("  login         The setting: on or off, idle lock\n");
    printf("  login passwd  Set the console password (a salted hash in the EEPROM)\n");
    printf("  login on, off Ask for it on the USB serial and HDMI consoles (kept in the\n"
           "                EEPROM, not on the SD card)\n");
    printf("  login idle M  Lock a console after M minutes without a key (0: never)\n");
    printf("  lock          Lock this console now\n");
    help_heading("Security");
    printf("  security report  Check the network services, passwords, certificate and\n"
           "                   \\AUTOEXEC.BAT; each OK, NOTE or WARN, with what to do\n");
    help_heading("AI (Groq's language models)");
    printf("  ai QUESTION   Ask, and the answer is printed as it's written (a key stops)\n");
    printf("  ai            On the shredx desktop: the AI window (Start > Accessories)\n");
    printf("  ai key        What's stored (never the key itself); whether it's unlocked\n");
    printf("  ai key set    Store your Groq API key: asks for the console password, then\n");
    printf("                the key (hidden); kept encrypted in the EEPROM, locked with\n");
    printf("                the console password, sent only to api.groq.com over HTTPS\n");
    printf("  ai key clear  Remove it\n");
    printf("  ai unlock     Unlock it (signing in at the console does this too)\n");
    printf("  ai lock       Lock it again until the next sign-in\n");
}

static void help_games(void) {
    help_heading("Doom (a separate firmware image in flash)");
    printf("  doom          Start Doom with \\DOOM\\DOOM1.WHX (the board restarts into it)\n");
    printf("  doom FILE     Start Doom with another WAD (.WHX) on the SD card\n");
    printf("  doom info     Where Doom is, its WAD on the card, its saved games\n");
    printf("  doom export   Copy saved games kept in flash before 0.22 to \\DOOM\\SAVES\n");
    printf("  Install       Copy doom_shred.uf2 to the board in BOOTSEL mode, and\n");
    printf("                doom1.whx to \\DOOM\\DOOM1.WHX on the SD card\n");
    printf("  Controls      Arrows move/turn, Ctrl fire, Space use/open, Shift run,\n");
    printf("                Alt+arrows or , . strafe, Esc menu\n");
    printf("  Leaving       Quit from Doom's menu, then type EXIT at the prompt\n");
    printf("                (DOOM plays again); a reset also returns to shred OS\n");
    help_heading("NES emulator (a separate firmware image in flash)");
    printf("  nes           Start the emulator; it lists the games in \\NES on the SD card\n");
    printf("  nes info      Where it is, how much of its 4 MB it uses, how many ROMs\n");
    printf("                are in \\NES\n");
    printf("  Install       Copy piconesPlus_shred.uf2 to the board in BOOTSEL mode\n");
    printf("  Games         .nes files in \\NES (the card's root if there's no \\NES)\n");
    printf("  Controls      NES pads (GPIO40-43) or USB keyboard: arrows, Z = A, X = B,\n");
    printf("                A = Select, S = Start\n");
    printf("  Settings      SELECT in the game list; SELECT + START during a game\n");
    printf("  Leaving       Settings > Return to boot loader; a reset also returns\n");
    printf("                to shred OS\n");
}

static void help_firmware(void) {
    help_heading("Firmware update (the bootloader puts it in place)");
    printf("  update        What's running, the bootloader, the last update, the\n");
    printf("                rollback copy\n");
    printf("  update FILE   Check a new shred OS (the rp235x.uf2 a build makes, on the\n");
    printf("                SD card or \\thumbN); nothing changes yet\n");
    printf("  update install [FILE]  Install the one checked (or check FILE first)\n");
    printf("  update rollback        Put back the version from before the last update\n");
    printf("  update cancel Stop a restart that's counting down, or forget the file\n");
    printf("  Restarting    10 seconds' countdown on every console; then the board\n");
    printf("                restarts, the bootloader copies it in (the LED blinks\n");
    printf("                fast), and it starts. It checks in after 30 seconds\n");
    printf("  Safeguards    A new version that fails to start 3 times is replaced by\n");
    printf("                the rollback copy; a power cut part-way is finished at\n");
    printf("                the next start\n");
    printf("  Elsewhere     The web page's Firmware tab (HTTPS and the web password),\n");
    printf("                and shredx's Start > System > Firmware Update\n");
    printf("  VS Code       Builds flash as before; the bootloader comes with them\n");
}

static void help_console(void) {
    help_heading("Console (Tera Term and the HDMI screen)");
    printf("  help, ?       Topics; 'help TOPIC' for one section, 'help all' for everything\n");
    printf("  cls, clear    Clear this console's screen\n");
    printf("  Up / Down     Previous / next command (%d remembered per console)\n", HISTORY_LEN);
    printf("  Left / Right  Move along the line (Ctrl+Left / Ctrl+Right: a word at a time)\n");
    printf("  Ctrl+L        Clear the screen (the line being typed stays)\n");
    printf("  Home / End    Start / end of the line (also Ctrl+A / Ctrl+E)\n");
    printf("  Backspace     Delete the character before the cursor (Delete: the one at it)\n");
    printf("  Insert        Overwrite on / off (typing replaces instead of inserting)\n");
    printf("  Ctrl+U        Clear the line (Ctrl+K: to its end; Ctrl+W: the word before)\n");
    printf("  Tab           Complete the file or folder name being typed; again for the\n"
           "                next match (Shift+Tab: the one before). 'help files' has more\n");
    help_heading("HDMI console scrollback (USB keyboard)");
    printf("  Shift+PgUp / Shift+PgDn    Back / forward one screen\n");
    printf("  Shift+Up / Shift+Down      Back / forward one line\n");
    printf("  Shift+Home / Shift+End     Oldest text / back to the live screen\n");
    printf("  Any other key, or new output, returns to the live screen\n");
    bool psram = false;
    int lines = vterm_scrollback_capacity(&psram);
    printf("  Scrollback: %d lines (%s)\n", lines, psram ? "PSRAM" : "SRAM, no PSRAM detected");
    printf("  In Tera Term, use its own scroll bar (Setup > Window > Scroll buffer)\n");
}

typedef struct {
    const char *name;
    const char *alias;          // another name accepted, or NULL
    const char *summary;
    void      (*show)(void);
} help_topic_t;

static const help_topic_t help_topics[] = {
    { "system",  "sys",    "Version, status, clocks, stress/selftest, date, sched, temp, EEPROM", help_system  },
    { "memory",  "mem",    "peek/poke/dump, register bits, memtest, PSRAM",                help_memory  },
    { "video",   "lcd",    "LCD tests, DVI/HDMI, monitor EDID, show .png (help hdmi)",    help_video   },
    { "audio",   "music",  "Music, WM8960 audio, .wav/.mp3 files, internet radio",        help_audio   },
    { "gpio",    NULL,     "GPIO pins, NES controllers (pad), 7-segment display (seg)",  help_gpio    },
    { "sd",      "files",  "SD card and files (dir, tree, find, copy, del, > file...)",    help_sd      },
    { "usb",     "mouse",  "USB host: keyboard, mouse, thumb drives",                      help_usb     },
    { "shredx",  "desktop", "The desktop: windows, apps, desktop programs (.binx)",       help_gui     },
    { "network", "net",    "Ethernet, ntp; SSH, telnet, FTP, web (HTTPS), cert, login, security", help_network },
    { "games",   "doom",   "Doom and the NES emulator: start, install, controls",          help_games   },
    { "update",  "firmware", "Firmware update: install a new shred OS, roll back",        help_firmware },
    { "console", "keys",   "Line editing keys, command history, HDMI scrollback keys",              help_console },
};
#define HELP_TOPIC_COUNT ((int)(sizeof(help_topics) / sizeof(help_topics[0])))

// For shredx's Help: the topics, to catch each one's text
int console_help_count(void) { return HELP_TOPIC_COUNT; }
void console_help_topic(int i, const char **name, const char **summary) {
    *name = help_topics[i].name;
    *summary = help_topics[i].summary;
}

static void help_overview(void) {
    printf("\n");
    printf("======= shred OS " CURRENT_BUILD_VERSION " Command Console Help =======\n");
    help_heading("Common commands");
    printf("  ver  status  clocks  date  temp  i2cscan  psram  usb  net  hdmi  cls  shredx\n");
    printf("  reboot  shutdown\n");
    help_heading("Help topics: type 'help TOPIC'");
    for (int i = 0; i < HELP_TOPIC_COUNT; i++)
        printf("  " ANSI_BGREEN "%-9s" ANSI_RESET " %s\n", help_topics[i].name, help_topics[i].summary);
    printf("  " ANSI_BGREEN "%-9s" ANSI_RESET " Everything (long; on HDMI, Shift+PgUp scrolls back)\n", "all");
    printf("\n");
}

void print_help(const char *topic) {
    while (topic && *topic == ' ') topic++;
    if (!topic || !*topic) {
        help_overview();
        return;
    }
    if (strcmp(topic, "all") == 0) {
        printf("\n======= shred OS " CURRENT_BUILD_VERSION " Command Console Help =======\n");
        for (int i = 0; i < HELP_TOPIC_COUNT; i++) help_topics[i].show();
        printf("\n");
        return;
    }
    if (strcmp(topic, "hdmi") == 0 || strcmp(topic, "dvi") == 0) topic = "video";   // more names for the video section
    for (int i = 0; i < HELP_TOPIC_COUNT; i++) {
        const help_topic_t *t = &help_topics[i];
        if (strcmp(topic, t->name) == 0 || (t->alias && strcmp(topic, t->alias) == 0)) {
            t->show();
            printf("\n");
            return;
        }
    }
    printf(ANSI_BRED "No help topic '%s'." ANSI_RESET " Topics:", topic);
    for (int i = 0; i < HELP_TOPIC_COUNT; i++) printf(" %s", help_topics[i].name);
    printf(" all\n");
}
