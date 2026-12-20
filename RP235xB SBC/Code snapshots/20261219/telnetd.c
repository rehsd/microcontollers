#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/stdio/driver.h"
#include "pico/critical_section.h"
#include "hardware/sync.h"
#include "console.h"
#include "eeprom.h"
#include "net.h"
#include "pwhash.h"
#include "pwstore.h"
#include "seclog.h"
#include "spibus.h"
#include "w5500.h"
#include "sshd.h"
#include "telnetd.h"

#define SOCK                TELNET_SOCKET
#define OUT_SIZE            4096            // output waiting to go to the chip
#define SEND_CHUNK          1024            // most handed to the chip in one go
#define STALL_MS            8000            // output stuck this long: the client is gone
#define LOGIN_TRIES         3
#define POLL_IDLE_MS        50              // how often to look for a new client
#define POLL_ACTIVE_US      1000            // how often to look for keys from one

// Telnet protocol bytes
#define IAC     255
#define DONT    254
#define DO      253
#define WONT    252
#define WILL    251
#define SB      250
#define SE      240
#define OPT_ECHO        1
#define OPT_SGA         3       // suppress go-ahead: character at a time
#define OPT_LINEMODE    34

typedef enum { ST_OFF, ST_LISTEN, ST_LOGIN, ST_OPEN } state_t;

static state_t  state = ST_OFF;
static uint8_t  peer_ip[4];
static absolute_time_t next_poll, last_input, stall_since;
static bool     stalled = false;

// Output ring buffer. printf can run on either core, so adding to it is
// guarded; only core 0 takes from it (and talks to the W5500).
#ifdef TELNETD_HOST_TEST
#define TELNET_PSRAM
#define TELNET_PSRAM_READY()    true
#else
#include "psramctl.h"
#define TELNET_PSRAM            __uninitialized_psram("telnet")     // internal RAM is scarce
#define TELNET_PSRAM_READY()    psramctl_ready()
#endif
static uint8_t  TELNET_PSRAM out_buf[OUT_SIZE];     // a ring: only the part between tail and head is read
static volatile uint32_t out_head, out_tail;    // head: next free; tail: next to send
static critical_section_t out_lock;
static bool     lock_ready = false;

// Incoming telnet protocol
static enum { RX_DATA, RX_IAC, RX_OPT, RX_SB, RX_SB_IAC } rx_state;
static bool     rx_after_cr;

// Password: a salted hash in the EEPROM (pwstore.c)
static pwstore_t pw = { .name = "Telnet", .tag = { 'T', 'P' }, .addr = TELNET_EEPROM_ADDR, .text_v1 = true };
static char     login_buf[TELNET_PASSWORD_MAX + 1];
static int      login_len, login_tries;
static bool     logout_wanted;

static void drop_client(const char *why);

