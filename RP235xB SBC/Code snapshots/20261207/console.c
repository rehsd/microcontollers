#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "pico/stdio_usb.h"
#include "console.h"
#include "vterm.h"

#define RX_QUEUE_LEN 128
#define LINE_MAX     64
#define HISTORY_LEN  8

// One console session per terminal. Each has its own input queue, line
// editor, history and output: the serial session talks to Tera Term over USB;
// the local session takes the USB keyboard and prints on the HDMI console.
typedef struct {
    queue_t         rx;
    volatile bool   ready;
    char            line[LINE_MAX];
    size_t          len;
    char            history[HISTORY_LEN][LINE_MAX];
    int             hist_count;     // entries stored (up to HISTORY_LEN)
    int             hist_head;      // slot the next entry goes into
    int             hist_pos;       // -1 = new line; 0 = newest, 1 = one older, ...
    enum { ESC_NONE, ESC_START, ESC_CSI } esc;  // arrow keys: ESC [ A / ESC [ B
    stdio_driver_t *out;            // where this session's output goes (NULL = everywhere)
} session_t;

static session_t sessions[CONSOLE_SESSIONS];
static session_t *current = NULL;   // session whose input is being handled (its command, if any)
static console_line_handler_t line_handler = NULL;

// Point stdio at a session's output (NULL = all outputs)
static void route_output(stdio_driver_t *drv) {
    fflush(stdout);
    stdio_filter_driver(drv);
}

// Runs in interrupt context: keep it short, no printf.
static void usb_rx_callback(void *param) {
    (void)param;
    int c;
    while ((c = getchar_timeout_us(0)) >= 0) {
        uint8_t ch = (uint8_t)c;
        queue_try_add(&sessions[CONSOLE_SERIAL].rx, &ch);   // drops the byte if the queue is full
    }
}

static void history_add(session_t *s, const char *line) {
    if (line[0] == '\0') return;                            // skip empty lines
    int newest = (s->hist_head + HISTORY_LEN - 1) % HISTORY_LEN;
    if (s->hist_count > 0 && strcmp(s->history[newest], line) == 0) return;   // skip repeats
    strncpy(s->history[s->hist_head], line, LINE_MAX - 1);
    s->history[s->hist_head][LINE_MAX - 1] = '\0';
    s->hist_head = (s->hist_head + 1) % HISTORY_LEN;
    if (s->hist_count < HISTORY_LEN) s->hist_count++;
}

