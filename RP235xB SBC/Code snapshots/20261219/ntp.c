// ntp.c - set the DS3231 from a time server (SNTP)
//
// One request, one reply: the server's transmit time plus half the round
// trip gives UTC at the moment the reply arrived. The command then waits for
// the start of the next whole second and writes the clock, since writing the
// DS3231's seconds register restarts its one-second count. The result is
// within a few milliseconds of the server.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "console.h"
#include "eeprom.h"
#include "rtc.h"
#include "w5500.h"
#include "net.h"
#include "ntp.h"

#define SOCK                1           // the DNS lookup's socket, shared with ping (see ntp.h)
#define NTP_PORT            123
#define WAIT_NETWORK_MS     20000       // at start-up DHCP takes a few seconds
#define TRIES               2           // questions to one server
#define SERVERS             4           // addresses tried (pool.ntp.org gives four; some don't answer)
#define SETTLE_MS           1500        // after waiting for DHCP: let the network finish settling
#define REPLY_TIMEOUT_MS    1500
#define NTP_UNIX_OFFSET     2208988800ULL   // seconds from 1900 to 1970

enum { RULE_NONE, RULE_US, RULE_EU };
static const char *const rule_names[] = { "none", "us", "eu" };

static void (*idle_hook)(void);
static int  zone_quarters;              // offset from UTC in quarter hours (-6 h = -24)
static int  zone_rule = RULE_NONE;
static bool zone_saved;

void ntp_set_idle_hook(void (*fn)(void)) { idle_hook = fn; }

// ---------------------------------------------------------------------------
// The zone, kept in the EEPROM: 'Z', offset (signed quarter hours), rule, check
// ---------------------------------------------------------------------------

static uint8_t zone_check(uint8_t off, uint8_t rule) { return (uint8_t)('Z' ^ off ^ rule ^ 0xA5); }

void ntp_init(void) {
    uint8_t r[4];
    zone_saved = false;
    if (!eeprom_present() || !eeprom_read(NTP_EEPROM_ADDR, r, sizeof r)) return;
    int8_t off = (int8_t)r[1];
    if (r[0] != 'Z' || r[2] > RULE_EU || off < -48 || off > 56 || r[3] != zone_check(r[1], r[2])) return;
    zone_quarters = off;
    zone_rule = r[2];
    zone_saved = true;
}

static bool zone_save(void) {
    uint8_t want[4] = { 'Z', (uint8_t)(int8_t)zone_quarters, (uint8_t)zone_rule, 0 }, have[4];
    want[3] = zone_check(want[1], want[2]);
    return eeprom_present() && eeprom_write(NTP_EEPROM_ADDR, want, sizeof want) &&
           eeprom_read(NTP_EEPROM_ADDR, have, sizeof have) && memcmp(want, have, sizeof want) == 0;
}

void ntp_get_zone(int *quarters, int *rule) {
    if (quarters) *quarters = zone_quarters;
    if (rule) *rule = zone_rule;
}

bool ntp_set_zone(int quarters, int rule) {
    if (quarters < -48 || quarters > 56 || rule < RULE_NONE || rule > RULE_EU) return false;
    zone_quarters = quarters;
    zone_rule = rule;
    if (!zone_save()) return false;
    zone_saved = true;
    return true;
}

// ---------------------------------------------------------------------------
// Calendar (days since 1970-01-01, proleptic Gregorian)
// ---------------------------------------------------------------------------

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (*m <= 2));
}

