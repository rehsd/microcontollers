// Internet radio: an MP3 stream over HTTP (Icecast / SHOUTcast) played on
// the WM8960 by the audio player (player.c), in the background.
//
// radio_play() connects (DNS, TCP, the request, the reply's headers,
// following up to three redirects) and returns. From then on radio_task()
// moves what arrives from the W5500 into a ring in PSRAM (8 s at 128 kbps),
// taking out the station's "now playing" titles (ICY metadata) on the way.
// Playback starts once a few seconds are waiting, and pauses to fill up again
// if the network falls behind.
//
// The socket: FTP's data socket while FTP is off (its 4 KB receive buffer
// keeps the stream flowing), otherwise one borrowed from the web server (with
// the server on it carries on with the other). The bigger the buffer, the
// more the station can send before waiting for us.
//
// Console: radio URL, radio (status), radio stop. Programs: shredos.h v9.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "ppool.h"
#include "pico/stdlib.h"
#include "console.h"
#include "net.h"
#include "w5500.h"
#include "httpd.h"
#include "ftpd.h"
#include "spibus.h"
#include "player.h"
#include "wm8960.h"
#include "radio.h"

#define NET_RING        (128 * 1024)        // compressed bytes waiting: 8 s at 128 kbps
#define START_BYTES     (40 * 1024)         // before playing: about 2.5 s at 128 kbps
#define REFILL_BYTES    (24 * 1024)         // after running dry
#define HEAD_MAX        4096
#define CONNECT_MS      4000
#define REPLY_MS        6000
#define SILENT_MS       10000               // nothing for this long: the station has gone

static uint8_t *net_ring;                   // (from the PSRAM pool while a station plays)
static volatile uint32_t nr_w, nr_r;        // free-running byte counts

static radio_status_t st;
static int sock = -1;
static bool sock_from_web;
static void (*idle)(void);
static uint32_t metaint, to_meta;           // ICY: audio bytes between titles, and until the next
static int meta_left = -1;                  // bytes of the title block still to come (-1: not in one)
static char __uninitialized_psram("radio") meta[512];     // (meta_len of it filled in)
static int meta_len;
static absolute_time_t last_data;
static uint64_t bytes_in;

void radio_set_idle_hook(void (*fn)(void)) { idle = fn; }

// ---------------------------------------------------------------------------
// The ring, read by the player
// ---------------------------------------------------------------------------

static size_t ring_read(uint8_t *buf, size_t max) {
    uint32_t avail = nr_w - nr_r;
    if (max > avail) max = avail;
    for (size_t i = 0; i < max; i++) buf[i] = net_ring[(nr_r + i) % NET_RING];
    nr_r += (uint32_t)max;
    return max;
}

static bool ring_ended(void) { return st.state == RADIO_ERROR || st.state == RADIO_OFF; }

static void ring_put(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) net_ring[(nr_w + i) % NET_RING] = p[i];
    nr_w += (uint32_t)n;
}

// StreamTitle='Artist - Song';StreamUrl='...';
static void take_title(void) {
    meta[meta_len] = '\0';
    const char *t = strstr(meta, "StreamTitle='");
    if (!t) return;
    t += 13;
    const char *e = strstr(t, "';");
    if (!e) e = t + strlen(t);
    size_t n = (size_t)(e - t);
    if (n >= sizeof st.title) n = sizeof st.title - 1;
    memcpy(st.title, t, n);
    st.title[n] = '\0';
    st.title_changes++;
}

// What arrives: audio, with a title block every 'metaint' bytes
static void take(const uint8_t *p, size_t n) {
    bytes_in += n;
    while (n) {
        if (meta_left > 0) {
            size_t k = (size_t)meta_left < n ? (size_t)meta_left : n;
            size_t room = sizeof meta - 1 - (size_t)meta_len;
            memcpy(meta + meta_len, p, k < room ? k : room);
            meta_len += (int)(k < room ? k : room);
            meta_left -= (int)k;
            p += k; n -= k;
            if (meta_left == 0) { take_title(); meta_left = -1; to_meta = metaint; }
            continue;
        }
        if (metaint && to_meta == 0) {                      // the length byte (x16)
            meta_left = *p++ * 16;
            n--;
            meta_len = 0;
            if (meta_left == 0) { meta_left = -1; to_meta = metaint; }
            continue;
        }
        size_t k = n;
        if (metaint && k > to_meta) k = to_meta;
        ring_put(p, k);
        if (metaint) to_meta -= (uint32_t)k;
        p += k; n -= k;
    }
}

