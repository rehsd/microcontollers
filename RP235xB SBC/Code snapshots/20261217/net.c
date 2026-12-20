#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "hardware/spi.h"
#include "console.h"
#include "gpioctl.h"
#include "spibus.h"
#include "w5500.h"
#include "net.h"
#include "settings.h"
#include "ff.h"
#include "fs.h"
#include "httpd.h"
#include "sshd.h"

// W5500 sockets used here
#define SOCK_DHCP           0
#define SOCK_PING           1
#define SOCK_DNS            1           // the same socket: ping, DNS and NTP only run inside a command, one at a time

#define DHCP_CLIENT_PORT    68
#define DHCP_SERVER_PORT    67
#define DHCP_RETRY_MS       4000        // resend DISCOVER / REQUEST after this long
#define DHCP_RENEW_RETRY_MS 30000       // while renewing, resend this often
#define DHCP_NOTICE_TRIES   3           // say "still trying" after this many DISCOVERs
#define DHCP_HOSTNAME       "shred"

#define LINK_CHECK_MS       250
#define PING_ID             0x5348      // "SH"
#define PING_DATA_LEN       32
#define PING_TIMEOUT_MS     1000
#define DNS_TIMEOUT_MS      3000

// The saved address: 'net ip' and 'net dhcp' write it, start-up reads it
#define NET_FILE            CONFIG_DIR "/NETWORK.CFG"
#define NET_SHOWN           "\\CONFIG\\NETWORK.CFG"

// DHCP message types
#define DHCPDISCOVER        1
#define DHCPOFFER           2
#define DHCPREQUEST         3
#define DHCPACK             5
#define DHCPNAK             6

typedef enum {
    DHCP_OFF,           // static address
    DHCP_WAIT_LINK,     // no cable yet
    DHCP_DISCOVER,      // looking for a server
    DHCP_REQUEST,       // asked for the offered address
    DHCP_BOUND,         // have an address
    DHCP_RENEW,         // asking the server to extend the lease
} dhcp_state_t;

static const char *const dhcp_state_name[] = {
    "static", "DHCP, waiting for the link", "DHCP, looking for a server",
    "DHCP, requesting an address", "DHCP", "DHCP, renewing",
};

static bool     started = false;            // net_init ran and found the chip
static uint8_t  mac[6];
static uint8_t  my_ip[4], my_mask[4], my_gw[4], my_dns[4];
static bool     link_up = false;
static absolute_time_t next_link_check;
// After a reset the chip takes a second or two to agree a speed with the
// switch, and the link reads "down" meanwhile. Until this long has passed, a
// link that is down is reported as "checking", not as a missing cable.
#define LINK_SETTLE_MS  5000
static bool     link_settling = false;
static absolute_time_t link_settle_until;

// DHCP
static dhcp_state_t dhcp = DHCP_WAIT_LINK;
static uint32_t dhcp_xid;
static uint8_t  dhcp_offer_ip[4], dhcp_server[4];
static uint32_t dhcp_lease_s;
static absolute_time_t dhcp_deadline;       // resend / give-up time for the current state
static absolute_time_t dhcp_t1, dhcp_expires;
static int      dhcp_tries;
static bool     dhcp_noticed;               // "still trying" already printed

static uint32_t rng_state;