// Day of the month of the n-th (1-based; 0 = last) Sunday of a month
static unsigned nth_sunday(int y, unsigned m, int n) {
    if (n > 0) {
        int64_t first = days_from_civil(y, m, 1);
        unsigned wd = (unsigned)((first + 4) % 7);          // 1970-01-01 was a Thursday (4)
        return 1 + (7 - wd) % 7 + 7 * (unsigned)(n - 1);
    }
    static const unsigned len[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    unsigned last = len[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
    int64_t ld = days_from_civil(y, m, last);
    return last - (unsigned)((ld + 4) % 7);
}

// Is daylight time in force at this UTC moment (Unix seconds)?
static bool daylight_at(int64_t utc) {
    if (zone_rule == RULE_NONE) return false;
    int y; unsigned m, d;
    civil_from_days(utc / 86400, &y, &m, &d);
    int64_t std = (int64_t)zone_quarters * 900;
    int64_t start, end;
    if (zone_rule == RULE_US) {         // 2:00 local standard time, 2nd Sunday in March, to
        start = days_from_civil(y, 3, nth_sunday(y, 3, 2)) * 86400 + 2 * 3600 - std;
        end   = days_from_civil(y, 11, nth_sunday(y, 11, 1)) * 86400 + 1 * 3600 - std;  // 2:00 daylight, 1st Sunday in November
    } else {                            // 01:00 UTC, last Sunday in March to last Sunday in October
        start = days_from_civil(y, 3, nth_sunday(y, 3, 0)) * 86400 + 3600;
        end   = days_from_civil(y, 10, nth_sunday(y, 10, 0)) * 86400 + 3600;
    }
    return utc >= start && utc < end;
}

static int64_t local_offset(int64_t utc) {
    return (int64_t)zone_quarters * 900 + (daylight_at(utc) ? 3600 : 0);
}

int64_t ntp_utc_to_local(int64_t utc) { return utc + local_offset(utc); }
int64_t ntp_local_to_utc(int64_t local) {
    int64_t guess = local - (int64_t)zone_quarters * 900;      // standard time first
    return local - local_offset(guess);
}

static void zone_text(char *out, size_t n, bool daylight) {
    int q = zone_quarters + (daylight ? 4 : 0);
    int a = abs(q);
    if (a % 4) snprintf(out, n, "UTC%c%d:%02d", q < 0 ? '-' : '+', a / 4, (a % 4) * 15);
    else if (a) snprintf(out, n, "UTC%c%d", q < 0 ? '-' : '+', a / 4);
    else snprintf(out, n, "UTC");
}

static void show_zone(void) {
    char z[16];
    zone_text(z, sizeof z, false);
    printf("Time zone : %s%s, daylight saving %s\n", z, zone_saved ? "" : " (not set)",
           zone_rule == RULE_US ? "by US rules" : zone_rule == RULE_EU ? "by EU rules" : "none");
    if (!zone_saved) printf("Set it with 'ntp zone HOURS [us|eu|none]', e.g. 'ntp zone -6 us'\n");
}

// ---------------------------------------------------------------------------
// The query
// ---------------------------------------------------------------------------

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// NTP timestamp (seconds since 1900 . fraction) to microseconds since 1970
static int64_t ntp_to_unix_us(const uint8_t *p) {
    uint64_t s = rd32(p), f = rd32(p + 4);
    return (int64_t)((s - NTP_UNIX_OFFSET) * 1000000ULL + ((f * 1000000ULL) >> 32));
}

typedef struct {
    int64_t utc_us;             // UTC at 'at'
    uint64_t at;                // time_us_64() when the reply arrived
    uint32_t rtt_us;
    int stratum;
} reply_t;

static bool ask(const uint8_t server[4], reply_t *out) {
    for (int t = 0; t < TRIES; t++) {
        uint16_t port = (uint16_t)(49152 + (time_us_32() % 16000));
        if (!w5500_socket_open(SOCK, W5500_MODE_UDP, port, 0)) return false;
        uint8_t q[48] = { 0x23 };                       // leap 0, version 4, mode 3 (client)
        uint32_t tag = time_us_32() ^ 0x5A5AA5A5u;      // our "transmit time": the reply must echo it
        q[40] = (uint8_t)(tag >> 24); q[41] = (uint8_t)(tag >> 16); q[42] = (uint8_t)(tag >> 8); q[43] = (uint8_t)tag;
        uint64_t sent = time_us_64();
        bool got = false;
        if (w5500_sendto(SOCK, q, sizeof q, server, NTP_PORT)) {
            absolute_time_t limit = make_timeout_time_ms(REPLY_TIMEOUT_MS);
            uint8_t r[68];
            while (!got && !time_reached(limit)) {
                int len = w5500_recvfrom(SOCK, r, sizeof r, NULL, NULL);
                if (len < 0) { sleep_us(200); continue; }
                uint64_t at = time_us_64();
                if (len < 48 || (r[0] & 7) != 4 || (r[0] >> 6) == 3) continue;   // not a server reply, or unsynchronized
                if (r[1] == 0 || r[1] > 15) continue;                           // "kiss of death" or bad stratum
                if (memcmp(&r[24], &q[40], 8) != 0) continue;                    // not the answer to our question
                int64_t t2 = ntp_to_unix_us(&r[32]), t3 = ntp_to_unix_us(&r[40]);
                uint64_t rtt = at - sent;
                int64_t held = t3 - t2;                         // time the server spent on it
                if (held < 0 || (uint64_t)held > rtt) held = 0;
                out->utc_us = t3 + (int64_t)((rtt - (uint64_t)held) / 2);
                out->at = at;
                out->rtt_us = (uint32_t)rtt;
                out->stratum = r[1];
                got = true;
            }
        }
        w5500_socket_close(SOCK);
        if (got) return true;
    }
    return false;
}

static void print_time(int64_t local) {
    int y; unsigned m, d;
    civil_from_days(local / 86400, &y, &m, &d);
    int sec = (int)(local % 86400);
    int h = sec / 3600, mi = sec / 60 % 60, s = sec % 60;
    static const char *const wd[] = { "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed" };
    printf("%s %04d-%02u-%02u %d:%02d:%02d %s", wd[(local / 86400) % 7], y, m, d,
           h % 12 ? h % 12 : 12, mi, s, h < 12 ? "AM" : "PM");
}

static void sync(const char *server_name) {
    if (!rtc_present()) { printf(ANSI_RED "No RTC found" ANSI_RESET " (DS3231)\n"); return; }
    if (!w5500_present()) { printf(ANSI_RED "No network" ANSI_RESET ": the W5500 wasn't found\n"); return; }

    if (!net_ready()) {
        printf("Waiting for the network...\n");
        absolute_time_t limit = make_timeout_time_ms(WAIT_NETWORK_MS);
        while (!net_ready() && !time_reached(limit)) {
            if (idle_hook) idle_hook();
            else sleep_ms(5);
        }
        if (!net_ready()) {
            printf(ANSI_YELLOW "No network after %d s: clock not set" ANSI_RESET "\n", WAIT_NETWORK_MS / 1000);
            return;
        }
        absolute_time_t settle = make_timeout_time_ms(SETTLE_MS);
        while (!time_reached(settle)) {
            if (idle_hook) idle_hook();
            else sleep_ms(5);
        }
    }

    uint8_t ips[SERVERS][4];
    int count = net_resolve_all(server_name, ips, SERVERS);
    if (count == 0) {
        printf(ANSI_RED "Can't find %s" ANSI_RESET " (DNS)\n", server_name);
        return;
    }
    reply_t r;
    int k = 0;
    for (; k < count; k++) {
        if (ask(ips[k], &r)) break;
        printf(ANSI_YELLOW "No answer from %u.%u.%u.%u%s" ANSI_RESET "\n", ips[k][0], ips[k][1], ips[k][2], ips[k][3],
               k + 1 < count ? ", trying another" : "");
    }
    if (k == count) {
        printf(ANSI_RED "No answer from %s" ANSI_RESET ": clock not set\n", server_name);
        return;
    }
    const uint8_t *ip = ips[k];

    // What the clock said before, for the report (in UTC, under the current zone)
    rtc_datetime_t old;
    bool had_old = rtc_get(&old) && !rtc_lost_power();
    int64_t old_local = had_old ? days_from_civil(old.year, old.month, old.day) * 86400 +
                                  old.hour * 3600 + old.minute * 60 + old.second : 0;

    // Wait for the next whole second, then set it
    int64_t now = r.utc_us + (int64_t)(time_us_64() - r.at);
    int64_t next = (now / 1000000 + 1) * 1000000;
    if (next - now < 20000) next += 1000000;            // leave time to get there
    sleep_us((uint64_t)(next - now - 300));             // the I2C write takes a few hundred us
    int64_t utc = next / 1000000;
    int64_t local = utc + local_offset(utc);

    rtc_datetime_t t;
    int y; unsigned m, d;
    civil_from_days(local / 86400, &y, &m, &d);
    t.year = (uint16_t)y; t.month = (uint8_t)m; t.day = (uint8_t)d;
    int sec = (int)(local % 86400);
    t.hour = (uint8_t)(sec / 3600); t.minute = (uint8_t)(sec / 60 % 60); t.second = (uint8_t)(sec % 60);
    if (!rtc_set(&t)) { printf(ANSI_RED "Could not set the RTC" ANSI_RESET "\n"); return; }

    char z[16];
    bool dl = daylight_at(utc);
    zone_text(z, sizeof z, dl);
    printf("Time server : %s (%u.%u.%u.%u), stratum %d, round trip %lu ms\n", server_name,
           ip[0], ip[1], ip[2], ip[3], r.stratum, (unsigned long)((r.rtt_us + 500) / 1000));
    printf("Clock set   : ");
    print_time(local);
    printf(", %s%s\n", z, zone_rule == RULE_NONE ? "" : dl ? " (daylight time)" : " (standard time)");
    if (had_old) {
        int64_t then = now / 1000000;                   // UTC when the old time was read
        int64_t diff = old_local - (then + local_offset(then));
        if (diff > 1 || diff < -1)
            printf("It was      : %lld s %s\n", (long long)(diff < 0 ? -diff : diff), diff > 0 ? "fast" : "slow");
        else
            printf("It was      : right to within a second\n");
    } else {
        printf("It was      : not set (or the RTC had lost power)\n");
    }
    if (!zone_saved) printf(ANSI_YELLOW "No time zone set: the clock is in UTC." ANSI_RESET
                            "\nSet the zone with 'ntp zone HOURS [us|eu|none]', e.g. 'ntp zone -6 us'.\n");
}

// ---------------------------------------------------------------------------
// Command
// ---------------------------------------------------------------------------

static void usage(void) {
    printf("Usage: ntp [SERVER]          set the clock from a time server\n");
    printf("                             (default %s); waits for the network,\n", NTP_DEFAULT_SERVER);
    printf("                             so it can go in \\AUTOEXEC.BAT\n");
    printf("       ntp zone              show the time zone\n");
    printf("       ntp zone HOURS [RULE] set it: hours from UTC (-6, 5.5, ...) and the\n");
    printf("                             daylight saving rule (us, eu or none); saved\n");
}

static void cmd_zone(char *args) {
    while (*args == ' ') args++;
    if (!*args) { show_zone(); return; }
    char *end;
    double h = strtod(args, &end);
    if (end == args || (*end && *end != ' ') || h < -12 || h > 14 || fabs(h * 4 - round(h * 4)) > 1e-6) {
        printf("Usage: ntp zone HOURS [us|eu|none]   (HOURS -12 to 14, in quarter hours)\n");
        return;
    }
    int rule = zone_rule;
    while (*end == ' ') end++;
    if (*end) {
        rule = -1;
        for (int i = 0; i <= RULE_EU; i++) if (strcmp(end, rule_names[i]) == 0) rule = i;
        if (rule < 0) { printf("Daylight saving rule: us, eu or none\n"); return; }
    } else if (!zone_saved) {
        rule = RULE_NONE;
    }
    zone_quarters = (int)lround(h * 4);
    zone_rule = rule;
    if (!zone_save()) printf(ANSI_YELLOW "Not saved: the EEPROM didn't take it" ANSI_RESET "\n");
    else zone_saved = true;
    show_zone();
    printf("Run 'ntp' to set the clock in this zone.\n");
}

bool ntp_handle(const char *line) {
    if (strncmp(line, "ntp", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    char args[96];
    strncpy(args, line + 3, sizeof args - 1);
    args[sizeof args - 1] = '\0';
    char *a = args;
    while (*a == ' ') a++;
    char *e = a + strlen(a);
    while (e > a && e[-1] == ' ') *--e = '\0';

    if (strcmp(a, "?") == 0 || strcmp(a, "help") == 0) usage();
    else if (strncmp(a, "zone", 4) == 0 && (a[4] == '\0' || a[4] == ' ')) cmd_zone(a + 4);
    else if (strchr(a, ' ')) usage();
    else sync(*a ? a : NTP_DEFAULT_SERVER);
    return true;
}