// ---------------------------------------------------------------------------
// Connecting
// ---------------------------------------------------------------------------

static void fail(const char *why) {
    snprintf(st.error, sizeof st.error, "%s", why);
    st.state = RADIO_ERROR;
}

static void release_socket(void) {
    if (sock < 0) return;
    w5500_tcp_disconnect(sock);
    if (sock_from_web) httpd_give_back(sock);
    else w5500_socket_close(sock);
    sock = -1;
}

// http://host[:port]/path
static bool split_url(const char *url, char *host, int hn, uint16_t *port, char *path, int pn) {
    if (strncasecmp(url, "https://", 8) == 0) return false;
    if (strncasecmp(url, "http://", 7) == 0) url += 7;
    const char *slash = strchr(url, '/');
    const char *colon = strchr(url, ':');
    if (colon && slash && colon > slash) colon = NULL;
    const char *hend = colon ? colon : slash ? slash : url + strlen(url);
    if (hend == url || hend - url >= hn) return false;
    memcpy(host, url, (size_t)(hend - url));
    host[hend - url] = '\0';
    *port = colon ? (uint16_t)atoi(colon + 1) : 80;
    snprintf(path, (size_t)pn, "%s", slash ? slash : "/");
    return *port != 0;
}

static void wait_a_little(void) {
    if (idle) idle();
    sleep_us(500);
}

// A header's value, from the block of headers (case doesn't matter)
static bool header(const char *head, const char *name, char *out, int n) {
    size_t len = strlen(name);
    for (const char *p = head; (p = strchr(p, '\n')) != NULL; ) {
        p++;
        if (strncasecmp(p, name, len) == 0 && p[len] == ':') {
            p += len + 1;
            while (*p == ' ') p++;
            int k = 0;
            while (*p && *p != '\r' && *p != '\n' && k < n - 1) out[k++] = *p++;
            out[k] = '\0';
            return true;
        }
    }
    return false;
}

// One request; 0 = streaming, 1 = redirected (new URL in 'url'), -1 = failed
static int request(char *url, int url_n) {
    char host[96], path[256];
    uint16_t port;
    if (strncasecmp(url, "https://", 8) == 0) { fail("this station is HTTPS only (not supported yet)"); return -1; }
    if (!split_url(url, host, sizeof host, &port, path, sizeof path)) { fail("not a web address (http://...)"); return -1; }
    st.state = RADIO_CONNECTING;
    uint8_t ip[4];
    if (!net_resolve(host, ip)) { fail("can't find that station's address (DNS)"); return -1; }
    if (sock < 0 && !ftpd_running() && w5500_socket_status(FTP_SOCKET_DATA) == W5500_SOCK_CLOSED) {
        sock = FTP_SOCKET_DATA;
        sock_from_web = false;
    }
    if (sock < 0) { sock = httpd_borrow_socket(); sock_from_web = true; }
    if (sock < 0) { fail("no network socket free (web server busy?)"); return -1; }
    uint16_t src = (uint16_t)(50000 + (time_us_32() % 10000));
    if (!w5500_tcp_connect(sock, ip, port, src, CONNECT_MS)) { fail("the station didn't answer"); return -1; }

    static char __uninitialized_psram("radio") req[512];
    int rn = snprintf(req, sizeof req,
                      "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: shredOS/%s\r\nAccept: */*\r\n"
                      "Icy-MetaData: 1\r\nConnection: close\r\n\r\n", path, host, CURRENT_BUILD_VERSION + 1);   // ("0.20")
    if (w5500_tcp_send(sock, (const uint8_t *)req, (size_t)rn) != (size_t)rn) { fail("couldn't send the request"); return -1; }

    // The reply's headers
    static char __uninitialized_psram("radio") head[HEAD_MAX + 1];      // (internal RAM is scarce)
    int hl = 0;
    absolute_time_t limit = make_timeout_time_ms(REPLY_MS);
    char *end = NULL;
    while (!end) {
        size_t got = hl < HEAD_MAX ? w5500_tcp_recv(sock, (uint8_t *)head + hl, (size_t)(HEAD_MAX - hl)) : 0;
        hl += (int)got;
        head[hl] = '\0';
        end = strstr(head, "\r\n\r\n");
        if (end) break;
        if (hl >= HEAD_MAX) { fail("the station's reply is too long"); return -1; }
        uint8_t s = w5500_socket_status(sock);
        if (!got && s != W5500_SOCK_ESTABLISHED && w5500_tcp_available(sock) == 0) { fail("the station closed the connection"); return -1; }
        if (time_reached(limit)) { fail("the station didn't reply"); return -1; }
        if (!got) wait_a_little();
    }
    end += 4;
    int code = 0;
    const char *sp = strchr(head, ' ');
    if (sp) code = atoi(sp + 1);                            // "HTTP/1.0 200 OK" or "ICY 200 OK"
    char v[160];
    if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
        if (!header(head, "Location", v, sizeof v)) { fail("redirected, but not told where"); return -1; }
        w5500_tcp_disconnect(sock);
        snprintf(url, (size_t)url_n, "%s", v);
        return 1;
    }
    if (code != 200) { snprintf(v, sizeof v, "the station said %d", code); fail(v); return -1; }
    if (header(head, "Content-Type", v, sizeof v) && strncasecmp(v, "audio/mpeg", 10) != 0 && strncasecmp(v, "audio/mp3", 9) != 0) {
        snprintf(st.error, sizeof st.error, "it sends %s; only MP3 streams play", v);
        st.state = RADIO_ERROR;
        return -1;
    }
    st.station[0] = st.genre[0] = '\0';
    header(head, "icy-name", st.station, sizeof st.station);
    header(head, "icy-genre", st.genre, sizeof st.genre);
    if (header(head, "icy-br", v, sizeof v)) st.kbps = atoi(v);
    metaint = header(head, "icy-metaint", v, sizeof v) ? (uint32_t)atoi(v) : 0;
    to_meta = metaint;
    meta_left = -1;
    take((const uint8_t *)end, (size_t)(head + hl - end));  // audio that came with the headers
    return 0;
}