// A change typed over telnet or the web console waits a moment, so the
// command's last lines reach that session before its address goes away
#define PENDING_MS          750
enum { PENDING_NONE, PENDING_STATIC, PENDING_DHCP };
static int      pending;
static absolute_time_t pending_at;
static uint8_t  pending_ip[4], pending_mask[4], pending_gw[4], pending_dns[4];
static void set_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4], const uint8_t dns[4]);

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static uint32_t rand32(void) {                  // xorshift32
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

// Dotted address text; four rotating buffers so several fit in one printf
static const char *ipstr(const uint8_t ip[4]) {
    static char buf[4][16];
    static int k = 0;
    k = (k + 1) & 3;
    snprintf(buf[k], sizeof buf[k], "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return buf[k];
}

static bool parse_ip(const char *s, uint8_t ip[4]) {
    unsigned a, b, c, d;
    char extra;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    ip[0] = (uint8_t)a; ip[1] = (uint8_t)b; ip[2] = (uint8_t)c; ip[3] = (uint8_t)d;
    return true;
}

static bool ip_zero(const uint8_t ip[4]) {
    return (ip[0] | ip[1] | ip[2] | ip[3]) == 0;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void fmt_duration(char *buf, size_t n, uint32_t s) {
    if (s >= 86400)    snprintf(buf, n, "%lu d %lu h", (unsigned long)(s / 86400), (unsigned long)(s % 86400 / 3600));
    else if (s >= 3600) snprintf(buf, n, "%lu h %lu min", (unsigned long)(s / 3600), (unsigned long)(s % 3600 / 60));
    else               snprintf(buf, n, "%lu min %lu s", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

static void apply_ip(void) {
    w5500_set_ip(my_ip, my_mask, my_gw);
}

static void clear_ip(void) {
    memset(my_ip, 0, 4);
    memset(my_mask, 0, 4);
    memset(my_gw, 0, 4);
    memset(my_dns, 0, 4);
    apply_ip();
}

// Prefix length of a mask (255.255.255.0 -> 24), or -1 if its bits aren't contiguous
static int mask_bits(const uint8_t mask[4]) {
    uint32_t m = get32(mask);
    int bits = 0;
    while (bits < 32 && (m & (0x80000000u >> bits))) bits++;
    return (bits == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits)) == m ? bits : -1;
}

// Why an address setting can't work, or NULL if it can
static const char *check_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]) {
    int bits = mask_bits(mask);
    if (bits < 1 || bits > 30) return "the subnet mask isn't valid (/1 to /30)";
    uint32_t a = get32(ip), m = get32(mask), g = get32(gw);
    if ((a & ~m) == 0 || (a & ~m) == ~m) return "it's the subnet's own or broadcast address";
    if (ip[0] == 0 || ip[0] == 127 || ip[0] >= 224) return "not an address a device can have";
    if ((g & m) != (a & m)) return "the gateway is on a different subnet";
    if (g == a) return "the gateway is the board's own address";
    return NULL;
}

static FIL cfg_file;                        // NETWORK.CFG, read or written

// One line of a text file (without its line ending); false at the end
static bool file_line(FIL *f, char *line, int max) {
    int n = 0;
    bool any = false;
    for (;;) {
        char c;
        UINT got;
        if (f_read(f, &c, 1, &got) != FR_OK || got == 0) break;
        any = true;
        if (c == '\n') break;
        if (c != '\r' && n < max - 1) line[n++] = c;
    }
    line[n] = '\0';
    return any;
}

static void file_put(FIL *f, const char *fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    UINT w;
    if (n > 0) f_write(f, buf, (UINT)(n < (int)sizeof buf ? n : (int)sizeof buf - 1), &w);
}

// Network setting saved on the SD card. Text, one 'name value' a line:
//   mode static            (or dhcp: the address lines are then kept but not used)
//   ip 192.168.1.50
//   mask 255.255.255.0
//   gateway 192.168.1.1
//   dns 192.168.1.1
// True if it asks for a static address (my_* filled in).
static bool config_load(void) {
    if (!fs_mounted() || f_open(&cfg_file, NET_FILE, FA_READ) != FR_OK) return false;
    uint8_t ip[4] = { 0 }, mask[4] = { 255, 255, 255, 0 }, gw[4] = { 0 }, dns[4] = { 0 };
    bool is_static = false, have_ip = false, have_gw = false, have_dns = false, bad = false;
    char line[96];
    int lineno = 0;
    while (file_line(&cfg_file, line, sizeof line)) {
        lineno++;
        char name[16], value[40];
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || (p[0] == ':' && p[1] == ':') || strncasecmp(p, "rem ", 4) == 0) continue;
        int got = sscanf(p, "%15s %39s", name, value);
        if (got <= 0) continue;
        bool ok = got == 2;
        if (!ok) {}
        else if (strcasecmp(name, "mode") == 0) {
            if (strcasecmp(value, "static") == 0) is_static = true;
            else if (strcasecmp(value, "dhcp") == 0) is_static = false;
            else ok = false;
        } else if (strcasecmp(name, "ip") == 0) {
            char *slash = strchr(value, '/');
            if (slash) {
                *slash = '\0';
                int bits = atoi(slash + 1);
                if (bits < 1 || bits > 30) ok = false;
                else put32(mask, 0xFFFFFFFFu << (32 - bits));
            }
            ok = ok && parse_ip(value, ip);
            have_ip = ok;
        } else if (strcasecmp(name, "mask") == 0)    ok = parse_ip(value, mask);
        else if (strcasecmp(name, "gateway") == 0) { ok = parse_ip(value, gw); have_gw = ok; }
        else if (strcasecmp(name, "dns") == 0)     { ok = parse_ip(value, dns); have_dns = ok; }
        else ok = false;
        if (!ok) {
            printf(ANSI_YELLOW "%s line %d not understood" ANSI_RESET "\n", NET_SHOWN, lineno);
            bad = true;
        }
    }
    f_close(&cfg_file);
    if (!is_static) return false;
    if (!have_ip || bad) {
        printf(ANSI_YELLOW "%s not used: %s" ANSI_RESET "\nDHCP is used instead.\n", NET_SHOWN,
               bad ? "a line in it isn't understood" : "it has no 'ip' line");
        return false;
    }
    if (!have_gw) { memcpy(gw, ip, 3); gw[3] = 1; }
    if (!have_dns) memcpy(dns, gw, 4);
    const char *why = check_static(ip, mask, gw);
    if (why) {
        printf(ANSI_YELLOW "%s not used: %s" ANSI_RESET "\nDHCP is used instead.\n", NET_SHOWN, why);
        return false;
    }
    memcpy(my_ip, ip, 4);
    memcpy(my_mask, mask, 4);
    memcpy(my_gw, gw, 4);
    memcpy(my_dns, dns, 4);
    return true;
}

// Write the setting: static with these addresses, or dhcp (keeping any
// addresses there were, for switching back by hand). True if saved.
static bool config_save(bool is_static, const uint8_t ip[4], const uint8_t mask[4],
                        const uint8_t gw[4], const uint8_t dns[4]) {
    if (!fs_mounted()) {
        printf(ANSI_YELLOW "Not saved: no SD card" ANSI_RESET " (the next start-up uses DHCP)\n");
        return false;
    }
    FRESULT r = f_mkdir(CONFIG_DIR);
    if (r == FR_OK || r == FR_EXIST) r = f_open(&cfg_file, CONFIG_DIR "/NETWORK.$$$", FA_WRITE | FA_CREATE_ALWAYS);
    if (r == FR_OK) {
        file_put(&cfg_file, "# shred OS network setting: 'net ip ...' and 'net dhcp' write this file\r\n");
        file_put(&cfg_file, "mode %s\r\n", is_static ? "static" : "dhcp");
        if (ip && !ip_zero(ip)) {
            file_put(&cfg_file, "ip %s\r\n", ipstr(ip));
            file_put(&cfg_file, "mask %s\r\n", ipstr(mask));
            file_put(&cfg_file, "gateway %s\r\n", ipstr(gw));
            file_put(&cfg_file, "dns %s\r\n", ipstr(dns));
        }
        r = f_close(&cfg_file);
        if (r == FR_OK) {
            f_unlink(NET_FILE);
            r = f_rename(CONFIG_DIR "/NETWORK.$$$", NET_FILE);
        }
    }
    if (r != FR_OK) {
        printf(ANSI_RED "Not saved: writing %s failed (%d)" ANSI_RESET "\n", NET_SHOWN, (int)r);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// DHCP
// ---------------------------------------------------------------------------

static void dhcp_send(uint8_t type) {
    uint8_t p[300];
    memset(p, 0, sizeof p);
    bool renew = (dhcp == DHCP_RENEW);
    p[0] = 1;                                   // BOOTREQUEST
    p[1] = 1;                                   // Ethernet
    p[2] = 6;                                   // MAC length
    put32(&p[4], dhcp_xid);
    if (!renew) p[10] = 0x80;                   // broadcast flag: we can't take unicast replies without an address yet
    if (renew) memcpy(&p[12], my_ip, 4);        // ciaddr
    memcpy(&p[28], mac, 6);                     // chaddr
    p[236] = 99; p[237] = 130; p[238] = 83; p[239] = 99;    // magic cookie

    uint8_t *o = &p[240];
    *o++ = 53; *o++ = 1; *o++ = type;           // message type
    *o++ = 61; *o++ = 7; *o++ = 1;              // client ID: Ethernet + MAC
    memcpy(o, mac, 6); o += 6;
    *o++ = 12; *o++ = sizeof(DHCP_HOSTNAME) - 1;    // host name
    memcpy(o, DHCP_HOSTNAME, sizeof(DHCP_HOSTNAME) - 1); o += sizeof(DHCP_HOSTNAME) - 1;
    if (type == DHCPREQUEST && !renew) {
        *o++ = 50; *o++ = 4; memcpy(o, dhcp_offer_ip, 4); o += 4;   // requested address
        *o++ = 54; *o++ = 4; memcpy(o, dhcp_server, 4); o += 4;     // server ID
    }
    *o++ = 55; *o++ = 5;                        // ask for: mask, router, DNS, lease, renewal time
    *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51; *o++ = 58;
    *o++ = 255;                                 // end (the rest is padding to 300 bytes)

    static const uint8_t bcast[4] = { 255, 255, 255, 255 };
    w5500_sendto(SOCK_DHCP, p, sizeof p, renew ? dhcp_server : bcast, DHCP_SERVER_PORT);
}

static void dhcp_start_discover(void) {
    if (w5500_socket_status(SOCK_DHCP) != W5500_SOCK_UDP)
        w5500_socket_open(SOCK_DHCP, W5500_MODE_UDP, DHCP_CLIENT_PORT, 0);
    dhcp = DHCP_DISCOVER;
    dhcp_xid = rand32();
    dhcp_send(DHCPDISCOVER);
    dhcp_tries++;
    dhcp_deadline = make_timeout_time_ms(DHCP_RETRY_MS + (rand32() % 1000));
}

// Start over: drop any address and look for a server (or wait for the cable)
static void dhcp_restart(void) {
    clear_ip();
    dhcp_tries = 0;
    dhcp_noticed = false;
    if (!link_up) {
        dhcp = DHCP_WAIT_LINK;
        return;
    }
    dhcp_start_discover();
}

// A reply from a server: check it's ours and act on it
static void dhcp_receive(void) {
    uint8_t p[576];
    uint8_t from[4];
    uint16_t port;
    int len;
    while ((len = w5500_recvfrom(SOCK_DHCP, p, sizeof p, from, &port)) >= 0) {
        if (len > (int)sizeof p) len = sizeof p;
        if (len < 240 || p[0] != 2 || get32(&p[4]) != dhcp_xid || memcmp(&p[28], mac, 6) != 0) continue;
        if (p[236] != 99 || p[237] != 130 || p[238] != 83 || p[239] != 99) continue;

        uint8_t type = 0, mask[4] = {0}, gw[4] = {0}, dns[4] = {0}, server[4] = {0};
        uint32_t lease = 0, t1 = 0;
        for (int i = 240; i < len; ) {          // options
            uint8_t code = p[i++];
            if (code == 0) continue;
            if (code == 255 || i >= len) break;
            uint8_t olen = p[i++];
            if (i + olen > len) break;
            const uint8_t *v = &p[i];
            if (code == 53 && olen >= 1) type = v[0];
            else if (code == 1 && olen >= 4) memcpy(mask, v, 4);
            else if (code == 3 && olen >= 4) memcpy(gw, v, 4);
            else if (code == 6 && olen >= 4) memcpy(dns, v, 4);
            else if (code == 51 && olen >= 4) lease = get32(v);
            else if (code == 58 && olen >= 4) t1 = get32(v);
            else if (code == 54 && olen >= 4) memcpy(server, v, 4);
            i += olen;
        }

        if (type == DHCPOFFER && dhcp == DHCP_DISCOVER) {
            memcpy(dhcp_offer_ip, &p[16], 4);
            memcpy(dhcp_server, ip_zero(server) ? from : server, 4);
            dhcp = DHCP_REQUEST;
            dhcp_send(DHCPREQUEST);
            dhcp_deadline = make_timeout_time_ms(DHCP_RETRY_MS);

        } else if (type == DHCPACK && (dhcp == DHCP_REQUEST || dhcp == DHCP_RENEW)) {
            bool changed = memcmp(my_ip, &p[16], 4) != 0;
            memcpy(my_ip, &p[16], 4);
            memcpy(my_mask, mask, 4);
            memcpy(my_gw, gw, 4);
            memcpy(my_dns, dns, 4);
            if (!ip_zero(server)) memcpy(dhcp_server, server, 4);
            apply_ip();
            if (lease == 0) lease = 86400;
            if (lease == 0xFFFFFFFFu) lease = 0x7FFFFFFFu / 1000;   // "infinite": as long as the timer allows
            if (t1 == 0 || t1 >= lease) t1 = lease / 2;
            dhcp_lease_s = lease;
            dhcp_t1      = make_timeout_time_ms((uint64_t)t1 * 1000);
            dhcp_expires = make_timeout_time_ms((uint64_t)lease * 1000);
            bool was_renew = (dhcp == DHCP_RENEW);
            dhcp = DHCP_BOUND;
            dhcp_tries = 0;
            if (changed || !was_renew) {        // fits 80 columns even with the longest addresses ('net' shows the lease)
                printf("Network: " ANSI_BGREEN "%s" ANSI_RESET " (DHCP), gateway %s, DNS %s\n",
                       ipstr(my_ip), ipstr(my_gw), ipstr(my_dns));
            }

        } else if (type == DHCPNAK && (dhcp == DHCP_REQUEST || dhcp == DHCP_RENEW)) {
            printf("Network: DHCP server refused the address; starting over\n");
            dhcp_restart();
        }
    }
}

static void dhcp_task(void) {
    if (dhcp == DHCP_OFF || dhcp == DHCP_WAIT_LINK) return;
    dhcp_receive();

    switch (dhcp) {
        case DHCP_DISCOVER:
        case DHCP_REQUEST:
            if (time_reached(dhcp_deadline)) {
                if (dhcp_tries >= DHCP_NOTICE_TRIES && !dhcp_noticed) {
                    printf("Network: no answer from a DHCP server yet; still trying\n"
                           "         (or set an address: 'net ip ADDRESS')\n");
                    dhcp_noticed = true;
                }
                dhcp_start_discover();          // a lost REQUEST also starts over
            }
            break;
        case DHCP_BOUND:
            if (time_reached(dhcp_t1)) {
                dhcp = DHCP_RENEW;
                dhcp_send(DHCPREQUEST);
                dhcp_deadline = make_timeout_time_ms(DHCP_RENEW_RETRY_MS);
            }
            break;
        case DHCP_RENEW:
            if (time_reached(dhcp_expires)) {
                printf("Network: DHCP lease expired; looking for a server\n");
                dhcp_restart();
            } else if (time_reached(dhcp_deadline)) {
                dhcp_send(DHCPREQUEST);
                dhcp_deadline = make_timeout_time_ms(DHCP_RENEW_RETRY_MS);
            }
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Start-up and background task
// ---------------------------------------------------------------------------

static void print_link(void) {
    printf("Network: link up, %s, %s duplex\n",
           w5500_link_100m() ? "100 Mbps" : "10 Mbps", w5500_link_full_duplex() ? "full" : "half");
}

// Reset the chip and set it up again; keeps the static address if there is one
static bool chip_start(void) {
    started = w5500_init();
    if (!started) return false;
    w5500_set_mac(mac);
    link_up = w5500_link_up();
    link_settling = !link_up;
    link_settle_until = make_timeout_time_ms(LINK_SETTLE_MS);
    next_link_check = make_timeout_time_ms(LINK_CHECK_MS);
    if (dhcp == DHCP_OFF) apply_ip();
    else                  dhcp_restart();
    return true;
}

void net_init(void) {
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    uint32_t h = 2166136261u;                   // FNV-1a hash of the board ID
    for (int i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++) h = (h ^ id.id[i]) * 16777619u;
    mac[0] = 0x02;                              // locally administered, unicast
    mac[1] = id.id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES - 1];
    put32(&mac[2], h);
    rng_state = h ^ time_us_32() ^ 0x9E3779B9u;
    if (rng_state == 0) rng_state = 1;

    bool saved_static = config_load();
    dhcp = saved_static ? DHCP_OFF : DHCP_WAIT_LINK;
    if (settings_w5500_hz()) w5500_set_spi_hz(settings_w5500_hz());     // the saved speed ('net spi')
    bool found = chip_start();
    if (!found && settings_w5500_hz()) {        // not at the saved speed: try the default before giving up
        w5500_set_spi_hz(W5500_SPI_HZ);
        found = chip_start();
        if (found) printf("W5500: not answering at the saved SPI speed; using %.2f MHz\n", w5500_spi_actual_hz() / 1e6);
    }
    if (!found) {
        printf("W5500: not found (version register read 0x%02X); 'net probe' checks\n", w5500_version());
        return;
    }
    printf("W5500: ready, MAC %02X:%02X:%02X:%02X:%02X:%02X, link %s\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], link_up ? "up" : "being checked");
    if (saved_static)
        printf("Network: %s (static), gateway %s, DNS %s\n", ipstr(my_ip), ipstr(my_gw), ipstr(my_dns));
}

void net_task(void) {
    if (!started) return;
    if (pending && time_reached(pending_at)) {
        if (pending == PENDING_STATIC) set_static(pending_ip, pending_mask, pending_gw, pending_dns);
        else { dhcp = DHCP_WAIT_LINK; dhcp_restart(); }
        pending = PENDING_NONE;
    }
    if (time_reached(next_link_check)) {
        next_link_check = make_timeout_time_ms(LINK_CHECK_MS);
        bool up = w5500_link_up();
        if (up != link_up) {
            link_up = up;
            link_settling = false;
            if (up) {
                print_link();
                if (dhcp != DHCP_OFF) dhcp_restart();   // maybe a different network: get a fresh address
            } else {
                printf("Network: link down\n");
                if (dhcp != DHCP_OFF) dhcp = DHCP_WAIT_LINK;
            }
        }
    }
    if (link_settling && time_reached(link_settle_until)) {     // still down: now it really is the cable
        link_settling = false;
        printf("Network: " ANSI_YELLOW "no link" ANSI_RESET " (no cable, or nothing at the other end)\n");
    }
    if (link_up) dhcp_task();
}

void net_get_mac(uint8_t out[6]) { memcpy(out, mac, 6); }

bool net_ready(void) {
    return started && link_up && !ip_zero(my_ip);
}

// ---------------------------------------------------------------------------
// DNS
// ---------------------------------------------------------------------------

// Skip a (possibly compressed) name; returns the index after it, or -1
static int dns_skip_name(const uint8_t *p, int len, int i) {
    while (i < len) {
        uint8_t l = p[i];
        if (l == 0) return i + 1;
        if ((l & 0xC0) == 0xC0) return i + 2;   // pointer ends the name
        i += 1 + l;
    }
    return -1;
}

bool net_resolve(const char *name, uint8_t ip[4]) {
    return net_resolve_all(name, (uint8_t (*)[4])ip, 1) > 0;
}

int net_resolve_all(const char *name, uint8_t ips[][4], int max) {
    if (max < 1) return 0;
    if (parse_ip(name, ips[0])) return 1;
    if (!net_ready() || ip_zero(my_dns)) return 0;

    uint8_t q[300];
    uint16_t qid = (uint16_t)rand32();
    memset(q, 0, 12);
    q[0] = (uint8_t)(qid >> 8); q[1] = (uint8_t)qid;
    q[2] = 0x01;                                // recursion desired
    q[5] = 1;                                   // one question
    int n = 12;
    const char *s = name;
    while (*s) {                                // www.example.com -> 3www7example3com0
        const char *dot = strchr(s, '.');
        int l = dot ? (int)(dot - s) : (int)strlen(s);
        if (l == 0 || l > 63 || n + l + 6 > (int)sizeof q) return false;
        q[n++] = (uint8_t)l;
        memcpy(&q[n], s, (size_t)l);
        n += l;
        s += l;
        if (*s == '.') s++;
    }
    q[n++] = 0;
    q[n++] = 0; q[n++] = 1;                     // type A
    q[n++] = 0; q[n++] = 1;                     // class IN

    if (!w5500_socket_open(SOCK_DNS, W5500_MODE_UDP, (uint16_t)(49152 + rand32() % 16000), 0)) return 0;
    int found = 0;
    if (w5500_sendto(SOCK_DNS, q, (size_t)n, my_dns, 53)) {
        absolute_time_t limit = make_timeout_time_ms(DNS_TIMEOUT_MS);
        uint8_t r[512];
        while (!found && !time_reached(limit)) {
            int len = w5500_recvfrom(SOCK_DNS, r, sizeof r, NULL, NULL);
            if (len < 0) { sleep_ms(2); continue; }
            if (len > (int)sizeof r) len = sizeof r;
            if (len < 12 || r[0] != q[0] || r[1] != q[1] || !(r[2] & 0x80)) continue;
            if ((r[3] & 0x0F) != 0) break;      // server says no such name (or error)
            int qd = (r[4] << 8) | r[5], an = (r[6] << 8) | r[7];
            int i = 12;
            for (int k = 0; k < qd && i >= 0; k++) {
                i = dns_skip_name(r, len, i);
                if (i >= 0) i += 4;
            }
            for (int k = 0; k < an && i >= 0 && i < len && found < max; k++) {
                i = dns_skip_name(r, len, i);
                if (i < 0 || i + 10 > len) break;
                uint16_t type = (uint16_t)((r[i] << 8) | r[i + 1]);
                uint16_t rdlen = (uint16_t)((r[i + 8] << 8) | r[i + 9]);
                i += 10;
                if (i + rdlen > len) break;
                if (type == 1 && rdlen == 4)    // an A record (CNAMEs before it are skipped)
                    memcpy(ips[found++], &r[i], 4);
                i += rdlen;
            }
            break;
        }
    }
    w5500_socket_close(SOCK_DNS);
    return found;
}

// ---------------------------------------------------------------------------
// Ping
// ---------------------------------------------------------------------------

static uint16_t inet_checksum(const uint8_t *p, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t)((p[i] << 8) | p[i + 1]);
    if (len & 1) sum += (uint32_t)(p[len - 1] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void do_ping(const char *host, int count) {
    uint8_t target[4];
    if (!net_ready()) {
        printf(ANSI_RED "No network: %s" ANSI_RESET "\n",
               !started ? "W5500 not found" : (!link_up ? (link_settling ? "the link is still being checked; try again in a few seconds"
                                                        : "no cable / link down") : "no IP address yet"));
        return;
    }
    if (!net_resolve(host, target)) {
        printf(ANSI_RED "Can't find host '%s'" ANSI_RESET "%s\n", host,
               ip_zero(my_dns) ? " (no DNS server set)" : "");
        return;
    }
    if (!w5500_socket_open(SOCK_PING, W5500_MODE_IPRAW, 0, 1)) {   // IP protocol 1 = ICMP
        printf(ANSI_RED "Can't open a socket for ping" ANSI_RESET "\n");
        return;
    }

    if (strcmp(host, ipstr(target)) == 0) printf("Pinging %s with %d bytes of data:\n", host, PING_DATA_LEN);
    else printf("Pinging %s [%s] with %d bytes of data:\n", host, ipstr(target), PING_DATA_LEN);

    int sent = 0, received = 0;
    uint32_t tmin = UINT32_MAX, tmax = 0;
    uint64_t tsum = 0;
    bool stopped = false;
    for (int seq = 1; seq <= count && !stopped; seq++) {
        uint8_t pkt[8 + PING_DATA_LEN];
        pkt[0] = 8; pkt[1] = 0;                 // echo request
        pkt[2] = pkt[3] = 0;
        pkt[4] = PING_ID >> 8; pkt[5] = PING_ID & 0xFF;
        pkt[6] = (uint8_t)(seq >> 8); pkt[7] = (uint8_t)seq;
        for (int i = 0; i < PING_DATA_LEN; i++) pkt[8 + i] = (uint8_t)('a' + i % 23);
        uint16_t cs = inet_checksum(pkt, sizeof pkt);
        pkt[2] = (uint8_t)(cs >> 8); pkt[3] = (uint8_t)cs;

        absolute_time_t next = make_timeout_time_ms(1000);
        uint64_t t0 = time_us_64();
        sent++;
        if (!w5500_sendto(SOCK_PING, pkt, sizeof pkt, target, 0)) {
            printf("No answer to ARP: %s unreachable\n", ipstr(target));
        } else {
            bool got = false;
            absolute_time_t limit = make_timeout_time_ms(PING_TIMEOUT_MS);
            while (!got && !time_reached(limit)) {
                uint8_t r[64], from[4];
                int len = w5500_recvfrom(SOCK_PING, r, sizeof r, from, NULL);
                if (len < 0) {
                    if (console_key_pressed()) { stopped = true; break; }
                    continue;
                }
                if (len < 8 || r[0] != 0 || memcmp(from, target, 4) != 0) continue;   // not an echo reply from it
                if (((r[4] << 8) | r[5]) != PING_ID || ((r[6] << 8) | r[7]) != seq) continue;
                uint32_t us = (uint32_t)(time_us_64() - t0);
                got = true;
                received++;
                tsum += us;
                if (us < tmin) tmin = us;
                if (us > tmax) tmax = us;
                printf("Reply from %s: bytes=%d time=%.2f ms\n", ipstr(from), len - 8, us / 1000.0);
            }
            if (!got && !stopped) printf("Request timed out.\n");
        }
        while (seq < count && !stopped && !time_reached(next)) {    // one per second
            if (console_key_pressed()) stopped = true;
            sleep_ms(5);
        }
    }
    w5500_socket_close(SOCK_PING);

    printf("\nPing %s: sent %d, received %d, lost %d (%d%% loss)%s\n",
           ipstr(target), sent, received, sent - received,
           sent ? (sent - received) * 100 / sent : 0, stopped ? " - stopped" : "");
    if (received)
        printf("Round trip: min %.2f ms, avg %.2f ms, max %.2f ms\n",
               tmin / 1000.0, (double)tsum / received / 1000.0, tmax / 1000.0);
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_status(void) {
    if (!started) {
        printf("W5500       : " ANSI_RED "not found" ANSI_RESET " (version register read 0x%02X)\n", w5500_version());
        printf("              Module fitted on the W5500 header? 'net probe' checks it.\n");
        return;
    }
    printf("W5500       : version 0x%02X, SPI0 slot %d at %.2f MHz ('net spi' changes it)\n",
           w5500_version(), SPIBUS_SLOT_W5500, w5500_spi_actual_hz() / 1e6);
    printf("MAC         : %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    if (link_up)
        printf("Link        : " ANSI_BGREEN "up" ANSI_RESET ", %s, %s duplex\n",
               w5500_link_100m() ? "100 Mbps" : "10 Mbps", w5500_link_full_duplex() ? "full" : "half");
    else
        printf("Link        : " ANSI_YELLOW "%s" ANSI_RESET "\n",
               link_settling ? "being checked (the chip has just started)" : "down (no cable or no switch)");

    printf("Address     : %s", dhcp_state_name[dhcp]);
    if (dhcp == DHCP_OFF) printf(" (saved in %s)", NET_SHOWN);
    if (dhcp == DHCP_BOUND || dhcp == DHCP_RENEW) {
        int64_t left_us = absolute_time_diff_us(get_absolute_time(), dhcp_expires);
        char d[24];
        fmt_duration(d, sizeof d, left_us > 0 ? (uint32_t)(left_us / 1000000) : 0);
        printf(" (lease %s left, from server %s)", d, ipstr(dhcp_server));
    }
    printf("\n");
    printf("IP address  : %s\n", ipstr(my_ip));
    printf("Subnet mask : %s\n", ipstr(my_mask));
    printf("Gateway     : %s\n", ipstr(my_gw));
    printf("DNS server  : %s\n", ipstr(my_dns));
}

// Read VERSIONR (0x0039) directly at a given SPI speed
static uint8_t probe_version(uint32_t hz, uint32_t *actual) {
    uint8_t hdr[3] = { 0x00, 0x39, 0x00 };          // common block, read, variable length
    uint8_t v = 0;
    *actual = spibus_select(SPIBUS_SLOT_W5500, hz);
    spi_set_format(SPIBUS_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    spi_write_blocking(SPIBUS_SPI, hdr, sizeof hdr);
    spi_read_blocking(SPIBUS_SPI, 0x00, &v, 1);
    spibus_deselect();
    return v;
}

// 'net probe': step-by-step check of the W5500 connection
static void cmd_probe(void) {
    printf("W5500 check: SPI0 slot %d (SPI_CS7), RESET GPIO%d, INT GPIO%d, MISO GPIO%d\n",
           SPIBUS_SLOT_W5500, PIN_W5500_RESET, PIN_W5500_INT, PIN_SPI0_MISO);

    // Fresh hardware reset
    gpio_init(PIN_W5500_RESET);
    gpio_set_dir(PIN_W5500_RESET, GPIO_OUT);
    gpio_put(PIN_W5500_RESET, 0);
    sleep_ms(2);
    gpio_put(PIN_W5500_RESET, 1);
    sleep_ms(100);
    printf("  RESET pin   : driven %s, reads %s\n", "high",
           gpio_get(PIN_W5500_RESET) ? "high (ok)" : ANSI_RED "LOW - shorted or held down?" ANSI_RESET);
    gpio_init(PIN_W5500_INT);
    gpio_set_dir(PIN_W5500_INT, GPIO_IN);
    printf("  INT pin     : reads %s\n", gpio_get(PIN_W5500_INT) ? "high (idle, ok)" : "low (an interrupt pending, or held low)");

    // VERSIONR at several speeds, with MISO's normal pull-down
    const uint32_t speeds[] = { 1000000, 5000000, 10000000, w5500_spi_hz() };
    uint8_t v_down[4];
    for (int i = 0; i < 4; i++) {
        uint32_t act;
        v_down[i] = probe_version(speeds[i], &act);
        printf("  VERSIONR    : 0x%02X at %5.2f MHz%s\n", v_down[i], act / 1e6,
               v_down[i] == 0x04 ? ANSI_BGREEN "  (W5500 answers)" ANSI_RESET : "");
    }

    // Again with MISO pulled up instead: tells "nobody drives MISO" from "something drives it low"
    bool was_up = gpio_is_pulled_up(PIN_SPI0_MISO), was_down = gpio_is_pulled_down(PIN_SPI0_MISO);
    gpio_set_pulls(PIN_SPI0_MISO, true, false);
    sleep_us(50);
    uint32_t act;
    uint8_t v_up = probe_version(1000000, &act);
    gpio_set_pulls(PIN_SPI0_MISO, was_up, was_down);
    printf("  VERSIONR    : 0x%02X at 1 MHz with MISO pulled up (normally pulled down)\n", v_up);

    printf("\n");
    if (v_down[0] == 0x04 || v_up == 0x04) {
        bool fast_ok = v_down[3] == 0x04;
        printf(ANSI_BGREEN "The W5500 answers." ANSI_RESET "%s Run 'net reset' to start it.\n",
               fast_ok ? "" : "\nBut not at the full speed: lower it with 'net spi MHZ'\n(default: W5500_SPI_HZ in w5500.h).");
    } else if (v_down[0] == 0x00 && v_up == 0xFF) {
        printf("Nobody drives MISO: the W5500 isn't responding at all. Check, in order:\n");
        printf("  1. Power: 5 V on header pin 2, and 3.3 V on the module (its regulator output)\n");
        printf("  2. The module's pin 1 matches the header's pin 1 (not rotated or shifted)\n");
        printf("  3. The module's pinout matches: 3 MISO, 5 MOSI, 6 RST, 7 CS, 8 INT, 9 SCK\n");
        printf("  4. CS: header pin 7 should pulse low during 'net probe' ('net probe cs')\n");
        printf("  5. MOSI/MISO not swapped (module SO -> board MISO, module SI -> board MOSI)\n");
    } else if (v_down[0] == 0x00 && v_up == 0x00) {
        printf("Something holds MISO low (0 even with a pull-up). Possibly the W5500 answers\n");
        printf("with zeros (no clock or no MOSI reaching it), or another SPI0 device drives\n");
        printf("MISO while not selected (check the LCD module's SDO/MISO pin).\n");
    } else {
        printf("MISO reads changing or odd values: likely a loose wire, a missing ground, or\n");
        printf("a signal problem. Check the ground (header pin 4) and the SCK/MISO wiring.\n");
    }
}

// 'net probe cs [SLOT]': hold one decoder output (default the W5500's) low so it can be measured
static void cmd_probe_cs(unsigned slot) {
    static const uint8_t y_pin[8] = { 15, 14, 13, 12, 11, 10, 9, 7 };     // 74HC138 /Y0../Y7 pins
    printf("Holding SPI_CS%u (74HC138 pin %u) LOW for 15 s; any key stops early.\n", slot, y_pin[slot]);
    if (slot == SPIBUS_SLOT_W5500)
        printf("Measure W5500 header pin 7 to ground: ~0 V now, ~3.3 V after.\n");
    else
        printf("Measure SPI_CS%u to ground: ~0 V now, ~3.3 V after.\n", slot);
    spibus_select(slot, 1000000);
    static const struct { uint pin; const char *name; } dec[] = {
        { PIN_SPI0_CS_EN, "EN (74HC138 enable)" }, { PIN_SPI0_CS_A0, "A0 (74HC138 pin 1, A)" },
        { PIN_SPI0_CS_A1, "A1 (74HC138 pin 2, B)" }, { PIN_SPI0_CS_A2, "A2 (74HC138 pin 3, C)" },
    };
    printf("Decoder pins now (A2 A1 A0 should be %u %u %u for slot %u, EN 1):\n",
           (slot >> 2) & 1, (slot >> 1) & 1, slot & 1, slot);
    for (int i = 0; i < 4; i++) {
        printf("  GPIO%-2u %-24s driven %d, pin reads %d%s\n", dec[i].pin, dec[i].name,
               gpio_get_out_level(dec[i].pin), gpio_get(dec[i].pin),
               gpio_get(dec[i].pin) != gpio_get_out_level(dec[i].pin) ? ANSI_RED "  <- pin doesn't follow" ANSI_RESET : "");
    }
    absolute_time_t end = make_timeout_time_ms(15000);
    while (!time_reached(end) && !console_key_pressed()) sleep_ms(10);
    spibus_deselect();
    printf("Released (SPI_CS%u back to ~3.3 V).\n", slot);
}

// 'net spi [MHZ]': show or change the W5500's SPI speed, checking that the
// chip still reads and writes correctly at the new speed (it goes back if not).
//
// Two write-and-read-back checks, on parts of the chip shred OS doesn't use:
//   registers: PHAR, PSID, PMRU (the PPPoE settings), 10 bytes in a row
//   buffer:    256 bytes in socket 1's transmit buffer (a longer burst; socket 1
//              is ping's and DNS's, only used while a command runs)
// Each check is first run at the current, working speed. One that fails there
// can't be trusted on this chip, and is left out rather than blamed on the
// new speed. VERSIONR (always 0x04) is read every round as well.
#define SPI_TEST_ROUNDS     2000
#define SPI_BASE_ROUNDS     50

static uint32_t spi_rand;
static uint8_t  spi_pat[256], spi_back[256];

static void spi_pattern(int round, size_t len) {
    static const uint8_t fixed[4] = { 0x00, 0xFF, 0x55, 0xAA };
    if (round < 4) { memset(spi_pat, fixed[round], len); return; }
    for (size_t k = 0; k < len; k++) {
        spi_rand = spi_rand * 1664525u + 1013904223u;
        spi_pat[k] = (uint8_t)(spi_rand >> 24);
    }
}

// Rounds that failed. which: 0 = registers, 1 = buffer, 2 = VERSIONR only.
static unsigned spi_check(int which, int rounds) {
    unsigned errors = 0;
    uint8_t block = which == 0 ? 0 : SOCK_PING * 4 + 2; // common registers / socket 1's TX buffer
    uint16_t addr = which == 0 ? 0x001E : 0x0000;       // PHAR
    size_t len    = which == 0 ? 10 : 256;
    uint8_t saved[10];
    if (which == 0) w5500_read(block, addr, saved, len);
    for (int i = 0; i < rounds; i++) {
        if (which < 2) {
            spi_pattern(i, len);
            w5500_write(block, addr, spi_pat, len);
            w5500_read(block, addr, spi_back, len);
            if (memcmp(spi_pat, spi_back, len) != 0) { errors++; continue; }
        }
        uint8_t v;
        w5500_read(0, 0x0039, &v, 1);
        if (v != 0x04) errors++;
    }
    if (which == 0) w5500_write(block, addr, saved, len);
    return errors;
}

// Try a W5500 SPI speed: keep it if the chip still reads and writes correctly
// at it, otherwise go back. 'msg' gets one line about what happened.
bool net_spi_try(uint32_t hz, char *msg, size_t n) {
    if (!started) { snprintf(msg, n, "The W5500 wasn't found"); return false; }
    if (hz < 100000 || hz > 33400000) { snprintf(msg, n, "Give a speed from 0.1 to 33.3 MHz"); return false; }

    // Which checks work at the speed in use now?
    spi_rand = time_us_32() | 1;
    bool usable[2];
    int n_usable = 0;
    for (int w = 0; w < 2; w++) {
        usable[w] = spi_check(w, SPI_BASE_ROUNDS) == 0;
        if (usable[w]) n_usable++;
    }
    if (spi_check(2, SPI_BASE_ROUNDS) != 0) {
        snprintf(msg, n, "The W5500 isn't reading correctly at the current speed (%.2f MHz): try 'net reset'",
                 w5500_spi_actual_hz() / 1e6);
        return false;
    }

    uint32_t old = w5500_spi_hz();
    w5500_set_spi_hz(hz);
    unsigned errors = spi_check(2, SPI_TEST_ROUNDS);    // reads only
    for (int w = 0; w < 2; w++) if (usable[w]) errors += spi_check(w, SPI_TEST_ROUNDS);
    uint32_t actual = w5500_spi_actual_hz();
    if (errors == 0) {
        snprintf(msg, n, "%.2f MHz: no errors in %d checks%s", actual / 1e6,
                 SPI_TEST_ROUNDS * (1 + n_usable), n_usable ? "" : " (reads only: this chip's write checks don't work)");
        return true;
    }
    w5500_set_spi_hz(old);
    spi_check(2, 1);                                    // one access, so the speed shown is the restored one
    snprintf(msg, n, "%.2f MHz: %u errors, so back to %.2f MHz", actual / 1e6, errors, w5500_spi_actual_hz() / 1e6);
    return false;
}

static void cmd_spi(const char *arg) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
    if (*arg == '\0') {
        printf("W5500 SPI speed: %.2f MHz (asked for %.2f; 126 MHz divided by an even number)%s\n",
               w5500_spi_actual_hz() / 1e6, w5500_spi_hz() / 1e6, settings_w5500_hz() ? ", saved" : "");
        printf("Usage: net spi MHZ       try a speed, e.g. 15.75, 21 or 31.5; checked, and saved\n");
        printf("                         as the start-up speed if it works\n");
        printf("       net spi default   back to %.2f MHz (W5500_SPI_HZ in w5500.h)\n", W5500_SPI_HZ / 1e6);
        return;
    }
    uint32_t hz = strcmp(arg, "default") == 0 ? W5500_SPI_HZ : (uint32_t)(strtof(arg, NULL) * 1e6f + 0.5f);
    char msg[120];
    bool ok = net_spi_try(hz, msg, sizeof msg);
    printf("%s%s" ANSI_RESET ": %s\n", ok ? ANSI_BGREEN : ANSI_RED, ok ? "OK" : "Not changed", msg);
    if (ok) {
        bool saved = settings_set_w5500_hz(strcmp(arg, "default") == 0 ? 0 : hz);
        printf(saved ? "Saved: it is the speed after a restart too.\n"
                     : ANSI_YELLOW "In use until restart (the EEPROM didn't take the setting)." ANSI_RESET "\n");
    }
}

static void print_net_help(void) {
    printf("Network (W5500 on the SPI0 bus):\n");
    printf("  net                    Status: link, address, gateway, DNS\n");
    printf("  net dhcp               Get an address from DHCP (the start-up default; saved)\n");
    printf("  net ip ADDR[/BITS] [MASK [GATEWAY [DNS]]]\n");
    printf("                         Static address, e.g. net ip 192.168.1.50/24; saved\n");
    printf("                         in \\CONFIG\\NETWORK.CFG ('net dhcp' switches back)\n");
    printf("                         (mask /24, gateway x.x.x.1, DNS = gateway by default)\n");
    printf("  net reset              Reset the W5500 and set it up again\n");
    printf("  net spi [MHZ|default]  Show or change the W5500's SPI speed (checked; saved)\n");
    printf("  net probe              Check the W5500 connection step by step\n");
    printf("  net probe cs [SLOT]    Hold an SPI0 chip select low for 15 s, to measure it\n");
    printf("                         (default slot 7 = W5500; 0 = LCD)\n");
    printf("  ping HOST [COUNT]      Ping an address or name (default 4; any key stops)\n");
    printf("  netstat [-a]           Connections: each W5500 socket's use, ports, state\n");
    printf("  netscan [-r] [RANGE]   Find devices on this subnet (ARP, like nmap -sn);\n");
    printf("                         -r: their names too (DNS, mDNS, NetBIOS). RANGE:\n");
    printf("                         192.168.1.0/24, 192.168.1.10-50 (default: all)\n");
    printf("  The W5500 answers pings to this board by itself once it has an address.\n");
}

static void set_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4], const uint8_t dns[4]) {
    if (started) w5500_socket_close(SOCK_DHCP);
    dhcp = DHCP_OFF;
    memcpy(my_ip, ip, 4);
    memcpy(my_mask, mask, 4);
    memcpy(my_gw, gw, 4);
    memcpy(my_dns, dns, 4);
    if (started) apply_ip();
}

// Is the command coming over the network (telnet, web console)? Changing the address ends that session.
static bool remote_session(void) {
    int s = console_current_session();
    return s != CONSOLE_SERIAL && s != CONSOLE_LOCAL && s >= 0;
}

static void cmd_static(char *args) {
    char *tok[4] = { 0 };
    int n = 0;
    for (char *t = strtok(args, " "); t && n < 4; t = strtok(NULL, " ")) tok[n++] = t;
    if (n < 1) { print_net_help(); return; }

    uint8_t ip[4], mask[4] = { 255, 255, 255, 0 }, gw[4], dns[4];
    char *slash = strchr(tok[0], '/');
    int bits = -1;
    if (slash) {
        *slash = '\0';
        bits = atoi(slash + 1);
        if (bits < 1 || bits > 30) { printf(ANSI_RED "Bad prefix length /%s" ANSI_RESET "\n", slash + 1); return; }
        uint32_t m = 0xFFFFFFFFu << (32 - bits);
        put32(mask, m);
    }
    if (!parse_ip(tok[0], ip)) { printf(ANSI_RED "Bad address '%s'" ANSI_RESET "\n", tok[0]); return; }

    int k = 1;
    if (bits < 0 && n > k) {                    // mask given as dotted
        if (!parse_ip(tok[k], mask)) { printf(ANSI_RED "Bad subnet mask '%s'" ANSI_RESET "\n", tok[k]); return; }
        k++;
    }
    if (n > k) {
        if (!parse_ip(tok[k], gw)) { printf(ANSI_RED "Bad gateway '%s'" ANSI_RESET "\n", tok[k]); return; }
        k++;
    } else {
        memcpy(gw, ip, 3);
        gw[3] = 1;
    }
    if (n > k) {
        if (!parse_ip(tok[k], dns)) { printf(ANSI_RED "Bad DNS server '%s'" ANSI_RESET "\n", tok[k]); return; }
    } else {
        memcpy(dns, gw, 4);
    }

    const char *why = check_static(ip, mask, gw);
    if (why) { printf(ANSI_RED "Not set" ANSI_RESET ": %s\n", why); return; }

    // Saved first: from telnet or the web console, the session ends when the address changes
    printf("Static address %s/%d, gateway %s, DNS %s\n", ipstr(ip), mask_bits(mask), ipstr(gw), ipstr(dns));
    if (config_save(true, ip, mask, gw, dns)) printf("Saved in %s: used from now on, also after a restart\n", NET_SHOWN);
    if (remote_session() && memcmp(ip, my_ip, 4) != 0) {
        printf(ANSI_YELLOW "This session will end: reconnect to %s" ANSI_RESET "\n", ipstr(ip));
        memcpy(pending_ip, ip, 4);
        memcpy(pending_mask, mask, 4);
        memcpy(pending_gw, gw, 4);
        memcpy(pending_dns, dns, 4);
        pending_at = make_timeout_time_ms(PENDING_MS);  // net_task changes it once these lines have gone out
        pending = PENDING_STATIC;
        return;
    }
    set_static(ip, mask, gw, dns);
}

static void cmd_dhcp(void) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
    // Saved as 'mode dhcp' (keeping a static address there was, to switch back by
    // editing one line); with no file at all, DHCP is already the default.
    static FILINFO fi;
    bool was_static = dhcp == DHCP_OFF;
    if (fs_mounted() && f_stat(NET_FILE, &fi) == FR_OK) {
        if (config_save(false, was_static ? my_ip : NULL, my_mask, my_gw, my_dns))
            printf("Saved in %s: DHCP from now on, also after a restart\n", NET_SHOWN);
    }
    if (remote_session() && was_static) {
        printf(ANSI_YELLOW "This session will end: the board gets a new address from DHCP" ANSI_RESET "\n");
        pending_at = make_timeout_time_ms(PENDING_MS);
        pending = PENDING_DHCP;
        return;
    }
    dhcp = DHCP_WAIT_LINK;
    dhcp_restart();
    if (!link_up) {
        printf("DHCP on; it will start when the cable is plugged in.\n");
        return;
    }
    printf("Asking for an address (any key stops waiting)...\n");
    absolute_time_t limit = make_timeout_time_ms(15000);
    while (dhcp != DHCP_BOUND && !time_reached(limit)) {
        net_task();
        if (console_key_pressed()) break;
        sleep_ms(5);
    }
    if (dhcp != DHCP_BOUND) printf("No address yet; still trying in the background.\n");
}

// ---------------------------------------------------------------------------
// For shredx's Settings: the same as 'net', 'net ip' and 'net dhcp', without
// printing (the window shows what happened)
// ---------------------------------------------------------------------------

void net_get_info(net_info_t *i) {
    memset(i, 0, sizeof *i);
    i->found = started;
    i->link = link_up;
    i->link_100m = link_up && w5500_link_100m();
    i->is_static = dhcp == DHCP_OFF;
    i->have_ip = !ip_zero(my_ip);
    memcpy(i->mac, mac, 6);
    memcpy(i->ip, my_ip, 4);
    memcpy(i->mask, my_mask, 4);
    memcpy(i->gw, my_gw, 4);
    memcpy(i->dns, my_dns, 4);
    i->how = dhcp_state_name[dhcp];
}

bool net_parse_ip(const char *s, uint8_t ip[4]) { return parse_ip(s, ip); }

int net_mask_bits(const uint8_t mask[4]) { return mask_bits(mask); }

const char *net_use_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4], const uint8_t dns[4],
                           bool *saved) {
    *saved = false;
    if (!started) return "the W5500 wasn't found";
    const char *why = check_static(ip, mask, gw);
    if (why) return why;
    *saved = config_save(true, ip, mask, gw, dns);
    set_static(ip, mask, gw, dns);
    return NULL;
}

const char *net_use_dhcp(bool *saved) {
    *saved = false;
    if (!started) return "the W5500 wasn't found";
    static FILINFO fi;
    bool was_static = dhcp == DHCP_OFF;
    if (fs_mounted() && f_stat(NET_FILE, &fi) == FR_OK)
        *saved = config_save(false, was_static ? my_ip : NULL, my_mask, my_gw, my_dns);
    else *saved = true;                             // no file: DHCP is the start-up default anyway
    dhcp = DHCP_WAIT_LINK;
    dhcp_restart();                                 // net_task carries on in the background
    return NULL;
}

// ---------------------------------------------------------------------------
// netstat: what each of the W5500's eight sockets is doing
// ---------------------------------------------------------------------------

static const char *sock_state(const w5500_socket_info_t *k) {
    switch (k->status) {
        case W5500_SOCK_CLOSED:      return "closed";
        case W5500_SOCK_INIT:        return "opened";
        case W5500_SOCK_LISTEN:      return "listening";
        case 0x15:                   return "connecting";
        case 0x16:                   return "accepting";
        case W5500_SOCK_ESTABLISHED: return "connected";
        case 0x18: case 0x1A: case 0x1B: case 0x1D: return "closing";
        case W5500_SOCK_CLOSE_WAIT:  return "peer closed";
        case W5500_SOCK_UDP:         return "open";
        case W5500_SOCK_IPRAW:       return "open (raw)";
        case 0x42:                   return "open (MAC raw)";
        default:                     return "?";
    }
}

static void cmd_netstat(bool all) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
    // Which part of shred OS each socket belongs to (see w5500.c's buffer table)
    static const char *const owner[W5500_SOCKETS] = {
        "DHCP", "ping, DNS", "SSH", "telnet", "FTP", "FTP data", "web", "web",
    };
    printf("This board: %s%s\n", ip_zero(my_ip) ? "no address" : ipstr(my_ip),
           link_up ? "" : ANSI_YELLOW " (link down)" ANSI_RESET);
    printf("Sock Used by   Proto Local  Remote                 State        Recv-Q Send-Q\n");
    int shown = 0, busy = 0;
    for (int n = 0; n < W5500_SOCKETS; n++) {
        w5500_socket_info_t k;
        if (!w5500_socket_info(n, &k)) continue;
        bool closed = k.status == W5500_SOCK_CLOSED;
        if (!closed) busy++;
        if (closed && !all) continue;
        const char *proto = k.mode == W5500_MODE_TCP ? "TCP" : k.mode == W5500_MODE_UDP ? "UDP" :
                            k.mode == W5500_MODE_IPRAW ? "IP" : "-";
        char local[8] = "-", remote[24] = "-";
        if (!closed && k.local_port) snprintf(local, sizeof local, "%u", k.local_port);
        bool has_peer = k.mode == W5500_MODE_TCP && k.status != W5500_SOCK_LISTEN && k.status != W5500_SOCK_INIT &&
                        !closed && !ip_zero(k.remote_ip);
        if (has_peer) snprintf(remote, sizeof remote, "%s:%u", ipstr(k.remote_ip), k.remote_port);
        bool live = k.status == W5500_SOCK_ESTABLISHED || k.status == W5500_SOCK_CLOSE_WAIT;
        const char *use = sshd_socket_use(n);       // SSH's two: "SSH", "SSH shell", "SSH SFTP"
        printf("%s%3d  %-9s %-5s %-6s %-22s %-12s %6u %6u" ANSI_RESET "\n",
               live ? ANSI_BGREEN : closed ? ANSI_GRAY : "", n, use ? use : owner[n], closed ? "-" : proto, local, remote,
               sock_state(&k), k.rx_waiting, k.tx_waiting);
        shown++;
    }
    if (!shown) printf("(nothing open)\n");
    printf("%d of %d sockets in use%s\n", busy, W5500_SOCKETS, all ? "" : "; 'netstat -a' shows the closed ones too");
}

// ---------------------------------------------------------------------------
// netscan: which addresses on this subnet are in use (like nmap -sn)
// ---------------------------------------------------------------------------
//
// Each address is asked for its MAC address (ARP), the way nmap finds hosts
// on its own network: a device answers ARP even when a firewall makes it
// ignore pings. The W5500 doesn't let ARP be sent by itself, so a one-byte UDP
// datagram (to port 9, "discard") goes to each address: the chip asks ARP
// first, and reports either that the datagram went (someone answered) or a
// timeout. Every socket not in use asks at once, with a shorter retry time
// while the scan runs.

#define SCAN_MAX            1024        // addresses in one scan (a /22)
#define SCAN_RTR            1000        // 100 ms a try while scanning (100 us units) ...
#define SCAN_RCR            3           // ... 4 tries: an address that is free costs 0.4 s
#define SCAN_PORT           9

#ifdef NET_HOST_TEST
#define SCAN_PSRAM
#define SCAN_READY()        true
#else
#include "psramctl.h"
#define SCAN_PSRAM          __uninitialized_psram("netscan")
#define SCAN_READY()        psramctl_ready()
#endif

static void (*net_idle)(void) = NULL;
void net_set_idle_hook(void (*fn)(void)) { net_idle = fn; }

// "A.B.C.D/BITS", "A.B.C.D-E", "A.B.C.D-A.B.C.E", or nothing (this subnet).
// First and last address (as numbers); false with a message if it's no good.
static bool scan_range(const char *args, uint32_t *first, uint32_t *last) {
    uint32_t mine = get32(my_ip), mask = get32(my_mask);
    char a[40];
    if (sscanf(args, "%39s", a) != 1) {             // the whole subnet, less its own and broadcast addresses
        *first = (mine & mask) + 1;
        *last = (mine | ~mask) - 1;
    } else {
        char *slash = strchr(a, '/'), *dash = strchr(a, '-');
        uint8_t ip[4];
        if (slash) {
            *slash = '\0';
            int bits = atoi(slash + 1);
            if (!parse_ip(a, ip) || bits < 22 || bits > 30) {
                printf("netscan: give ADDRESS/BITS with BITS 22 to 30, e.g. 192.168.1.0/24\n");
                return false;
            }
            uint32_t m = 0xFFFFFFFFu << (32 - bits);
            *first = (get32(ip) & m) + 1;
            *last = (get32(ip) | ~m) - 1;
        } else if (dash) {
            *dash = '\0';
            uint8_t ip2[4];
            if (!parse_ip(a, ip)) { printf("netscan: bad address '%s'\n", a); return false; }
            *first = get32(ip);
            if (strchr(dash + 1, '.')) {
                if (!parse_ip(dash + 1, ip2)) { printf("netscan: bad address '%s'\n", dash + 1); return false; }
                *last = get32(ip2);
            } else {
                char *end;
                long n = strtol(dash + 1, &end, 10);
                if (*end || n < 0 || n > 255) { printf("netscan: after '-', the last part of an address (0-255)\n"); return false; }
                *last = (*first & 0xFFFFFF00u) | (uint32_t)n;
            }
        } else {
            if (!parse_ip(a, ip)) { printf("netscan: bad address '%s'\n", a); return false; }
            *first = *last = get32(ip);
        }
    }
    if (*last < *first) { printf("netscan: the range runs backwards\n"); return false; }
    if (*last - *first + 1 > SCAN_MAX) { printf("netscan: at most %d addresses at a time\n", SCAN_MAX); return false; }
    if ((*first & mask) != (mine & mask) || (*last & mask) != (mine & mask)) {
        uint8_t net[4];
        put32(net, mine & mask);
        printf("netscan: only this board's own subnet (%s/%d) can be scanned:\n"
               "it finds devices with ARP, which doesn't pass through a router\n", ipstr(net), mask_bits(my_mask));
        return false;
    }
    return true;
}

// --- Names for the devices found -------------------------------------------
//
// Three ways, all asked at once for each device:
//   DNS     a reverse lookup (PTR) of the address, asked of the DNS server and
//           the gateway (home routers know their DHCP clients' names, even
//           when they hand out a public DNS server)
//   mDNS    the same question sent to the device itself (Apple, Linux,
//           printers, many gadgets: names ending .local)
//   NetBIOS a "node status" question (Windows PCs, Samba servers)
// The first answer in that order is shown.

#define SCAN_HOSTS          256         // devices remembered for the table
#define NAME_LEN            40
#define NAME_WAIT_MS        400         // for each device's answers
#define NBNS_PORT           137
#define MDNS_PORT           5353

typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    uint16_t ms;                        // 0xFFFF = this board
    char     name[NAME_LEN];
} scan_host_t;

static scan_host_t SCAN_PSRAM hosts[SCAN_HOSTS];

// A DNS-style name at p[i] (labels, maybe compressed) as dotted text
static bool dns_read_name(const uint8_t *p, int len, int i, char *out, int max) {
    int n = 0, hops = 0;
    while (i >= 0 && i < len) {
        uint8_t l = p[i];
        if (l == 0) { out[n > 0 ? n - 1 : 0] = '\0'; return n > 0; }
        if ((l & 0xC0) == 0xC0) {
            if (i + 1 >= len || ++hops > 10) { out[0] = '\0'; return false; }
            i = ((l & 0x3F) << 8) | p[i + 1];
            continue;
        }
        if (i + 1 + l > len) { out[0] = '\0'; return false; }
        for (int k = 0; k < l && n < max - 2; k++) {
            char c = (char)p[i + 1 + k];
            out[n++] = (c >= 0x20 && c < 0x7F) ? c : '?';
        }
        if (n < max - 1) out[n++] = '.';
        i += 1 + l;
    }
    { out[0] = '\0'; return false; }
}

// A PTR question for ip ("4.3.2.1.in-addr.arpa"); 'unicast_reply' sets mDNS's QU bit
static int ptr_question(uint8_t *q, uint16_t id, const uint8_t ip[4], bool unicast_reply) {
    memset(q, 0, 12);
    q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)id;
    if (!unicast_reply) q[2] = 0x01;            // recursion desired (not for mDNS)
    q[5] = 1;
    int n = 12;
    for (int k = 3; k >= 0; k--) {
        char d[4];
        int l = snprintf(d, sizeof d, "%u", ip[k]);
        q[n++] = (uint8_t)l;
        memcpy(&q[n], d, (size_t)l);
        n += l;
    }
    static const uint8_t tail[] = { 7, 'i','n','-','a','d','d','r', 4, 'a','r','p','a', 0 };
    memcpy(&q[n], tail, sizeof tail);
    n += (int)sizeof tail;
    q[n++] = 0; q[n++] = 12;                    // type PTR
    q[n++] = unicast_reply ? 0x80 : 0; q[n++] = 1;      // class IN
    return n;
}

