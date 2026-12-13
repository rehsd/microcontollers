#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "pico/stdio_usb.h"
#include "pico/stdio/driver.h"
#include "console.h"
#include "vterm.h"

#define RX_QUEUE_LEN 512                // room for text pasted into the editor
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

// Prompt: "/folder> " (the SD card's current folder, from main.c's source) or "> "
static console_prompt_fn prompt_source = NULL;
static bool prompt_shown[CONSOLE_SESSIONS];     // a prompt is the last thing on that screen
static volatile bool need_reprompt = false;     // a message erased the prompts: show them again
static session_t *current = NULL;   // session whose input is being handled (its command, if any)
static console_line_handler_t line_handler = NULL;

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
    const char *path = prompt_source ? prompt_source() : NULL;
    if (path && path[0]) {
        size_t n = strlen(path);
        if (n > PROMPT_PATH_MAX) printf(ANSI_CYAN "...%s" ANSI_RESET "> ", path + n - (PROMPT_PATH_MAX - 3));
        else                     printf(ANSI_CYAN "%s" ANSI_RESET "> ", path);
    } else {
        printf("> ");
    }
    if (s->len) printf("%.*s", (int)s->len, s->line);    // what had been typed, if anything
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
    for (int i = 0; i < n; i++) stdio_set_driver_enabled(outs[i], true);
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
static void (*idle_hook)(void) = NULL;

static void hold_out_chars(const char *buf, int len) {
    for (int i = 0; i < len; i++) {
        if (held_len < HELD_MAX - 1) held[held_len++] = buf[i];
        else held_lost = true;
    }
}
static stdio_driver_t hold_driver = { .out_chars = hold_out_chars };

void console_set_idle_hook(void (*fn)(void)) { idle_hook = fn; }

bool console_raw_begin(void) {
    if (!current || !current->out) return false;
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
    absolute_time_t end = timeout_ms < 0 ? at_the_end_of_time : make_timeout_time_ms((uint32_t)timeout_ms);
    uint32_t next_idle = 0;
    for (;;) {
        uint8_t ch;
        if (queue_try_remove(&current->rx, &ch)) return ch;
        if (time_reached(end)) return -1;
        uint32_t now = time_us_32();
        if (idle_hook && (int32_t)(now - next_idle) >= 0) {
            idle_hook();
            next_idle = now + 5000;
        }
        sleep_us(200);
    }
}

bool console_raw_pending(void) { return current && !queue_is_empty(&current->rx); }

int console_raw_session(void) { return current ? (int)(current - sessions) : -1; }

void console_raw_end(void) {
    stdio_set_driver_enabled(&hold_driver, false);
    if (held_len > 0) {                         // what arrived meanwhile, to every console as usual
        stdio_filter_driver(NULL);
        held[held_len] = '\0';
        printf("%s", held);
        if (held_lost) printf("(more messages were lost)\n");
        fflush(stdout);
        held_len = 0;
    }
    stdio_filter_driver(current ? current->out : NULL);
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
        prompt_shown[s - sessions] = false;
        if (line_handler) {
            char cmd[LINE_MAX];
            strcpy(cmd, s->line);                   // the handler may take a while; keep a copy
            line_handler(cmd);
        }
        print_prompt(s);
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
    watcher_first();
}

void console_set_output(int session, stdio_driver_t *drv) {
    if (session >= 0 && session < CONSOLE_SESSIONS) sessions[session].out = drv;
    watcher_first();
}

// Keys from the USB keyboard (core 1). The queue is safe to use from either
// core; characters before console_init() are dropped.
void console_input_char(uint8_t ch) {
    session_t *s = &sessions[CONSOLE_LOCAL];
    if (s->ready) queue_try_add(&s->rx, &ch);
}

void console_poll(void) {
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
    printf("  video test 3  Motion test with Ode to Joy as HDMI audio\n");
    printf("  hdmi          Monitor status: hot-plug, signal type, monitor name\n");
    printf("  hdmi edid     The monitor's EDID, decoded ('hdmi edid raw' for hex)\n");
    printf("  hdmi read     Read the EDID again\n");
    printf("  hdmi mode M   Signal type: dvi, hdmi, or auto (HDMI if the EDID lists it)\n");
    printf("  show FILE     Show a .png picture from the SD card on HDMI (any key returns)\n");
    printf("  show lcd FILE The same on the LCD (16-bit color)\n");
}

