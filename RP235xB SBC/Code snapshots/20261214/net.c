#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "hardware/spi.h"
#include "console.h"
#include "gpioctl.h"
#include "spibus.h"
#include "w5500.h"
#include "net.h"

// W5500 sockets used here
#define SOCK_DHCP           0
#define SOCK_PING           1
#define SOCK_DNS            2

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

    dhcp = DHCP_WAIT_LINK;
    if (!chip_start()) {
        printf("W5500: not found (version register read 0x%02X); 'net probe' checks\n", w5500_version());
        return;
    }
    printf("W5500: ready, MAC %02X:%02X:%02X:%02X:%02X:%02X, link %s\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], link_up ? "up" : "being checked");
}

void net_task(void) {
    if (!started) return;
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
    if (parse_ip(name, ip)) return true;
    if (!net_ready() || ip_zero(my_dns)) return false;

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

    if (!w5500_socket_open(SOCK_DNS, W5500_MODE_UDP, (uint16_t)(49152 + rand32() % 16000), 0)) return false;
    bool found = false;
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
            for (int k = 0; k < an && i >= 0 && i < len; k++) {
                i = dns_skip_name(r, len, i);
                if (i < 0 || i + 10 > len) break;
                uint16_t type = (uint16_t)((r[i] << 8) | r[i + 1]);
                uint16_t rdlen = (uint16_t)((r[i + 8] << 8) | r[i + 9]);
                i += 10;
                if (i + rdlen > len) break;
                if (type == 1 && rdlen == 4) {  // an A record (CNAMEs before it are skipped)
                    memcpy(ip, &r[i], 4);
                    found = true;
                    break;
                }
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
    printf("W5500       : version 0x%02X, SPI0 slot %d at %.2f MHz ('net spi MHZ' changes it)\n",
           w5500_version(), SPIBUS_SLOT_W5500, w5500_spi_actual_hz() / 1e6);
    printf("MAC         : %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    if (link_up)
        printf("Link        : " ANSI_BGREEN "up" ANSI_RESET ", %s, %s duplex\n",
               w5500_link_100m() ? "100 Mbps" : "10 Mbps", w5500_link_full_duplex() ? "full" : "half");
    else
        printf("Link        : " ANSI_YELLOW "%s" ANSI_RESET "\n",
               link_settling ? "being checked (the chip has just started)" : "down (no cable or no switch)");

    printf("Address     : %s", dhcp_state_name[dhcp]);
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
               fast_ok ? "" : " But not at the full speed: lower it with 'net spi MHZ' (default: W5500_SPI_HZ in w5500.h).");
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
//   buffer:    256 bytes in socket 7's transmit buffer (a longer burst)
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
    uint8_t block = which == 0 ? 0 : 7 * 4 + 2;         // common registers / socket 7's TX buffer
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

static void cmd_spi(const char *arg) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
    if (*arg == '\0') {
        printf("W5500 SPI speed: %.2f MHz (asked for %.2f; SPI0 divides 126 MHz by an even number)\n",
               w5500_spi_actual_hz() / 1e6, w5500_spi_hz() / 1e6);
        printf("Usage: net spi MHZ   try a speed, e.g. 15.75, 21 or 31.5 (checked before it is kept)\n");
        printf("       The start-up speed is W5500_SPI_HZ in w5500.h.\n");
        return;
    }
    float mhz = strtof(arg, NULL);
    if (mhz < 0.1f || mhz > 33.4f) { printf("net spi: give a speed from 0.1 to 33.3 MHz\n"); return; }

    // Which checks work at the speed in use now?
    spi_rand = time_us_32() | 1;
    static const char *const names[2] = { "registers", "buffer" };
    bool usable[2];
    int n_usable = 0;
    for (int w = 0; w < 2; w++) {
        usable[w] = spi_check(w, SPI_BASE_ROUNDS) == 0;
        if (usable[w]) n_usable++;
    }
    if (spi_check(2, SPI_BASE_ROUNDS) != 0) {
        printf(ANSI_RED "The W5500 isn't reading correctly at the current speed" ANSI_RESET " (%.2f MHz): try 'net reset'\n",
               w5500_spi_actual_hz() / 1e6);
        return;
    }

    uint32_t old = w5500_spi_hz();
    w5500_set_spi_hz((uint32_t)(mhz * 1e6f + 0.5f));
    unsigned errors = spi_check(2, SPI_TEST_ROUNDS);    // reads only
    for (int w = 0; w < 2; w++) if (usable[w]) errors += spi_check(w, SPI_TEST_ROUNDS);
    uint32_t actual = w5500_spi_actual_hz();

    printf("Checks at %.2f MHz: %d reads of the version register", actual / 1e6, SPI_TEST_ROUNDS);
    for (int w = 0; w < 2; w++) if (usable[w]) printf(", %d write/read rounds (%s)", SPI_TEST_ROUNDS, names[w]);
    printf("\n");
    if (errors == 0) {
        printf(ANSI_BGREEN "OK" ANSI_RESET ": no errors. %.2f MHz is in use now (until restart).\n", actual / 1e6);
        if (n_usable == 0)
            printf(ANSI_YELLOW "Note" ANSI_RESET ": neither write/read check works on this chip, so only reading was\n"
                   "tested. Confirm with 'ping' and a telnet session before relying on this speed.\n");
    } else {
        w5500_set_spi_hz(old);
        spi_check(2, 1);                                // one access, so the speed shown is the restored one
        printf(ANSI_RED "%u errors" ANSI_RESET ": back to %.2f MHz\n", errors, w5500_spi_actual_hz() / 1e6);
    }
}

static void print_net_help(void) {
    printf("Network (W5500 on the SPI0 bus):\n");
    printf("  net                    Status: link, address, gateway, DNS\n");
    printf("  net dhcp               Get an address from DHCP (the start-up default)\n");
    printf("  net ip ADDR[/BITS] [MASK [GATEWAY [DNS]]]\n");
    printf("                         Static address, e.g. net ip 192.168.1.50/24\n");
    printf("                         (mask /24, gateway x.x.x.1, DNS = gateway by default)\n");
    printf("  net reset              Reset the W5500 and set it up again\n");
    printf("  net spi [MHZ]          Show or change the W5500's SPI speed (checked before use)\n");
    printf("  net probe              Check the W5500 connection step by step\n");
    printf("  net probe cs [SLOT]    Hold an SPI0 chip select low for 15 s, to measure it\n");
    printf("                         (default slot 7 = W5500; 0 = LCD)\n");
    printf("  ping HOST [COUNT]      Ping an address or name (default 4; any key stops)\n");
    printf("  The W5500 answers pings to this board by itself once it has an address.\n");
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

    if (started) w5500_socket_close(SOCK_DHCP);
    dhcp = DHCP_OFF;
    memcpy(my_ip, ip, 4);
    memcpy(my_mask, mask, 4);
    memcpy(my_gw, gw, 4);
    memcpy(my_dns, dns, 4);
    if (started) apply_ip();
    printf("Static address %s, mask %s\n", ipstr(ip), ipstr(mask));
    printf("Gateway %s, DNS %s\n", ipstr(gw), ipstr(dns));
    printf("(Not saved: the next boot uses DHCP again.)\n");
}

static void cmd_dhcp(void) {
    if (!started) { printf(ANSI_RED "W5500 not found" ANSI_RESET "\n"); return; }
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

bool net_handle(const char *line) {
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
