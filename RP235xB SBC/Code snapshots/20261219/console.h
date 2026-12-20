#ifndef CONSOLE_H
#define CONSOLE_H

#include <stdbool.h>
#include <stdint.h>

// ANSI terminal colors
#define ANSI_RESET   "\x1b[0m"
#define ANSI_BOLD    "\x1b[1m"
#define ANSI_RED     "\x1b[31m"
#define ANSI_GREEN   "\x1b[32m"
#define ANSI_YELLOW  "\x1b[33m"
#define ANSI_BLUE    "\x1b[34m"
#define ANSI_MAGENTA "\x1b[35m"
#define ANSI_CYAN    "\x1b[36m"
#define ANSI_WHITE   "\x1b[37m"
#define ANSI_GRAY    "\x1b[38;5;244m"
// Bright variants
#define ANSI_BRED    "\x1b[91m"
#define ANSI_BGREEN  "\x1b[92m"
#define ANSI_BBLUE   "\x1b[94m"
#define ANSI_BYELLOW "\x1b[93m"
#define ANSI_BCYAN   "\x1b[96m"

#define CURRENT_BUILD_VERSION "v0.23"

// Line-based command console with four sessions:
//   CONSOLE_SERIAL: Tera Term over USB serial (stdio_usb)
//   CONSOLE_LOCAL:  USB keyboard in, HDMI text console (vterm.c) out (in
//                   shredx, the Terminal window shows it)
//   CONSOLE_TELNET: a telnet or SSH console client on the network (telnetd.c,
//                   sshd.c), while one is signed in
//   CONSOLE_WEB:    the web page's Console tab (webcon.c), while a browser has it open
// Each session has its own line editor and history. A command's output goes
// only to the session that typed it (stdio_filter_driver); anything printed
// outside a command (start-up, keyboard plugged in, ...) goes to every
// session. Commands run one at a time; other sessions' keys wait their turn.

#include "pico/stdio.h"

#define CONSOLE_SERIAL      0
#define CONSOLE_LOCAL       1
#define CONSOLE_TELNET      2
#define CONSOLE_WEB         3
#define CONSOLE_SESSIONS    4

typedef void (*console_line_handler_t)(const char *line);

// Call once after stdio_init_all(). The handler is called with each
// completed line (NUL-terminated, without the line ending).
void console_init(console_line_handler_t handler);

// Where a session's output goes (the local session needs the HDMI console's
// stdio driver; until then its keys are ignored)
void console_set_output(int session, stdio_driver_t *drv);

// Call regularly from the main loop. Drains both sessions' queued characters,
// handles echo/backspace/history, and calls the line handler on Return.
void console_poll(void);

// Prompt: shown after each command; messages that print by themselves erase
// it and console_poll() shows it again. The source gives the folder to show
// ("/docs"), or NULL for a plain "> ".
typedef const char *(*console_prompt_fn)(void);
void console_set_prompt_source(console_prompt_fn fn);
void console_prompt_all(void);          // first prompt, at the end of start-up

// Raw mode for full-screen programs (the editor), from inside a command:
// begin (false if there's no terminal), write straight to the terminal, read
// keys one byte at a time, end. Messages that would print meanwhile are held
// back and shown at the end. The idle hook keeps background work running
// while waiting for keys.
void console_set_idle_hook(void (*fn)(void));
bool console_raw_begin(void);
void console_raw_write(const char *buf, int len);
int  console_raw_getc(int timeout_ms);      // -1 = none within the timeout (timeout -1: wait)
bool console_raw_pending(void);           // keys waiting to be read
int  console_raw_session(void);             // the session in raw mode (CONSOLE_*), or -1
void console_raw_end(void);

// A key from the USB keyboard, for the local session (safe from either core)
void console_input_char(uint8_t ch);

// Sessions whose terminal comes and goes (telnet, SSH, the web console): open with the output
// driver when a client has logged in (shows the banner and a prompt), feed its
// keys in, close when it leaves. If the client leaves while one of its
// commands is running, the command is fed "quit" keys until it ends.
void console_session_open(int session, stdio_driver_t *drv);
void console_session_close(int session);
bool console_session_input(int session, uint8_t ch);    // false if its queue is full
int  console_session_input_room(int session);           // keys the queue can still take
bool console_session_closing(int session);              // closed, but its last command hasn't ended yet

// A message for every console (HDMI, USB serial, telnet or SSH, web), even while one of
// them is running a command. Like printf.
void console_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// The same, written straight to each console's terminal (past stdio's driver
// settings; a locked one shows it on its lock screen): notices the person at
// the board must not miss, such as remote control of the screen
void console_alert(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Called from console_key_pressed(), so input that has to be fetched (telnet)
// arrives even while a command is busy printing
void console_set_input_poll(void (*fn)(void));

// Run one command line as if typed, with no session: output goes to every
// console. For AUTOEXEC.BAT and other batch files.
void console_run_line(const char *line);

// What commands print, into buf (ANSI colors taken out) instead of to the
// consoles, until console_capture_end() (which returns the length). For
// shredx's Settings: it runs 'telnet on' and shows the answer. Messages for
// every console (console_notify) still go out as usual. Not nested.
void   console_capture_begin(char *buf, size_t size);
size_t console_capture_end(void);

// True while a command's output is going to a file ('command > file'); the
// redirection itself is handled in console.c, the file in fs.c
bool console_redirected(void);

// The session whose command is running (CONSOLE_*), or -1
int console_current_session(void);

// True if a key was pressed in the session running the current command
// (either session when no command is running); the keys are discarded
bool console_key_pressed(void);

void print_banner(void);

// Locking the local consoles (login.c decides when). A locked session's
// output is off and its screen shows only a password prompt; its keys go to
// that prompt. console_lock's 'why' is a line shown above it (or NULL).
void console_lock(int session, const char *why);
void console_unlock(int session);
bool console_is_locked(int session);
void console_busy_task(void);           // background jobs: tell other consoles that type what is running
int  console_help_count(void);                             // (shredx Help) the topics
void console_help_topic(int i, const char **name, const char **summary);
bool console_busy_info(char *cmd, size_t n, int *session);   // the command running, and where (Task Manager)
const char *console_session_name(int session);              // "the HDMI console", ...
void console_interrupt(int session);                        // a Ctrl+C into that session's keys
void console_touch(int session);         // activity other than its keys (shredx): resets the idle lock

// 'help' (topic list), 'help TOPIC' or 'help all'. topic may be NULL or empty.
void print_help(const char *topic);


#endif // CONSOLE_H