static const char *peer_text(void) {
    static char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", peer_ip[0], peer_ip[1], peer_ip[2], peer_ip[3]);
    return text;
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

static uint32_t out_used(void) { return (out_head - out_tail) % OUT_SIZE; }

static void out_put(const uint8_t *data, int len) {
    critical_section_enter_blocking(&out_lock);
    for (int i = 0; i < len; i++) {
        uint32_t next = (out_head + 1) % OUT_SIZE;
        if (next == out_tail) break;            // full: the rest is lost
        out_buf[out_head] = data[i];
        out_head = next;
    }
    critical_section_exit(&out_lock);
}

// Is it safe to use the W5500 right now? Not from core 1, not in an interrupt,
// and not in the middle of another driver's transfer on the shared SPI0 bus.
static bool can_use_bus(void) {
    return get_core_num() == 0 && __get_current_exception() == 0 && !spibus_busy();
}

// Give the chip as much waiting output as it will take. True if all of it went.
static bool out_flush(void) {
    while (out_tail != out_head) {
        uint32_t tail = out_tail, head = out_head;
        uint32_t run = head >= tail ? head - tail : OUT_SIZE - tail;    // up to the end of the buffer
        if (run > SEND_CHUNK) run = SEND_CHUNK;
        size_t took = w5500_tcp_send(SOCK, out_buf + tail, run);
        if (took == 0) return false;            // the last send is still going out, or the chip is full
        out_tail = (tail + took) % OUT_SIZE;
        stalled = false;
    }
    stalled = false;
    return true;
}

// For a last message before disconnecting: give it a moment to go out
static void out_flush_wait(void) {
    if (!can_use_bus()) return;
    absolute_time_t limit = make_timeout_time_ms(300);
    while (!out_flush() && !time_reached(limit)) {
        if (w5500_socket_status(SOCK) != W5500_SOCK_ESTABLISHED) break;
        sleep_ms(1);
    }
}

// stdio driver: everything printed for the telnet session arrives here
static void telnet_out_chars(const char *buf, int len) {
    if (state != ST_OPEN) return;
    for (int i = 0; i < len; i++) {
        uint8_t c = (uint8_t)buf[i];
        if (c == IAC) out_put((const uint8_t *)"\xFF", 1);      // 255 in the data is sent twice
        out_put(&c, 1);
        // Nearly full: send some now if it's safe to, waiting briefly for the
        // chip, so long listings aren't cut. (If it isn't safe, or the client
        // has stopped reading, text is lost instead of hanging the console.)
        if (c == '\n' && can_use_bus()) {
            out_flush();                        // a line is complete: start it on its way (doesn't wait)
        } else if (out_used() >= OUT_SIZE - 64 && can_use_bus()) {
            absolute_time_t limit = make_timeout_time_ms(400);
            while (out_used() >= OUT_SIZE / 2 && !time_reached(limit)) {
                if (w5500_socket_status(SOCK) != W5500_SOCK_ESTABLISHED) break;
                out_flush();
            }
        }
    }
}

static stdio_driver_t telnet_driver = {
    .out_chars = telnet_out_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = true,                       // telnet lines end CR LF
#endif
};

// Text straight to the client (before login, when the console isn't attached)
static void say(const char *text) {
    out_put((const uint8_t *)text, (int)strlen(text));
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

static void start_listening(void) {
    if (w5500_present() && w5500_tcp_listen(SOCK, TELNET_PORT)) state = ST_LISTEN;
    // else: no W5500 (yet); the task tries again
}

static void open_console(void) {
    state = ST_OPEN;
    console_session_open(CONSOLE_TELNET, &telnet_driver);
}

static void on_connect(void) {
    w5500_tcp_peer(SOCK, peer_ip, NULL);
    out_head = out_tail = 0;
    rx_state = RX_DATA;
    rx_after_cr = false;
    stalled = false;
    last_input = get_absolute_time();

    // Ask the client for character-at-a-time mode with the board doing the echo
    static const uint8_t hello[] = { IAC, WILL, OPT_ECHO, IAC, WILL, OPT_SGA, IAC, DO, OPT_SGA, IAC, DONT, OPT_LINEMODE };
    out_put(hello, sizeof hello);

    // Every step is announced on the other consoles (HDMI and USB serial).
    // There is always a password: the server doesn't run without one.
    state = ST_LOGIN;
    login_len = 0;
    login_tries = 0;
    console_notify("Telnet: %s connecting, asked for the password\n", peer_text());
    say("shred OS\r\nPassword: ");
}

static void drop_client(const char *why) {
    bool was_open = (state == ST_OPEN);
    state = ST_LISTEN;                          // stops output from here on
    if (was_open) console_session_close(CONSOLE_TELNET);
    w5500_tcp_disconnect(SOCK);
    out_head = out_tail = 0;
    console_notify("Telnet: %s disconnected%s%s\n", peer_text(), why ? ": " : "", why ? why : "");
    start_listening();
}

// A key for the password prompt
static void login_key(uint8_t c) {
    if (c == '\r') {
        login_buf[login_len] = '\0';
        login_len = 0;
        if (pwstore_check(&pw, login_buf)) {
            console_notify("Telnet: %s logged in\n", peer_text());
            seclog(SEC_SIGNIN, "Telnet: %s logged in", peer_text());
            say("\r\n");
            open_console();
        } else {
            login_tries++;
            console_notify(ANSI_YELLOW "Telnet: %s gave a wrong password (attempt %d of %d)" ANSI_RESET "\n",
                           peer_text(), login_tries, LOGIN_TRIES);
            seclog(SEC_FAIL, "Telnet: %s gave a wrong password (attempt %d of %d)", peer_text(), login_tries, LOGIN_TRIES);
            if (login_tries >= LOGIN_TRIES) {
                say("\r\nWrong password.\r\n");
                out_flush_wait();
                drop_client("too many wrong passwords");
            } else {
                say("\r\nWrong password.\r\nPassword: ");
            }
        }
        memset(login_buf, 0, sizeof login_buf);
    } else if (c == '\b' || c == 0x7F) {
        if (login_len > 0) login_len--;
    } else if (c >= 0x20 && c < 0x7F && login_len < TELNET_PASSWORD_MAX) {
        login_buf[login_len++] = (char)c;       // not echoed
    }
}

// One byte from the client: take out the telnet protocol, pass on the keys
static void rx_byte(uint8_t c) {
    switch (rx_state) {
        case RX_IAC:
            if (c == IAC) { rx_state = RX_DATA; break; }        // 255 255 = a real 255: falls to data below
            if (c == SB) rx_state = RX_SB;
            else if (c >= WILL) rx_state = RX_OPT;              // WILL/WONT/DO/DONT + one option byte
            else rx_state = RX_DATA;                            // other commands have no data
            return;
        case RX_OPT:    rx_state = RX_DATA; return;
        case RX_SB:     if (c == IAC) rx_state = RX_SB_IAC; return;
        case RX_SB_IAC: rx_state = (c == SE) ? RX_DATA : RX_SB; return;
        default:
            if (c == IAC) { rx_state = RX_IAC; return; }
            break;
    }
    // Enter arrives as CR LF or CR NUL: keep the CR, drop its partner
    if (rx_after_cr) {
        rx_after_cr = false;
        if (c == '\n' || c == 0) return;
    }
    rx_after_cr = (c == '\r');
    if (c == 0) return;
    if (state == ST_LOGIN) login_key(c);
    else if (state == ST_OPEN) console_session_input(CONSOLE_TELNET, c);
}

static void receive(void) {
    uint8_t buf[64];
    int room = state == ST_OPEN ? console_session_input_room(CONSOLE_TELNET) : (int)sizeof buf;
    if (room <= 0) return;                      // the console hasn't caught up: leave it in the chip
    size_t got = w5500_tcp_recv(SOCK, buf, room < (int)sizeof buf ? (size_t)room : sizeof buf);
    if (got == 0) return;
    last_input = get_absolute_time();
    for (size_t i = 0; i < got && state != ST_LISTEN; i++) rx_byte(buf[i]);
}

static void task(void);

void telnetd_task(void) {
    static bool busy = false;                   // printing from inside the task can lead back here
    if (state == ST_OFF || busy || !can_use_bus()) return;
    if (!time_reached(next_poll)) return;
    busy = true;
    task();
    busy = false;
}

static void task(void) {
    next_poll = state == ST_LISTEN ? make_timeout_time_ms(POLL_IDLE_MS) : make_timeout_time_us(POLL_ACTIVE_US);

    uint8_t st = w5500_socket_status(SOCK);
    if (state == ST_LISTEN) {
        if (console_session_closing(CONSOLE_TELNET)) return;    // the last client's command is still ending
        if (st == W5500_SOCK_ESTABLISHED) on_connect();
        else if (st != W5500_SOCK_LISTEN) start_listening();    // closed (chip reset, failed connect): listen again
        return;
    }

    // A client is connected (logging in, or using the console)
    if (st != W5500_SOCK_ESTABLISHED) { drop_client(st == W5500_SOCK_CLOSE_WAIT ? NULL : "connection lost"); return; }
    receive();
    if (state == ST_LISTEN) return;             // dropped while handling its input
    if (logout_wanted && state == ST_OPEN) {
        logout_wanted = false;
        out_flush_wait();
        drop_client("signed out");
        return;
    }
    if (!out_flush()) {
        if (!stalled) { stalled = true; stall_since = get_absolute_time(); }
        else if (absolute_time_diff_us(stall_since, get_absolute_time()) > STALL_MS * 1000LL) { drop_client("not responding"); return; }
    }
    if (absolute_time_diff_us(last_input, get_absolute_time()) > TELNET_IDLE_MINUTES * 60LL * 1000000LL) {
        say("\r\nIdle too long: disconnecting.\r\n");
        out_flush_wait();
        drop_client("idle");
    }
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void turn_on(void) {
    if (!TELNET_PSRAM_READY()) {
        printf(ANSI_RED "Telnet not started: it keeps its output buffer in PSRAM, which wasn't found" ANSI_RESET "\n");
        return;
    }
    if (sshd_running()) {
        printf(ANSI_YELLOW "Telnet not started: SSH is on, and they share a network socket." ANSI_RESET "\n"
               "SSH is the encrypted way in; 'ssh off' first if you really want telnet.\n");
        return;
    }
    if (!lock_ready) {
        critical_section_init(&out_lock);
        lock_ready = true;
    }
    console_set_input_poll(telnetd_task);       // keys arrive even while a command is busy printing
    pwstore_load(&pw);
    if (!pwhash_selftest()) {
        printf(ANSI_RED "Telnet not started: the password hashing self-test failed" ANSI_RESET "\n");
        return;
    }
    if (!pw.set) {
        printf(ANSI_YELLOW "Telnet not started: it needs a password." ANSI_RESET "\nSet one with 'telnet passwd', then 'telnet on'.\n");
        return;
    }
    if (state == ST_OFF) {
        seclog(SEC_CHANGE, "Telnet server on (not encrypted)");
        state = ST_LISTEN;
        next_poll = get_absolute_time();
        start_listening();
    }
    printf("Telnet server on, port %d%s\n", TELNET_PORT, w5500_present() ? "" : " (no W5500 found yet)");
    printf(ANSI_YELLOW "Warning: telnet isn't secure. The password and everything typed cross the\n"
           "network unencrypted; use it only on a network you trust ('ssh on' is the\n"
           "encrypted way in)." ANSI_RESET "\n");
}

void telnetd_logout(void) { if (state == ST_OPEN) logout_wanted = true; }

void telnetd_stop(const char *why) {
    if (state == ST_OFF) return;
    if (state == ST_LOGIN || state == ST_OPEN) {
        say("\r\nTelnet server turned off: ");
        say(why);
        say(".\r\n");
        out_flush_wait();
        drop_client(why);
    }
    w5500_socket_close(SOCK);
    state = ST_OFF;
    seclog(SEC_CHANGE, "Telnet server off (%s)", why);
}

static void turn_off(void) {
    if (state == ST_OFF) { printf("Telnet server is off\n"); return; }
    if (state == ST_LOGIN || state == ST_OPEN) {
        say("\r\nTelnet server turned off.\r\n");
        out_flush_wait();
        drop_client("server turned off");
    }
    w5500_socket_close(SOCK);
    state = ST_OFF;
    printf("Telnet server off\n");
    seclog(SEC_CHANGE, "Telnet server off");
}

static void status(void) {
    pwstore_load(&pw);
    printf("Telnet server: ");
    switch (state) {
        case ST_OFF:    printf("off ('telnet on' starts it)\n"); break;
        case ST_LISTEN: printf(ANSI_BGREEN "on" ANSI_RESET ", port %d, no client%s\n", TELNET_PORT,
                               net_ready() ? "" : " (the network has no address yet)"); break;
        case ST_LOGIN:  printf(ANSI_BGREEN "on" ANSI_RESET ", %s is at the password prompt\n", peer_text()); break;
        case ST_OPEN:   printf(ANSI_BGREEN "on" ANSI_RESET ", %s logged in\n", peer_text()); break;
    }
    if (!pwhash_selftest()) printf("Password     : " ANSI_RED "hashing self-test failed" ANSI_RESET " (telnet can't be used)\n");
    else if (pw.set) printf("Password     : set (salted hash, %lu iterations)\n", (unsigned long)pw.iterations);
    else printf("Password     : " ANSI_YELLOW "none" ANSI_RESET ": telnet won't start until 'telnet passwd' sets one\n");
    printf("Clients      : one at a time; dropped after %d idle minutes\n", TELNET_IDLE_MINUTES);
    printf("Socket       : W5500 socket %d\n", SOCK);
}

static void usage(void) {
    printf("Usage: telnet            status\n");
    printf("       telnet on         start the server on port %d (needs a password);\n", TELNET_PORT);
    printf("                         put it in \\AUTOEXEC.BAT to start it at power-on\n");
    printf("       telnet off        stop it (a connected client is disconnected)\n");
    printf("       telnet kick       disconnect the client\n");
    printf("       telnet passwd [N] set or remove the password, kept as a salted hash\n");
    printf("                         in the EEPROM; N = hash iterations (default %d)\n", PWSTORE_ITERATIONS);
    printf("Telnet isn't encrypted: use it on a network you trust, or 'ssh on' instead\n");
    printf("(they share a network socket, so only one can be on).\n");
}

// For 'security report'
bool telnetd_running(void) { return state != ST_OFF; }

uint32_t telnetd_iterations(void) {
    pwstore_load(&pw);
    return pw.set ? pw.iterations : 0;
}

// shredx's Settings: set or ("") remove the password; no password, no telnet
int telnetd_set_password(const char *text, char *msg, size_t n) {
    int r = pwstore_set(&pw, text, msg, n);
    if (r == PWSTORE_REMOVED && state != ST_OFF) turn_off();
    return r;
}

bool telnetd_handle(const char *line) {
    if (strncmp(line, "telnet", 6) != 0 || (line[6] != '\0' && line[6] != ' ')) return false;
    const char *arg = line + 6;
    while (*arg == ' ') arg++;
    if (*arg == '\0')                   status();
    else if (strcmp(arg, "on") == 0)    turn_on();
    else if (strcmp(arg, "off") == 0)   turn_off();
    else if (strncmp(arg, "passwd", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *n = arg + 6;
        while (*n == ' ') n++;
        if (pwstore_command(&pw, "telnet", n) && state != ST_OFF) turn_off();   // no password, no telnet
    }
    else if (strcmp(arg, "kick") == 0) {
        if (state != ST_LOGIN && state != ST_OPEN) printf("No client is connected\n");
        else {
            say("\r\nDisconnected by the console.\r\n");
            out_flush_wait();
            drop_client("kicked");
        }
    } else usage();
    return true;
}
