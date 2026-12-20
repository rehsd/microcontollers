// webcon.c - the web page's Console tab: a console session with a browser
// as its terminal (see webcon.h)
//
// Output for the session goes into a ring buffer that counts every byte ever
// written (seq). The page asks for "everything from byte N on" and keeps
// track of N itself, so a reply that is lost or repeated does no harm.

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#ifndef HTTPD_HOST_TEST
#include "pico/stdio/driver.h"
#endif
#include "console.h"
#include "webcon.h"

#ifdef HTTPD_HOST_TEST
#define WC_PSRAM
#define WC_PSRAM_READY()    true
#define WC_RANDOM(p, n)     do { for (size_t i_ = 0; i_ < (n); i_++) (p)[i_] = (uint8_t)rand(); } while (0)
#include <stdlib.h>
#else
#include "psramctl.h"
#include "pwhash.h"
#define WC_PSRAM            __uninitialized_psram("webcon")     // internal RAM is scarce
#define WC_PSRAM_READY()    psramctl_ready()
#define WC_RANDOM(p, n)     pwhash_random((p), (n))
#endif

static uint8_t  WC_PSRAM ring[WEBCON_RING];
static uint32_t seq;                    // bytes written to the ring, ever (wraps after 4 GB: fine)
static bool     open_now;
static uint32_t token;
static uint8_t  peer[4];
static absolute_time_t last_seen;

static const char *ip_text(const uint8_t ip[4]) {
    static char t[16];
    snprintf(t, sizeof t, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return t;
}

// stdio driver: everything printed for the web session arrives here
static void web_out_chars(const char *buf, int len) {
    if (!open_now) return;
    for (int i = 0; i < len; i++) ring[seq++ % WEBCON_RING] = (uint8_t)buf[i];
}

static stdio_driver_t web_driver = {
    .out_chars = web_out_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = true,               // the page's terminal wants CR LF, like telnet
#endif
};

static void end_session(const char *why) {
    open_now = false;
    console_session_close(CONSOLE_WEB);
    console_notify("Web console: %s closed%s%s\n", ip_text(peer), why ? ": " : "", why ? why : "");
}

int webcon_open(const uint8_t ip[4], bool take, uint32_t *tok, uint32_t *at, uint8_t busy_ip[4]) {
    if (!WC_PSRAM_READY()) return WEBCON_NO_PSRAM;
    if (open_now) {
        if (!take) { memcpy(busy_ip, peer, 4); return WEBCON_BUSY; }
        end_session("taken over by another browser");
    }
    if (console_session_closing(CONSOLE_WEB)) return WEBCON_CLOSING;
    do { WC_RANDOM((uint8_t *)&token, sizeof token); } while (token == 0);
    memcpy(peer, ip, 4);
    last_seen = get_absolute_time();
    open_now = true;
    *at = seq;                           // the page starts here: the banner comes next
    *tok = token;
    console_notify("Web console: opened from %s\n", ip_text(peer));
    console_session_open(CONSOLE_WEB, &web_driver);
    return WEBCON_OK;
}

static bool mine(uint32_t t) {
    if (!open_now || t != token) return false;
    last_seen = get_absolute_time();
    return true;
}

int webcon_read(uint32_t t, uint32_t since, uint8_t *buf, int max, uint32_t *next, bool *lost) {
    if (!mine(t)) return -1;
    uint32_t oldest = seq > WEBCON_RING ? seq - WEBCON_RING : 0;
    uint32_t have = seq - since;         // bytes after 'since' (unsigned: works across the wrap)
    *lost = false;
    if (have > seq - oldest) {           // older than the ring still holds (or nonsense): start at the oldest kept
        *lost = true;
        since = oldest;
        have = seq - since;
    }
    int n = have < (uint32_t)max ? (int)have : max;
    for (int i = 0; i < n; i++) buf[i] = ring[(since + (uint32_t)i) % WEBCON_RING];
    *next = since + (uint32_t)n;
    return n;
}

int webcon_keys(uint32_t t, const uint8_t *keys, int n) {
    if (!mine(t)) return -1;
    int took = 0;
    while (took < n && console_session_input(CONSOLE_WEB, keys[took])) took++;
    return took;
}

bool webcon_close(uint32_t t) {
    if (!mine(t)) return false;
    end_session(NULL);
    return true;
}

void webcon_close_all(void) {
    if (open_now) end_session("the web server was turned off");
}

void webcon_task(void) {
    if (open_now && absolute_time_diff_us(last_seen, get_absolute_time()) > (int64_t)WEBCON_TIMEOUT_MS * 1000)
        end_session("the page stopped answering");
}

bool webcon_active(uint8_t ip[4]) {
    if (open_now && ip) memcpy(ip, peer, 4);
    return open_now;
}
