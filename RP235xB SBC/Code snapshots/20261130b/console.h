#ifndef CONSOLE_H
#define CONSOLE_H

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

#define CURRENT_BUILD_VERSION "v0.04"

// Line-based command console over USB serial (stdio_usb).
// Characters are captured from the USB RX callback (interrupt context),
// queued, and assembled into lines in normal context by console_poll().

typedef void (*console_line_handler_t)(const char *line);

// Call once after stdio_init_all(). The handler is called with each
// completed line (NUL-terminated, without the line ending).
void console_init(console_line_handler_t handler);

// Call regularly from the main loop. Drains queued characters, handles
// echo/backspace, and calls the line handler when Return is pressed.
void console_poll(void);

bool console_key_pressed(void);

void print_banner(void);

void print_help(void);


#endif // CONSOLE_H