bool radio_play(const char *url_in) {
    radio_stop();
    memset(&st, 0, sizeof st);
    snprintf(st.url, sizeof st.url, "%s", url_in);
    if (!wm8960_present()) { fail("no WM8960 codec"); return false; }
    if (!net_ready()) { fail("the network isn't up (cable? 'net')"); return false; }
    if (!net_ring) { net_ring = ppool_alloc(NET_RING, PP_SYS); ppool_label(net_ring, "radio"); }
    if (!net_ring) { fail("not enough free PSRAM (128 KB): close a window or a program"); return false; }
    nr_w = nr_r = 0;
    bytes_in = 0;
    static char __uninitialized_psram("radio") url[200];
    snprintf(url, sizeof url, "%s", url_in);
    for (int hops = 0; ; hops++) {
        int r = request(url, sizeof url);
        if (r == 0) break;
        if (r < 0 || hops == 3) {
            if (r > 0) fail("too many redirects");
            release_socket();
            return false;
        }
    }
    st.state = RADIO_BUFFERING;
    st.started = time_us_64();
    last_data = get_absolute_time();
    return true;
}

void radio_stop(void) {
    if (player_streaming()) player_stop();
    release_socket();
    if (st.state != RADIO_ERROR) st.state = RADIO_OFF;
    if (net_ring) { ppool_free(net_ring); net_ring = NULL; }
}

// ---------------------------------------------------------------------------
// Background
// ---------------------------------------------------------------------------

// Network -> ring: everything the socket has. Also called by the player
// between MP3 frames, so the socket's small buffer is emptied often.
static void pump(void) {
    if ((st.state != RADIO_BUFFERING && st.state != RADIO_PLAYING) || sock < 0) return;
    if (get_core_num() != 0 || spibus_busy()) return;
    static uint8_t __uninitialized_psram("radio") buf[2048];
    for (int k = 0; k < 8; k++) {
        uint32_t room = NET_RING - (nr_w - nr_r);
        if (room < sizeof buf) break;
        size_t got = w5500_tcp_recv(sock, buf, sizeof buf);
        if (!got) break;
        take(buf, got);
        last_data = get_absolute_time();
    }
}

int radio_socket(void) { return sock; }