// The name in a PTR answer, if it has one (and the reply is to 'id')
static bool ptr_answer(const uint8_t *r, int len, int id, char *out, int max) {
    if (len < 12 || (id >= 0 && ((r[0] << 8) | r[1]) != id) || !(r[2] & 0x80) || (r[3] & 0x0F)) return false;
    int qd = (r[4] << 8) | r[5], an = (r[6] << 8) | r[7];
    int i = 12;
    for (int k = 0; k < qd && i >= 0; k++) { i = dns_skip_name(r, len, i); if (i >= 0) i += 4; }
    for (int k = 0; k < an && i >= 0 && i + 10 <= len; k++) {
        i = dns_skip_name(r, len, i);
        if (i < 0 || i + 10 > len) return false;
        int type = (r[i] << 8) | r[i + 1], rdlen = (r[i + 8] << 8) | r[i + 9];
        i += 10;
        if (type == 12 && i + rdlen <= len) return dns_read_name(r, len, i, out, max);
        i += rdlen;
    }
    return false;
}

// NetBIOS node status question for "*"
static int nbstat_question(uint8_t *q, uint16_t id) {
    memset(q, 0, 50);
    q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)id;
    q[5] = 1;
    q[12] = 32;                                 // "*" and 15 zero bytes, each nibble as 'A'+n
    q[13] = 'C'; q[14] = 'K';
    for (int k = 15; k < 45; k++) q[k] = 'A';
    q[45] = 0;
    q[46] = 0; q[47] = 0x21;                    // type NBSTAT
    q[48] = 0; q[49] = 1;                       // class IN
    return 50;
}

