#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "console.h"

#define RX_QUEUE_LEN 128
#define LINE_MAX     64

static queue_t rx_queue;
static char line_buf[LINE_MAX];
static size_t line_len = 0;
static console_line_handler_t line_handler = NULL;

// ---- Command history (up/down arrows) ----
#define HISTORY_LEN 8

static char history[HISTORY_LEN][LINE_MAX];
static int  history_count = 0;      // entries stored (up to HISTORY_LEN)
static int  history_head  = 0;      // slot the next entry goes into
static int  history_pos   = -1;     // -1 = new line; 0 = newest, 1 = one older, ...

// Escape-sequence state for arrow keys (ESC [ A = up, ESC [ B = down)
static enum { ESC_NONE, ESC_START, ESC_CSI } esc_state = ESC_NONE;

// Runs in interrupt context: keep it short, no printf.
static void usb_rx_callback(void *param) {
    (void)param;
    int c;
    while ((c = getchar_timeout_us(0)) >= 0) {
        uint8_t ch = (uint8_t)c;
        queue_try_add(&rx_queue, &ch);   // drops the byte if the queue is full
    }
}

static void history_add(const char *line) {
    if (line[0] == '\0') return;                            // skip empty lines
    int newest = (history_head + HISTORY_LEN - 1) % HISTORY_LEN;
    if (history_count > 0 && strcmp(history[newest], line) == 0) return;   // skip repeats
    strncpy(history[history_head], line, LINE_MAX - 1);
    history[history_head][LINE_MAX - 1] = '\0';
    history_head = (history_head + 1) % HISTORY_LEN;
    if (history_count < HISTORY_LEN) history_count++;
}

// Erase what's been typed and show 'text' as the current line instead
static void replace_line(const char *text) {
    while (line_len > 0) {
        printf("\b \b");
        line_len--;
    }
    strncpy(line_buf, text, LINE_MAX - 1);
    line_buf[LINE_MAX - 1] = '\0';
    line_len = strlen(line_buf);
    printf("%s", line_buf);
}

static const char *history_entry(int pos) {
    return history[(history_head - 1 - pos + 2 * HISTORY_LEN) % HISTORY_LEN];
}

// Up arrow: step back to an older command
static void history_up(void) {
    if (history_pos + 1 >= history_count) return;           // already at the oldest
    history_pos++;
    replace_line(history_entry(history_pos));
}

// Down arrow: step forward to a newer command; past the newest gives an empty line
static void history_down(void) {
    if (history_pos < 0) return;                            // already on a new line
    history_pos--;
    replace_line(history_pos < 0 ? "" : history_entry(history_pos));
}

static void process_char(uint8_t ch) {
    // Arrow keys arrive as escape sequences: ESC [ A (up), ESC [ B (down), ...
    if (esc_state == ESC_START) {
        esc_state = (ch == '[' || ch == 'O') ? ESC_CSI : ESC_NONE;
        return;
    }
    if (esc_state == ESC_CSI) {
        if ((ch >= '0' && ch <= '9') || ch == ';') return;  // skip any parameters
        esc_state = ESC_NONE;
        if (ch == 'A')      history_up();
        else if (ch == 'B') history_down();
        return;                                             // left/right/etc. ignored
    }
    if (ch == 0x1B) {
        esc_state = ESC_START;
        return;
    }

    if (ch == '\r' || ch == '\n') {
        if (line_len == 0 && ch == '\n') return;   // swallow the \n of a \r\n pair
        printf("\n");
        line_buf[line_len] = '\0';
        history_add(line_buf);                      // remember it for the up arrow
        history_pos = -1;                           // back to a fresh line
        if (line_handler) line_handler(line_buf);
        line_len = 0;
    } else if (ch == '\b' || ch == 0x7F) {          // backspace / DEL
        if (line_len > 0) {
            line_len--;
            printf("\b \b");
        }
    } else if (ch >= 0x20 && ch < 0x7F) {           // printable characters only
        if (line_len < LINE_MAX - 1) {
            line_buf[line_len++] = (char)ch;
            putchar(ch);                            // echo
        }
    }
}