static void help_audio(void) {
    help_heading("Music and audio");
    printf("  mute          Silence the music (stops it mid-play)\n");
    printf("  unmute        Start the music\n");
    printf("  audio ...     WM8960 audio: tone, demo song, volume (type 'audio')\n");
    printf("  play FILE     Play a .wav or .mp3 file from the SD card (in the background)\n");
    printf("  play          What's playing: position, format, buffer\n");
    printf("  pause         Pause / resume\n");
    printf("  stop          Stop playing ('audio vol N' sets the volume)\n");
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
    printf("  ls [PATH]     List a folder (also dir)\n");
    printf("  cd [PATH]     Change folder (cd alone: the top); pwd shows the current one\n");
    printf("  cat FILE      Show a text file (also type; any key stops)\n");
    printf("  write F TEXT  Create or replace file F with a line of text\n");
    printf("  append F TEXT Add a line of text to file F\n");
    printf("  mkdir DIR     Make a folder\n");
    printf("  rm PATH       Delete a file or an empty folder (also del)\n");
    printf("  mv OLD NEW    Rename or move (also ren)\n");
    printf("  cp SRC DST    Copy a file (also copy; DST must not exist)\n");
    printf("  edit FILE     Text editor (^S save, ^X exit, ^F find, ^G go to line)\n");
    printf("  df            Volume type, label, size and free space\n");
    printf("  fsbench [KB]  File write/read speed test (default 1024 KB)\n");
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

static void help_games(void) {
    help_heading("Doom (a separate firmware image in flash)");
    printf("  doom          Start Doom (the board restarts into it)\n");
    printf("  doom info     Flash layout, and whether Doom and its WAD are installed\n");
    printf("  Install       Copy doom_shred.uf2 to the board in BOOTSEL mode\n");
    printf("  Controls      Arrows move/turn, Ctrl fire, Space use/open, Shift run,\n");
    printf("                Alt+arrows or , . strafe, Esc menu\n");
    printf("  Leaving       Quit from Doom's menu, then type EXIT at the prompt\n");
    printf("                (DOOM plays again); a reset also returns to shred OS\n");
    help_heading("NES emulator (a separate firmware image in flash)");
    printf("  nes           Start the emulator; it lists the games in \\NES on the SD card\n");
    printf("  nes info      Flash layout, whether it's installed, how many ROMs are in \\NES\n");
    printf("  Install       Copy piconesPlus_shred.uf2 to the board in BOOTSEL mode\n");
    printf("  Games         .nes files in \\NES (the card's root if there's no \\NES)\n");
    printf("  Controls      NES pads (GPIO40-43) or USB keyboard: arrows, Z = A, X = B,\n");
    printf("                A = Select, S = Start\n");
    printf("  Settings      SELECT in the game list; SELECT + START during a game\n");
    printf("  Leaving       Settings > Return to boot loader; a reset also returns\n");
    printf("                to shred OS\n");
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
    { "video",   "lcd",    "LCD tests, DVI/HDMI, monitor EDID, show .png (help hdmi)",    help_video   },
    { "audio",   "music",  "Music, WM8960 audio, playing .wav/.mp3 files",                help_audio   },
    { "gpio",    NULL,     "GPIO pins, NES controllers (pad), 7-segment display (seg)",  help_gpio    },
    { "sd",      "files",  "SD card and files (ls, cd, cat, write, cp, rm, df...)",        help_sd      },
    { "usb",     NULL,     "USB host (keyboard)",                                          help_usb     },
    { "network", "net",    "Ethernet (W5500): address, DHCP, ping",                        help_network },
    { "games",   "doom",   "Doom and the NES emulator: start, install, controls",          help_games   },
    { "console", "keys",   "Command history, clearing, HDMI scrollback keys",              help_console },
};
#define HELP_TOPIC_COUNT ((int)(sizeof(help_topics) / sizeof(help_topics[0])))

static void help_overview(void) {
    printf("\n");
    printf("======= shred OS " CURRENT_BUILD_VERSION " Command Console Help =======\n");
    help_heading("Common commands");
    printf("  ver  status  clocks  date  temp  i2cscan  psram  usb  net  hdmi  cls  reboot\n");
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