// The computer's name in a node status answer: its first unique name of type 00
static bool nbstat_answer(const uint8_t *r, int len, int id, char *out, int max) {
    if (len < 57 || ((r[0] << 8) | r[1]) != id || !(r[2] & 0x80)) return false;
    int i = dns_skip_name(r, len, 12);
    if (i < 0 || i + 11 > len) return false;
    int count = r[i + 10];
    i += 11;
    for (int k = 0; k < count && i + 18 <= len; k++, i += 18) {
        bool group = r[i + 16] & 0x80;
        if (r[i + 15] != 0x00 || group) continue;
        int n = 15;
        while (n > 0 && r[i + n - 1] == ' ') n--;
        if (n == 0) continue;
        if (n > max - 1) n = max - 1;
        for (int c = 0; c < n; c++) out[c] = (r[i + c] >= 0x20 && r[i + c] < 0x7F) ? (char)r[i + c] : '?';
        out[n] = '\0';
        return true;
    }
    return false;
}

// Ask for one device's name; empty if nothing answered
static void name_lookup(scan_host_t *h) {
    h->name[0] = '\0';
    uint8_t ip[4], q[64];
    put32(ip, h->ip);
    uint16_t id = (uint16_t)rand32();
    char got_dns[NAME_LEN] = "", got_mdns[NAME_LEN] = "", got_nb[NAME_LEN] = "";
    bool dns_done = false, mdns_done = false, nb_done = false;
    int asked_dns = 0;

    // All on one socket: the answers are told apart by the port they come from
    w5500_socket_open(SOCK_DNS, W5500_MODE_UDP, (uint16_t)(49152 + rand32() % 16000), 0);
    int n = ptr_question(q, id, ip, false);
    if (!ip_zero(my_dns) && w5500_sendto(SOCK_DNS, q, (size_t)n, my_dns, 53)) asked_dns++;
    if (!ip_zero(my_gw) && memcmp(my_gw, my_dns, 4) != 0 && w5500_sendto(SOCK_DNS, q, (size_t)n, my_gw, 53)) asked_dns++;
    if (asked_dns == 0) dns_done = true;
    n = ptr_question(q, 0, ip, true);
    if (!w5500_sendto(SOCK_DNS, q, (size_t)n, ip, MDNS_PORT)) mdns_done = true;
    n = nbstat_question(q, id);
    if (!w5500_sendto(SOCK_DNS, q, (size_t)n, ip, NBNS_PORT)) nb_done = true;

    absolute_time_t limit = make_timeout_time_ms(NAME_WAIT_MS);
    static uint8_t SCAN_PSRAM r[600];
    while (!(dns_done && mdns_done && nb_done) && !time_reached(limit)) {
        uint8_t from[4];
        uint16_t port;
        int len = w5500_recvfrom(SOCK_DNS, r, sizeof r, from, &port);
        if (len > 0) {
            if (len > (int)sizeof r) len = sizeof r;
            if (port == 53) {
                if (ptr_answer(r, len, id, got_dns, NAME_LEN) || --asked_dns <= 0) dns_done = true;
            } else if (memcmp(from, ip, 4) == 0 && port == MDNS_PORT) {
                ptr_answer(r, len, -1, got_mdns, NAME_LEN);
                mdns_done = true;
            } else if (memcmp(from, ip, 4) == 0 && port == NBNS_PORT) {
                nbstat_answer(r, len, id, got_nb, NAME_LEN);
                nb_done = true;
            }
            continue;
        }
        if (net_idle) net_idle();
        else sleep_us(500);
    }
    w5500_socket_close(SOCK_DNS);
    const char *best = got_dns[0] ? got_dns : got_mdns[0] ? got_mdns : got_nb;
    snprintf(h->name, NAME_LEN, "%s", best);
}