void console_init(console_line_handler_t handler) {
    line_handler = handler;
    queue_init(&rx_queue, sizeof(uint8_t), RX_QUEUE_LEN);   // before registering the callback
    stdio_set_chars_available_callback(usb_rx_callback, NULL);
}

void console_poll(void) {
    uint8_t ch;
    while (queue_try_remove(&rx_queue, &ch)) {
        process_char(ch);
    }
}

bool console_key_pressed(void) {
    uint8_t ch;
    bool any = false;
    while (queue_try_remove(&rx_queue, &ch)) {
        any = true;                     // discard it; any key counts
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

void print_help(void) {
    printf("\n");
    printf("======= shred OS " CURRENT_BUILD_VERSION " Command Console Help =======\n");

    printf("\n" ANSI_CYAN " System" ANSI_RESET "\n");
    printf("  ver           Show version and build date/time\n");
    printf("  status N      Show system status: 0 = terminal (default), 1 = live on LCD\n");
    printf("  clocks        Show all clocks: configured vs. measured, PLL settings\n");    
    printf("  stress N      Run a stress test for N seconds (1-600, default 30)\n");
    printf("  selftest      Full system test for regression (selftest quick | loop [N])\n");    
    printf("  i2cscan       List devices on the I2C bus\n");
    printf("  date          Show date/time (date set YYYY-MM-DD HH:MM[:SS])\n");
    printf("  temp          Show MCU and ambient (RTC) temperatures\n");    
    printf("  eeread ...    Read EEPROM (eeread ADDR [LEN])\n");
    printf("  eewrite ...   Write EEPROM (eewrite ADDR BYTES...)\n");
    printf("  " ANSI_BGREEN "eeprom" ANSI_RESET "        EEPROM command details\n");    
    printf("  reboot        Restart the system\n");
    printf("  help, ?       Show this list\n");

    printf("\n" ANSI_CYAN " Music" ANSI_RESET "\n");
    printf("  mute          Silence the music (stops it mid-play)\n");
    printf("  unmute        Start the music\n");
    printf("  audio ...     WM8960 audio: tone, demo song, volume (type 'audio')\n");

    printf("\n" ANSI_CYAN " LCD/OLED/DVI/HDMI" ANSI_RESET "\n");
    printf("  lcdtest N     Run LCD test N (default 1):\n");
    printf("                  1 = test pattern, 2 = starfield, 3 = matrix rain\n");
    printf("  " ANSI_BGREEN "video" ANSI_RESET "            Video (DVI/HDMI) output (type 'video')\n");

    printf("\n" ANSI_CYAN " GPIO" ANSI_RESET "\n");
    printf("  gpio ...      GPIO control (type 'gpio help')\n");

    printf("\n" ANSI_CYAN " SD card" ANSI_RESET "\n");
    printf("  sdread ...    Read a sector (sdread SECTOR [LEN])\n");
    printf("  sdwrite ...   Write bytes into a sector (sdwrite SECTOR OFFSET BYTES...)\n");
    printf("  sdbench [MB]  Read speed test (default 2 MB, reads only)\n");
    printf("  sdinit        Detect/initialize the card (after inserting one)\n");
    printf("  " ANSI_BGREEN "sd" ANSI_RESET "            SD card details and help\n");

    printf("\n" ANSI_CYAN " Memory and registers" ANSI_RESET "  (type 'mem' for details)\n");
    printf("  peek ...      Read memory/register words\n");
    printf("  poke ...      Write a memory/register word\n");
    printf("  dump ...      Hex dump of memory\n");
    printf("  setbits ...   Set bits in a register\n");
    printf("  clrbits ...   Clear bits in a register\n");
    printf("  " ANSI_BGREEN "mem" ANSI_RESET "           Memory command details and accessible regions\n");
    printf("  memtest ...   Test memory: memtest [KB] [P]  (free SRAM)\n");
    printf("                             memtest psram [KB] [P]  (PSRAM, if detected)\n");
    printf("  psram         PSRAM status: size, clock, addresses\n");    
    printf("\n");
}