void radio_task(void) {
    if (st.state != RADIO_BUFFERING && st.state != RADIO_PLAYING) return;
    if (get_core_num() != 0 || spibus_busy()) return;
    // Stopped from elsewhere ('stop', another sound)
    if (st.state == RADIO_PLAYING && !player_streaming()) { release_socket(); st.state = RADIO_OFF; return; }
    pump();
    uint8_t s = w5500_socket_status(sock);
    bool gone = (s != W5500_SOCK_ESTABLISHED && w5500_tcp_available(sock) == 0) ||
                absolute_time_diff_us(last_data, get_absolute_time()) > SILENT_MS * 1000ll;

    uint32_t waiting = nr_w - nr_r;
    player_info_t pi;
    player_stream_info(&pi);
    if (st.state == RADIO_BUFFERING) {
        if (waiting >= (st.ever_played ? REFILL_BYTES : START_BYTES) || (gone && waiting > 8192)) {
            if (!player_streaming()) {
                const char *err = player_stream_start(st.station[0] ? st.station : "radio", ring_read, ring_ended, pump);
                if (err) { release_socket(); fail(err); return; }
            } else player_set_paused(false);
            st.state = RADIO_PLAYING;
            st.ever_played = true;
        }
    } else if (waiting < 512 && pi.buffered_ms < 100 && !gone) {     // ran dry: fill up again
        player_set_paused(true);
        st.state = RADIO_BUFFERING;
        st.rebuffers++;
    }
    if (gone && waiting < 512 && (st.state == RADIO_BUFFERING || pi.buffered_ms < 50)) {
        if (player_streaming()) player_stop();
        release_socket();
        fail("the station stopped sending");
    }
}

void radio_get_status(radio_status_t *out) {
    *out = st;
    out->buffer_pct = (int)((uint64_t)(nr_w - nr_r) * 100u / NET_RING);
    out->buffered_s = st.kbps ? (int)((nr_w - nr_r) / (uint32_t)(st.kbps * 125)) : 0;
    if (player_streaming()) {
        player_info_t pi;
        player_stream_info(&pi);
        if (pi.kbps) out->kbps = pi.kbps;
        out->hz = pi.hz;
        out->channels = pi.channels;
        out->seconds = pi.played_s;
        out->underruns = pi.underruns;
    }
    out->bytes = bytes_in;
}

bool radio_active(void) { return st.state == RADIO_CONNECTING || st.state == RADIO_BUFFERING || st.state == RADIO_PLAYING; }

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_status(void) {
    static const char *const names[] = { "off", "connecting", "buffering", "playing", "stopped" };
    radio_status_t s;
    radio_get_status(&s);
    printf("Radio       : %s\n", names[s.state]);
    if (s.state == RADIO_ERROR) printf("Why         : %s\n", s.error);
    if (s.url[0]) printf("Address     : %s\n", s.url);
    if (s.station[0]) printf("Station     : %s%s%s\n", s.station, s.genre[0] ? " - " : "", s.genre);
    if (s.title[0]) printf("Now playing : %s\n", s.title);
    if (s.state == RADIO_PLAYING || s.state == RADIO_BUFFERING) {
        printf("Stream      : MP3 %d kbps, %d Hz %s; %lu:%02lu played\n", s.kbps, s.hz, s.channels == 1 ? "mono" : "stereo",
               (unsigned long)(s.seconds / 60), (unsigned long)(s.seconds % 60));
        printf("Buffer      : %d s waiting (%d%%), refills %lu, gaps %lu ms\n", s.buffered_s, s.buffer_pct,
               (unsigned long)s.rebuffers, (unsigned long)(s.underruns / 48));
        uint64_t us = time_us_64() - s.started;
        printf("Arriving    : %lu kbps on average (the stream needs %d); socket %d%s\n",
               us ? (unsigned long)(s.bytes * 8000ull / us) : 0ul, s.kbps, sock, sock_from_web ? " (the web server's)" : "");
    }
}

bool radio_handle(const char *line) {
    if (strncmp(line, "radio", 5) != 0 || (line[5] && line[5] != ' ')) return false;
    const char *a = line + 5;
    while (*a == ' ') a++;
    if (!*a) {
        print_status();
        printf("Usage: radio http://...   play an MP3 stream (Icecast/SHOUTcast)\n");
        printf("       radio stop         stop it ('stop' does too)\n");
    } else if (strcmp(a, "stop") == 0) {
        radio_stop();
        printf("Radio stopped\n");
    } else {
        printf("Connecting to %s ...\n", a);
        if (!radio_play(a)) printf(ANSI_RED "radio: %s" ANSI_RESET "\n", st.error);
        else printf("Connected%s%s: buffering ('radio' shows how it's going)\n", st.station[0] ? " to " : "", st.station);
    }
    return true;
}