static void cmd_netscan(const char *args) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
    if (!SCAN_READY()) { printf(ANSI_RED "netscan needs PSRAM, which wasn't found" ANSI_RESET "\n"); return; }
    if (!net_ready()) { printf("netscan: no network yet (no link or no address)\n"); return; }
    while (*args == ' ') args++;
    bool names = false;                         // -r: look up names too (nmap's -R)
    if ((args[0] == '-' || args[0] == '/') && (args[1] == 'r' || args[1] == 'R') && (args[2] == '\0' || args[2] == ' ')) {
        names = true;
        args += 2;
    }
    uint32_t first, last;
    if (!scan_range(args, &first, &last)) return;

    // Sockets for the scan: 1 (ping, DNS) always; the web server's extra
    // sockets that have no browser on them (it lends them, and goes on with
    // the rest); and a server's sockets while that server is off (they're
    // closed then). FTP's two go together: the control socket may open the
    // data one any time.
    int socks[W5500_SOCKETS], nsocks = 0;
    socks[nsocks++] = SOCK_PING;
    int lent[W5500_SOCKETS];
    httpd_lend_sockets(lent, W5500_SOCKETS);
    for (int n = 2; n < W5500_SOCKETS; n++) {
        if (n == 4 || n == 5) continue;
        if (w5500_socket_status(n) == W5500_SOCK_CLOSED) socks[nsocks++] = n;
    }
    if (w5500_socket_status(4) == W5500_SOCK_CLOSED && w5500_socket_status(5) == W5500_SOCK_CLOSED) {
        socks[nsocks++] = 4;
        socks[nsocks++] = 5;
    }

    uint32_t count = last - first + 1;
    uint32_t mine = get32(my_ip);
    uint8_t a[4], b[4];
    put32(a, first);
    put32(b, last);
    printf("Scanning %s to %s: %lu addresses, %d at a time\n(any key stops)\n",
           ipstr(a), ipstr(b), (unsigned long)count, nsocks);

    uint16_t old_rtr;
    uint8_t old_rcr;
    w5500_get_retry(&old_rtr, &old_rcr);
    w5500_set_retry(SCAN_RTR, SCAN_RCR);
    for (int i = 0; i < nsocks; i++)
        w5500_socket_open(socks[i], W5500_MODE_UDP, (uint16_t)(49152 + rand32() % 16000), 0);

    uint32_t asking[W5500_SOCKETS];             // the address each socket is waiting on (0 = idle)
    uint64_t since[W5500_SOCKETS];
    memset(asking, 0, sizeof asking);
    uint32_t next = first, done = 0;
    int found = 0;
    bool full = false;
    uint64_t start = time_us_64();
    absolute_time_t next_progress = make_timeout_time_ms(500);
    static const uint8_t probe[1] = { 0 };
    bool stopped = false;

    while (done < count && !stopped) {
        for (int i = 0; i < nsocks; i++) {
            int n = socks[i];
            if (asking[i] == 0) {
                while (next <= last && next == mine) {       // this board: no need to ask
                    if (found < SCAN_HOSTS) {
                        scan_host_t *h = &hosts[found++];
                        h->ip = mine;
                        memcpy(h->mac, mac, 6);
                        h->ms = 0xFFFF;
                    }
                    next++; done++;
                }
                if (next > last) continue;
                uint8_t ip[4];
                put32(ip, next);
                if (w5500_send_start(n, probe, sizeof probe, ip, SCAN_PORT)) {
                    asking[i] = next++;
                    since[i] = time_us_64();
                }
                continue;
            }
            int r = w5500_send_result(n);
            if (r == 0) continue;
            if (r > 0) {
                if (found < SCAN_HOSTS) {
                    scan_host_t *h = &hosts[found++];
                    h->ip = asking[i];
                    w5500_peer_mac(n, h->mac);
                    uint64_t ms = (time_us_64() - since[i] + 500) / 1000;
                    h->ms = (uint16_t)(ms < 9999 ? ms : 9999);
                } else full = true;
            }
            asking[i] = 0;
            done++;
        }
        if (time_reached(next_progress)) {      // progress, on one line that is written over
            next_progress = make_timeout_time_ms(500);
            printf("\r  %lu of %lu checked, %d found ", (unsigned long)done, (unsigned long)count, found);
        }
        if (console_key_pressed()) stopped = true;
        if (net_idle) net_idle();
        else sleep_us(500);
    }
    for (int i = 0; i < nsocks; i++) w5500_socket_close(socks[i]);
    w5500_set_retry(old_rtr, old_rcr);
    httpd_return_sockets();
    uint32_t ms = (uint32_t)((time_us_64() - start) / 1000);

    // In address order (they finish out of order)
    for (int i = 1; i < found; i++) {
        scan_host_t t = hosts[i];
        int j = i - 1;
        while (j >= 0 && hosts[j].ip > t.ip) { hosts[j + 1] = hosts[j]; j--; }
        hosts[j + 1] = t;
    }
    for (int i = 0; i < found; i++) hosts[i].name[0] = '\0';
    if (names && !stopped && found > 0) {
        for (int i = 0; i < found && !stopped; i++) {
            printf("\r  Asking for names: %d of %d          ", i + 1, found);
            if (hosts[i].ms != 0xFFFF) name_lookup(&hosts[i]);
            else snprintf(hosts[i].name, NAME_LEN, "%s", DHCP_HOSTNAME);
            if (console_key_pressed()) stopped = true;
        }
    }
    printf("\r                                        \r");

    uint32_t gw = get32(my_gw), dns = get32(my_dns);
    printf("  Address          MAC address        Time   %s\n", names ? "Name" : "");
    for (int i = 0; i < found; i++) {
        scan_host_t *h = &hosts[i];
        uint8_t ip[4];
        put32(ip, h->ip);
        char time_s[8], name[48];
        if (h->ms == 0xFFFF) snprintf(time_s, sizeof time_s, "-");
        else snprintf(time_s, sizeof time_s, "%u ms", h->ms);
        const char *what = h->ip == mine ? "this board" : h->ip == gw ? "gateway" : h->ip == dns ? "DNS server" : NULL;
        if (what && h->name[0]) snprintf(name, sizeof name, "%s (%s)", h->name, what);
        else snprintf(name, sizeof name, "%s", what ? what : h->name);
        printf("  %-16s %02X:%02X:%02X:%02X:%02X:%02X  %-6s %.34s\n", ipstr(ip),
               h->mac[0], h->mac[1], h->mac[2], h->mac[3], h->mac[4], h->mac[5], time_s, name);
    }
    printf("%d of %lu addresses answered (%lu.%lu s)%s\n", found, (unsigned long)done,
           (unsigned long)(ms / 1000), (unsigned long)(ms % 1000 / 100), stopped ? ANSI_YELLOW ", stopped" ANSI_RESET : "");
    if (full) printf(ANSI_YELLOW "Only the first %d devices are listed" ANSI_RESET "\n", SCAN_HOSTS);
}