// Erase what's been typed and show 'text' as the current line instead
static void replace_line(session_t *s, const char *text) {
    while (s->len > 0) {
        printf("\b \b");
        s->len--;
    }
    strncpy(s->line, text, LINE_MAX - 1);
    s->line[LINE_MAX - 1] = '\0';
    s->len = strlen(s->line);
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

static void process_char(session_t *s, uint8_t ch) {
    // Arrow keys arrive as escape sequences: ESC [ A (up), ESC [ B (down), ...
    if (s->esc == ESC_START) {
        s->esc = (ch == '[' || ch == 'O') ? ESC_CSI : ESC_NONE;
        return;
    }
    if (s->esc == ESC_CSI) {
        if ((ch >= '0' && ch <= '9') || ch == ';') return;  // skip any parameters
        s->esc = ESC_NONE;
        if (ch == 'A')      history_up(s);
        else if (ch == 'B') history_down(s);
        return;                                             // left/right/etc. ignored
    }
    if (ch == 0x1B) {
        s->esc = ESC_START;
        return;
    }

    if (ch == '\r' || ch == '\n') {
        if (s->len == 0 && ch == '\n') return;    // swallow the \n of a \r\n pair
        printf("\n");
        s->line[s->len] = '\0';
        history_add(s, s->line);                    // remember it for the up arrow
        s->hist_pos = -1;                           // back to a fresh line
        s->len = 0;
        if (line_handler) {
            char cmd[LINE_MAX];
            strcpy(cmd, s->line);                   // the handler may take a while; keep a copy
            line_handler(cmd);
        }
    } else if (ch == '\b' || ch == 0x7F) {         // backspace / DEL
        if (s->len > 0) {
            s->len--;
            printf("\b \b");
        }
    } else if (ch >= 0x20 && ch < 0x7F) {           // printable characters only
        if (s->len < LINE_MAX - 1) {
            s->line[s->len++] = (char)ch;
            putchar(ch);                            // echo
        }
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
}

void console_set_output(int session, stdio_driver_t *drv) {
    if (session >= 0 && session < CONSOLE_SESSIONS) sessions[session].out = drv;
}

// Keys from the USB keyboard (core 1). The queue is safe to use from either
// core; characters before console_init() are dropped.
void console_input_char(uint8_t ch) {
    session_t *s = &sessions[CONSOLE_LOCAL];
    if (s->ready) queue_try_add(&s->rx, &ch);
}

void console_poll(void) {
    if (current) return;                    // a command is running (it called back in here)
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->ready) continue;
        uint8_t ch;
        while (queue_try_remove(&s->rx, &ch)) {
            if (i == CONSOLE_LOCAL && !s->out) continue;    // no HDMI console yet: drop keys
            current = s;
            route_output(s->out);           // echo and command output go to this session only
            process_char(s, ch);
            route_output(NULL);
            current = NULL;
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
    for (int i = 0; i < CONSOLE_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->ready || (current && s != current)) continue;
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
    printf("  temp          Show MCU and ambient (RTC) temperatures\n");
    printf("  eeread ...    Read EEPROM (eeread ADDR [LEN])\n");
    printf("  eewrite ...   Write EEPROM (eewrite ADDR BYTES...)\n");
    printf("  " ANSI_BGREEN "eeprom" ANSI_RESET "        EEPROM command details\n");
    printf("  reboot        Restart the system\n");
}

static void help_memory(void) {
    help_heading("Memory and registers");
    printf("  peek ...      Read memory/register words\n");
    printf("  poke ...      Write a memory/register word\n");
    printf("  dump ...      Hex dump of memory\n");
    printf("  setbits ...   Set bits in a register\n");
    printf("  clrbits ...   Clear bits in a register\n");
    printf("  " ANSI_BGREEN "mem" ANSI_RESET "           Memory command details and accessible regions\n");
    printf("  memtest ...   Test memory: memtest [KB] [P]  (free SRAM)\n");
    printf("                             memtest psram [KB] [P]  (PSRAM, if detected)\n");
    printf("  psram         PSRAM status: size, clock, addresses\n");
}

static void help_video(void) {
    help_heading("LCD/OLED/DVI/HDMI");
    printf("  lcdtest N     Run LCD test N (default 1):\n");
    printf("                  1 = test pattern, 2 = starfield, 3 = matrix rain\n");
    printf("  " ANSI_BGREEN "video" ANSI_RESET "         Video (DVI/HDMI) output details and tests\n");
}

static void help_audio(void) {
    help_heading("Music and audio");
    printf("  mute          Silence the music (stops it mid-play)\n");
    printf("  unmute        Start the music\n");
    printf("  audio ...     WM8960 audio: tone, demo song, volume (type 'audio')\n");
}

static void help_gpio(void) {
    help_heading("GPIO");
    printf("  gpio ...      GPIO control (type 'gpio help')\n");
}

static void help_sd(void) {
    help_heading("SD card");
    printf("  sdread ...    Read a sector (sdread SECTOR [LEN])\n");
    printf("  sdwrite ...   Write bytes into a sector (sdwrite SECTOR OFFSET BYTES...)\n");
    printf("  sdbench [MB]  Read speed test (default 2 MB, reads only)\n");
    printf("  sdinit        Detect/initialize the card (after inserting one)\n");
    printf("  " ANSI_BGREEN "sd" ANSI_RESET "            SD card details and help\n");
}

static void help_usb(void) {
    help_heading("USB");
    printf("  usb           USB host (keyboard) status and connected devices\n");
}

static void help_network(void) {
    help_heading("Network (W5500 Ethernet)");
    printf("  net           Status: link, address, gateway, DNS\n");
    printf("  net dhcp      Get an address from DHCP (the start-up default)\n");
    printf("  net ip ...    Static address: net ip ADDR[/BITS] [MASK [GATEWAY [DNS]]]\n");
    printf("  net reset     Reset the W5500 and set it up again\n");
    printf("  ping HOST [N] Ping an address or name (default 4; any key stops)\n");
}

static void help_console(void) {
    help_heading("Console (Tera Term and the HDMI screen)");
    printf("  help, ?       Topics; 'help TOPIC' for one section, 'help all' for everything\n");
    printf("  cls, clear    Clear this console's screen\n");
    printf("  Up / Down     Previous / next command (%d remembered per console)\n", HISTORY_LEN);
    printf("  Backspace     Delete the last character\n");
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
    { "system",  "sys",    "Version, status, clocks, stress/selftest, date, temp, EEPROM", help_system  },
    { "memory",  "mem",    "peek/poke/dump, register bits, memtest, PSRAM",                help_memory  },
    { "video",   "lcd",    "LCD tests and DVI/HDMI output",                                help_video   },
    { "audio",   "music",  "Music and WM8960 audio",                                       help_audio   },
    { "gpio",    NULL,     "GPIO pins and control",                                        help_gpio    },
    { "sd",      NULL,     "SD card",                                                      help_sd      },
    { "usb",     NULL,     "USB host (keyboard)",                                          help_usb     },
    { "network", "net",    "Ethernet (W5500): address, DHCP, ping",                        help_network },
    { "console", "keys",   "Command history, clearing, HDMI scrollback keys",              help_console },
};
#define HELP_TOPIC_COUNT ((int)(sizeof(help_topics) / sizeof(help_topics[0])))

static void help_overview(void) {
    printf("\n");
    printf("======= shred OS " CURRENT_BUILD_VERSION " Command Console Help =======\n");
    help_heading("Common commands");
    printf("  ver  status  clocks  date  temp  i2cscan  psram  usb  cls  reboot\n");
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