bool net_handle(const char *line) {
    if (strncmp(line, "netscan", 7) == 0 && (line[7] == '\0' || line[7] == ' ')) {
        cmd_netscan(line + 7);
        return true;
    }
    if (strncmp(line, "netstat", 7) == 0 && (line[7] == '\0' || line[7] == ' ')) {
        const char *a = line + 7;
        while (*a == ' ') a++;
        if (*a && strcmp(a, "-a") != 0 && strcmp(a, "/a") != 0) { printf("Usage: netstat [-a]   (-a: closed sockets too)\n"); return true; }
        cmd_netstat(*a != '\0');
        return true;
    }
    if (strncmp(line, "ping", 4) == 0 && (line[4] == '\0' || line[4] == ' ')) {
        char host[64];
        int count = 4;
        if (sscanf(line + 4, "%63s %d", host, &count) < 1) {
            printf("Usage: ping HOST [COUNT]   e.g. ping 192.168.1.1, ping google.com 10\n");
            return true;
        }
        if (count < 1) count = 1;
        if (count > 1000) count = 1000;
        do_ping(host, count);
        return true;
    }

    if (strncmp(line, "net", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    const char *args = line + 3;
    while (*args == ' ') args++;

    if (*args == '\0' || strcmp(args, "status") == 0) {
        print_status();
    } else if (strcmp(args, "dhcp") == 0) {
        cmd_dhcp();
    } else if (strncmp(args, "ip ", 3) == 0 || strcmp(args, "ip") == 0) {
        char buf[96];
        strncpy(buf, args + 2, sizeof buf - 1);
        buf[sizeof buf - 1] = '\0';
        cmd_static(buf);
    } else if (strncmp(args, "probe cs", 8) == 0 && (args[8] == '\0' || args[8] == ' ')) {
        int slot = SPIBUS_SLOT_W5500;
        if (args[8] == ' ') slot = atoi(args + 9);
        if (slot < 0 || slot > 7) printf("Slot must be 0-7\n");
        else cmd_probe_cs((unsigned)slot);
    } else if (strncmp(args, "spi", 3) == 0 && (args[3] == '\0' || args[3] == ' ')) {
        const char *a = args + 3;
        while (*a == ' ') a++;
        cmd_spi(a);
    } else if (strcmp(args, "probe") == 0) {
        cmd_probe();
    } else if (strcmp(args, "reset") == 0) {
        if (chip_start()) {
            printf("W5500 reset: ready, link %s\n", link_up ? "up" : "being checked");
        } else {
            printf(ANSI_RED "W5500 not found" ANSI_RESET " (version register read 0x%02X)\n", w5500_version());
        }
    } else {
        print_net_help();
    }
    return true;
}
