// webget: one web request at a time, HTTP or HTTPS, for programs (the
// browser in the program kit) through the program interface (version 11).
//
// webget_start() takes the address and begins; webget_poll() moves it along
// (find the address, connect, the TLS handshake, send, read the reply's
// headers) and says where it is; webget_read() hands over the body, with
// "chunked" undone. Nothing here waits for the network (only the name lookup
// does, briefly): the program calls these from its loop, which keeps shredx
// and the rest running.
//
// Redirects aren't followed here: the status says 3xx and gives Location, and
// the caller decides (the browser follows up to 8). HTTPS: the server's
// certificate is checked (tls.c: the roots in \CONFIG\CACERTS.PEM, the name,
// the dates); if the check fails the request stops at WEBGET_CERT with the
// reason, unless WEBGET_INSECURE was given (the browser's "continue anyway").
//
// The socket: the FTP data socket while FTP is off and the radio isn't using
// it, otherwise one of the web server's (as the radio borrows them).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "webget.h"
#include "credstore.h"
#include "w5500.h"
#include "net.h"
#include "tls.h"
#include "ftpd.h"
#include "httpd.h"
#include "radio.h"
#include "console.h"

#define HEAD_MAX        8192
#define CONNECT_MS      10000
#define TLS_MS          20000
#define REPLY_MS        20000
#define QUIET_MS        30000       // no data at all for this long: given up on
#define SEND_MAX        16384       // the request (headers and a form's or a chat's body)

static struct {
    int state;
    int sock;
    bool borrowed, https, insecure, head_only;
    char host[128], path[1024];
    uint16_t port;
    uint8_t ip[4];
    absolute_time_t deadline, last_data;
    webget_status_t st;
    // the request, sent a piece at a time
    uint8_t *req;
    int req_len, req_sent;
    bool secret;                    // the request holds a credential (wiped once sent)
    // the reply
    char *head;
    int head_len;
    bool chunked;
    int64_t left;                   // body bytes still to come (-1: until the connection closes)
    int ch_state;                   // chunked: reading a size line, data, the CRLF after it, the trailer
    uint32_t ch_left;
    char ch_line[20];
    int ch_n;
    uint8_t *raw;                   // body bytes that came with the headers
    int raw_len, raw_pos;
} G;

static char __uninitialized_psram("webget") head_mem[HEAD_MAX + 1];
static uint8_t __uninitialized_psram("webget") req_mem[SEND_MAX];

enum { CH_SIZE, CH_DATA, CH_CRLF, CH_TRAILER, CH_END };

static void wipe_request(void);

static void fail(const char *fmt, const char *arg) {
    wipe_request();                         // (a credential never waits in memory on an error)
    snprintf(G.st.error, sizeof G.st.error, fmt, arg ? arg : "");
    G.state = WEBGET_ERROR;
}

static void wipe_request(void) {
    if (!G.secret) return;
    memset(req_mem, 0, sizeof req_mem);
    G.secret = false;
}

static void release(void) {
    wipe_request();
    if (G.https) tls_client_end();
    if (G.sock >= 0) {
        w5500_tcp_disconnect(G.sock);
        if (G.borrowed) httpd_give_back(G.sock);
        else w5500_socket_close(G.sock);
    }
    G.sock = -1;
    G.https = false;
}

void webget_close(void) {
    release();
    G.state = WEBGET_IDLE;
}

bool webget_in_use(void) { return G.state > WEBGET_IDLE && G.state < WEBGET_DONE; }

static uint32_t generation;             // goes up with each request (app.c: whose it is)
uint32_t webget_generation(void) { return generation; }

// scheme://host[:port]/path?query (the #part dropped)
static bool split(const char *url) {
    G.https = false;
    G.port = 80;
    if (!strncasecmp(url, "https://", 8)) { G.https = true; G.port = 443; url += 8; }
    else if (!strncasecmp(url, "http://", 7)) url += 7;
    else return false;
    size_t hl = strcspn(url, ":/?#");
    if (!hl || hl >= sizeof G.host) return false;
    memcpy(G.host, url, hl);
    G.host[hl] = '\0';
    url += hl;
    if (*url == ':') {
        long p = strtol(url + 1, (char **)&url, 10);
        if (p <= 0 || p > 65535) return false;
        G.port = (uint16_t)p;
    }
    size_t pl = strcspn(url, "#");
    if (pl >= sizeof G.path - 1) return false;
    if (!pl || url[0] != '/') { G.path[0] = '/'; memcpy(G.path + 1, url, pl); G.path[pl + 1] = '\0'; }
    else { memcpy(G.path, url, pl); G.path[pl] = '\0'; }
    for (char *c = G.path; *c; c++) if (*c == ' ') *c = '+';     // (a space typed in an address)
    return true;
}

static bool take_socket(void) {
    G.borrowed = false;
    if (!ftpd_running() && radio_socket() != FTP_SOCKET_DATA && w5500_socket_status(FTP_SOCKET_DATA) == W5500_SOCK_CLOSED) {
        G.sock = FTP_SOCKET_DATA;
        return true;
    }
    G.sock = httpd_borrow_socket();
    G.borrowed = G.sock >= 0;
    return G.sock >= 0;
}

static int start(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                 uint32_t flags, const char *credential, const char *extra);

int webget_start(const char *url, const char *method, const void *body, int body_len, const char *content_type, uint32_t flags) {
    return start(url, method, body, body_len, content_type, flags, NULL, NULL);
}

int webget_start_cred(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                      uint32_t flags, const char *credential) {
    return start(url, method, body, body_len, content_type, flags, credential, NULL);
}

// The caller's own header lines: "Name: value\r\n" each, and none that are
// the request's own (or a credential's)
static bool extra_ok(const char *e) {
    static const char *const banned[] = { "host", "content-length", "content-type", "transfer-encoding", "connection",
                                          "authorization", "proxy-authorization", "expect" };
    while (*e) {
        const char *colon = e;
        while ((*colon >= 'A' && *colon <= 'Z') || (*colon >= 'a' && *colon <= 'z') || (*colon >= '0' && *colon <= '9') || *colon == '-') colon++;
        if (colon == e || *colon != ':') return false;
        for (unsigned i = 0; i < sizeof banned / sizeof banned[0]; i++)
            if ((size_t)(colon - e) == strlen(banned[i]) && !strncasecmp(e, banned[i], (size_t)(colon - e))) return false;
        const char *eol = strstr(colon, "\r\n");
        if (!eol) return false;
        for (const char *q = colon; q < eol; q++) if (*q == '\r' || *q == '\n' || *q == '\0') return false;
        e = eol + 2;
    }
    return true;
}

int webget_start_extra(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                       uint32_t flags, const char *extra) {
    return start(url, method, body, body_len, content_type, flags, NULL, extra);
}

int webget_header(const char *name, int index, char *out, int n) {
    if (n <= 0 || G.state < WEBGET_BODY || G.state == WEBGET_CERT || !G.head || !name) return -1;
    size_t len = strlen(name);
    int seen = 0;
    for (const char *p = G.head; (p = strchr(p, '\n')) != NULL; ) {
        p++;
        if (!*p || *p == '\r') break;              // (the blank line: the headers' end)
        if (strncasecmp(p, name, len) || p[len] != ':') continue;
        if (seen++ < index) continue;
        p += len + 1;
        while (*p == ' ' || *p == '\t') p++;
        int k = 0;
        while (*p && *p != '\r' && *p != '\n' && k < n - 1) out[k++] = *p++;
        out[k] = '\0';
        return k;
    }
    return -1;
}

static int start(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                 uint32_t flags, const char *credential, const char *extra) {
    webget_close();
    generation++;
    memset(&G.st, 0, sizeof G.st);
    G.sock = -1;
    G.head = head_mem;
    G.req = req_mem;
    G.head_len = 0;
    G.raw = NULL;
    G.raw_len = G.raw_pos = 0;
    G.chunked = false;
    G.left = -1;
    G.ch_state = CH_SIZE;
    G.ch_n = 0;
    G.insecure = flags & WEBGET_INSECURE;
    G.st.length = -1;
    if (!url || !split(url)) { fail("not a web address (http:// or https://)", NULL); return -1; }
    G.st.https = G.https;
    if (!method) method = body ? "POST" : "GET";
    G.head_only = !strcmp(method, "HEAD");
    if (!net_ready()) { fail("the network isn't up (no cable, or no address yet)", NULL); return -1; }
    // The request, ready to go
    bool def_port = G.port == (G.https ? 443 : 80);
    char hostport[140];
    if (def_port) snprintf(hostport, sizeof hostport, "%s", G.host);
    else snprintf(hostport, sizeof hostport, "%s:%u", G.host, G.port);
    int n = snprintf((char *)G.req, SEND_MAX,
                     "%s %s HTTP/1.1\r\nHost: %s\r\n"
                     "User-Agent: Mozilla/5.0 (compatible; shredOS/%s; RP2350)\r\n"
                     "Accept: text/html,text/plain,image/png,image/jpeg,*/*;q=0.5\r\n"
                     "Accept-Language: en-US,en;q=0.8\r\nAccept-Encoding: identity\r\nConnection: close\r\n",
                     method, G.path, hostport, CURRENT_BUILD_VERSION + 1);
    if (credential) {                       // added here, never seen by the caller (credstore.c)
        int k = credstore_header(credential, G.host, G.https, (char *)G.req + n, (size_t)(SEND_MAX - n));
        if (k < 0) {
            fail(k == -2 ? "the AI key is locked: sign in at the console, or 'ai unlock'"
                 : k == -3 ? "the stored key isn't for this site (or not over HTTPS)"
                 : "no AI key is stored ('ai key set' at the console)", NULL);
            return -1;
        }
        n += k;
        G.secret = true;
    }
    if (extra && *extra) {                          // the caller's own (cookies, cache checks)
        if (!extra_ok(extra)) { wipe_request(); fail("the request's extra headers aren't allowed", NULL); return -1; }
        int el = (int)strlen(extra);
        if (n + el >= SEND_MAX) { wipe_request(); fail("the request is too big", NULL); return -1; }
        memcpy(G.req + n, extra, (size_t)el);
        n += el;
        if (strstr(extra, "Cookie:") || strstr(extra, "cookie:")) G.secret = true;     // (wiped once sent)
    }
    if (body) n += snprintf((char *)G.req + n, (size_t)(SEND_MAX - n), "Content-Type: %s\r\nContent-Length: %d\r\n",
                            content_type ? content_type : "application/x-www-form-urlencoded", body_len);
    if (n + 2 + (body ? body_len : 0) > SEND_MAX) { wipe_request(); fail("the request is too big", NULL); return -1; }
    memcpy(G.req + n, "\r\n", 2);
    n += 2;
    if (body && body_len) { memcpy(G.req + n, body, (size_t)body_len); n += body_len; }
    G.req_len = n;
    G.req_sent = 0;
    // The address (this is the one part that waits, a little)
    G.state = WEBGET_RESOLVE;
    if (!net_resolve(G.host, G.ip)) { fail("can't find %s (DNS)", G.host); return -1; }
    if (!take_socket()) { fail("no network socket free (FTP, the web server or the radio are using them)", NULL); return -1; }
    uint16_t src = (uint16_t)(49152 + (time_us_32() % 16000));
    if (!w5500_tcp_connect_start(G.sock, G.ip, G.port, src)) { release(); fail("the connection couldn't be started", NULL); return -1; }
    G.state = WEBGET_CONNECT;
    G.deadline = make_timeout_time_ms(CONNECT_MS);
    return 0;
}

// Plain bytes from the server (through TLS for HTTPS); 0 if none now
static int raw_in(uint8_t *buf, int max) {
    if (G.https) {
        tls_pump(TLS_CLIENT, G.sock);
        return (int)tls_read(TLS_CLIENT, buf, (size_t)max);
    }
    size_t a = w5500_tcp_available(G.sock);
    if (!a) return 0;
    return (int)w5500_tcp_recv(G.sock, buf, a < (size_t)max ? a : (size_t)max);
}

// The server has finished sending (and everything sent has been read)
static bool raw_ended(void) {
    uint8_t s = w5500_socket_status(G.sock);
    bool sock_done = s != W5500_SOCK_ESTABLISHED && w5500_tcp_available(G.sock) == 0;
    if (!G.https) return sock_done;
    int t = tls_state(TLS_CLIENT);
    if (t == TLS_CLOSED || t == TLS_FAILED) return tls_available(TLS_CLIENT) == 0;
    return sock_done && !tls_in_pending(TLS_CLIENT);
}

static bool header(const char *name, char *out, int n) {
    size_t len = strlen(name);
    for (const char *p = G.head; (p = strchr(p, '\n')) != NULL; ) {
        p++;
        if (!strncasecmp(p, name, len) && p[len] == ':') {
            p += len + 1;
            while (*p == ' ' || *p == '\t') p++;
            int k = 0;
            while (*p && *p != '\r' && *p != '\n' && k < n - 1) out[k++] = *p++;
            out[k] = '\0';
            return true;
        }
    }
    return false;
}

static void got_headers(char *end) {
    *end = '\0';
    const char *sp = strchr(G.head, ' ');
    G.st.status = sp ? atoi(sp + 1) : 0;
    char v[256];
    if (header("Content-Type", v, sizeof v)) snprintf(G.st.content_type, sizeof G.st.content_type, "%s", v);
    if (header("Location", v, sizeof v)) snprintf(G.st.location, sizeof G.st.location, "%s", v);
    if (header("Transfer-Encoding", v, sizeof v) && strstr(v, "chunked")) G.chunked = true;
    if (!G.chunked && header("Content-Length", v, sizeof v)) { G.left = strtoll(v, NULL, 10); G.st.length = G.left; }
    if (G.head_only || G.st.status == 204 || G.st.status == 304 || (G.st.status >= 100 && G.st.status < 200)) G.left = 0;
    G.raw = (uint8_t *)end + 4;                     // (whatever came after the headers is the body's start)
    G.raw_len = G.head_len - (int)((char *)G.raw - G.head);
    G.raw_pos = 0;
    G.state = WEBGET_BODY;
    G.last_data = get_absolute_time();
}

int webget_poll(webget_status_t *out) {
    switch (G.state) {
        case WEBGET_CONNECT: {
            uint8_t s = w5500_socket_status(G.sock);
            if (s == W5500_SOCK_ESTABLISHED) {
                if (G.https) {
                    char why[120];
                    if (!tls_client_begin(G.host, why, sizeof why)) { release(); fail("HTTPS: %s", why); break; }
                    G.state = WEBGET_TLS;
                    G.deadline = make_timeout_time_ms(TLS_MS);
                } else {
                    G.state = WEBGET_SEND;
                    G.deadline = make_timeout_time_ms(REPLY_MS);
                }
            } else if (s == W5500_SOCK_CLOSED) { release(); fail("%s refused the connection", G.host); }
            else if (time_reached(G.deadline)) { release(); fail("%s didn't answer", G.host); }
            break;
        }
        case WEBGET_TLS: {
            tls_pump(TLS_CLIENT, G.sock);
            int t = tls_state(TLS_CLIENT);
            if (t == TLS_OPEN) {
                snprintf(G.st.tls_info, sizeof G.st.tls_info, "%s", tls_info(TLS_CLIENT));
                G.st.cert_flags = tls_client_check(G.st.cert_why, sizeof G.st.cert_why);
                if (G.st.cert_flags && !G.insecure) {
                    release();
                    G.state = WEBGET_CERT;
                    snprintf(G.st.error, sizeof G.st.error, "%s isn't who it says: %s", G.host, G.st.cert_why);
                    break;
                }
                G.state = WEBGET_SEND;
                G.deadline = make_timeout_time_ms(REPLY_MS);
            } else if (t == TLS_FAILED || t == TLS_CLOSED) {
                char e[120];
                snprintf(e, sizeof e, "%s", tls_error(TLS_CLIENT));
                release();
                fail("HTTPS: %s", e);
            } else if (w5500_socket_status(G.sock) != W5500_SOCK_ESTABLISHED && w5500_tcp_available(G.sock) == 0) {
                release();
                fail("%s closed the connection during the handshake", G.host);
            } else if (time_reached(G.deadline)) { release(); fail("HTTPS: the handshake took too long", NULL); }
            break;
        }
        case WEBGET_SEND: {
            int left = G.req_len - G.req_sent;
            if (left > 0) {
                size_t took = G.https ? tls_write(TLS_CLIENT, G.req + G.req_sent, (size_t)left)
                                      : w5500_tcp_send(G.sock, G.req + G.req_sent, (size_t)left);
                G.req_sent += (int)took;
            }
            if (G.https) tls_pump(TLS_CLIENT, G.sock);
            if (G.req_sent >= G.req_len && (!G.https || tls_flushed(TLS_CLIENT))) {
                if (G.secret) {                     // sent: the key goes from PSRAM
                    wipe_request();
                    if (G.https) tls_scrub_sent(TLS_CLIENT);
                }
                G.state = WEBGET_HEAD;
                G.deadline = make_timeout_time_ms(REPLY_MS);
            } else if (w5500_socket_status(G.sock) != W5500_SOCK_ESTABLISHED) { release(); fail("%s closed the connection", G.host); }
            else if (time_reached(G.deadline)) { release(); fail("the request couldn't be sent", NULL); }
            break;
        }
        case WEBGET_HEAD: {
            for (int k = 0; k < 4 && G.state == WEBGET_HEAD; k++) {
                int got = G.head_len < HEAD_MAX ? raw_in((uint8_t *)G.head + G.head_len, HEAD_MAX - G.head_len) : 0;
                if (got <= 0) break;
                G.head_len += got;
                G.head[G.head_len] = '\0';
                char *end = strstr(G.head, "\r\n\r\n");
                if (end) {
                    got_headers(end);
                    if (G.st.status >= 100 && G.st.status < 200 && G.st.status != 101) {     // "100 Continue": the real reply follows
                        int rest = G.raw_len;
                        memmove(G.head, G.raw, (size_t)rest);
                        G.head_len = rest;
                        G.head[rest] = '\0';
                        G.state = WEBGET_HEAD;
                        G.chunked = false;
                        G.left = -1;
                        G.st.length = -1;
                        G.st.content_type[0] = G.st.location[0] = '\0';
                    }
                }
            }
            if (G.state != WEBGET_HEAD) break;
            if (G.head_len >= HEAD_MAX) { release(); fail("the reply's headers are too long", NULL); }
            else if (raw_ended()) { release(); fail(G.head_len ? "the reply was cut off" : "%s closed the connection without replying", G.host); }
            else if (time_reached(G.deadline)) { release(); fail("%s didn't reply", G.host); }
            break;
        }
        case WEBGET_BODY:
            if (G.https) tls_pump(TLS_CLIENT, G.sock);
            if (absolute_time_diff_us(G.last_data, get_absolute_time()) > (int64_t)QUIET_MS * 1000) { release(); fail("the reply stopped coming", NULL); }
            break;
    }
    if (out) { *out = G.st; out->state = G.state; }
    return G.state;
}

// Body bytes as they came, after the headers (some may have come with them)
static int body_raw(uint8_t *buf, int max) {
    if (G.raw_pos < G.raw_len) {
        int n = G.raw_len - G.raw_pos;
        if (n > max) n = max;
        memcpy(buf, G.raw + G.raw_pos, (size_t)n);
        G.raw_pos += n;
        return n;
    }
    return raw_in(buf, max);
}

int webget_read(void *buf_v, int max) {
    uint8_t *buf = buf_v;
    if (G.state == WEBGET_DONE) return -1;
    if (G.state != WEBGET_BODY) { webget_poll(NULL); return G.state == WEBGET_DONE ? -1 : 0; }
    if (G.left == 0 || (G.chunked && G.ch_state == CH_END)) { release(); G.state = WEBGET_DONE; return -1; }
    int out = 0;
    if (!G.chunked) {
        int want = max;
        if (G.left > 0 && G.left < want) want = (int)G.left;
        out = body_raw(buf, want);
        if (G.left > 0) G.left -= out;
    } else {
        // chunked: a hex size line, that many bytes, CRLF; size 0 ends it (then a trailer, to a blank line)
        uint8_t c;
        while (out < max && G.ch_state != CH_END) {
            if (G.ch_state == CH_DATA) {
                int want = max - out;
                if ((uint32_t)want > G.ch_left) want = (int)G.ch_left;
                int got = body_raw(buf + out, want);
                if (got <= 0) break;
                out += got;
                G.ch_left -= (uint32_t)got;
                if (!G.ch_left) { G.ch_state = CH_CRLF; G.ch_n = 0; }
                continue;
            }
            if (body_raw(&c, 1) <= 0) break;
            if (G.ch_state == CH_CRLF) { if (c == '\n') { G.ch_state = CH_SIZE; G.ch_n = 0; } continue; }
            if (c != '\n') { if (G.ch_n < (int)sizeof G.ch_line - 1) G.ch_line[G.ch_n++] = (char)c; continue; }
            G.ch_line[G.ch_n] = '\0';
            if (G.ch_state == CH_TRAILER) {
                if (G.ch_n == 0 || (G.ch_n == 1 && G.ch_line[0] == '\r')) G.ch_state = CH_END;
                G.ch_n = 0;
                continue;
            }
            G.ch_left = (uint32_t)strtoul(G.ch_line, NULL, 16);      // (";extensions" are ignored)
            G.ch_n = 0;
            G.ch_state = G.ch_left ? CH_DATA : CH_TRAILER;
        }
    }
    if (out > 0) {
        G.st.received += (uint32_t)out;
        G.last_data = get_absolute_time();
        return out;
    }
    if (G.left == 0 || (G.chunked && G.ch_state == CH_END)) { release(); G.state = WEBGET_DONE; return -1; }
    if (G.raw_pos >= G.raw_len && raw_ended()) {
        release();
        if (G.left > 0 || (G.chunked && G.ch_state != CH_END)) { fail("the reply was cut off", NULL); return -1; }
        G.state = WEBGET_DONE;
        return -1;
    }
    webget_poll(NULL);                              // (the quiet-for-too-long check)
    return G.state == WEBGET_ERROR ? -1 : 0;
}

// ---------------------------------------------------------------------------
// 'wget URL [FILE] [/i]': fetch it (following redirects), into FILE or onto
// the screen (text: the first 4 KB). /i: go on even if an HTTPS certificate
// doesn't check out. Any key stops it.
// ---------------------------------------------------------------------------

#include "ff.h"

static void (*wget_idle)(void);

static void wget_run(char *url, const char *file, bool insecure) {
    static char __uninitialized_psram("webget") target[1024];
    static uint8_t __uninitialized_psram("webget") buf[4096];
    snprintf(target, sizeof target, "%s", url);
    if (!strstr(target, "://")) { memmove(target + 7, target, strlen(target) + 1 < sizeof target - 7 ? strlen(target) + 1 : sizeof target - 8); memcpy(target, "http://", 7); }
    static webget_status_t __uninitialized_psram("webget") st;      // (static: core 0's own stack is only 4 KB)
    for (int hop = 0; hop < 8; hop++) {
        printf("%s ...", target);
        fflush(stdout);
        if (webget_start(target, NULL, NULL, 0, NULL, insecure ? WEBGET_INSECURE : 0) < 0) { webget_poll(&st); printf("\n" ANSI_RED "wget: %s" ANSI_RESET "\n", st.error); return; }
        while (webget_poll(&st) < WEBGET_BODY) {
            if (wget_idle) wget_idle();
            if (console_key_pressed()) { webget_close(); printf("\nwget: stopped\n"); return; }
        }
        if (st.state == WEBGET_CERT) {
            printf("\n" ANSI_YELLOW "wget: %s" ANSI_RESET "\n('wget ... /i' fetches it anyway)\n", st.error);
            webget_close();
            return;
        }
        if (st.state == WEBGET_ERROR) { printf("\n" ANSI_RED "wget: %s" ANSI_RESET "\n", st.error); webget_close(); return; }
        printf(" %d%s%s\n", st.status, st.https && st.tls_info[0] ? "  " : "", st.https ? st.tls_info : "");
        if (st.cert_flags) printf(ANSI_YELLOW "  (certificate: %s)" ANSI_RESET "\n", st.cert_why);
        if (st.status >= 300 && st.status < 400 && st.location[0]) {
            static char __uninitialized_psram("webget") next[1024];
            if (strstr(st.location, "://")) snprintf(next, sizeof next, "%s", st.location);
            else if (st.location[0] == '/' && st.location[1] == '/') snprintf(next, sizeof next, "%s:%s", st.https ? "https" : "http", st.location);
            else if (st.location[0] == '/') {
                char *p = strstr(target, "://");
                char *slash = p ? strchr(p + 3, '/') : NULL;
                if (slash) *slash = '\0';
                snprintf(next, sizeof next, "%s%s", target, st.location);
            } else {
                char *slash = strrchr(target, '/');
                if (slash && slash > strstr(target, "://") + 2) slash[1] = '\0';
                snprintf(next, sizeof next, "%s%s", target, st.location);
            }
            webget_close();
            snprintf(target, sizeof target, "%s", next);
            continue;
        }
        break;
    }
    if (st.state != WEBGET_BODY) { printf("wget: too many redirects\n"); webget_close(); return; }
    FIL f;
    bool to_file = file && *file;
    if (to_file && f_open(&f, file, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { printf("wget: %s couldn't be made\n", file); webget_close(); return; }
    if (!to_file) printf("  %s, %lld bytes\n", st.content_type[0] ? st.content_type : "(no type)", (long long)st.length);
    uint32_t total = 0, shown = 0;
    uint64_t t0 = time_us_64(), last = t0;
    for (;;) {
        int n = webget_read(buf, sizeof buf);
        if (n < 0) break;
        if (n == 0) {
            if (wget_idle) wget_idle();
            if (console_key_pressed()) { printf("\nwget: stopped\n"); break; }
            continue;
        }
        total += (uint32_t)n;
        if (to_file) {
            UINT put;
            if (f_write(&f, buf, (UINT)n, &put) != FR_OK || put != (UINT)n) { printf("\nwget: writing failed (is the card full?)\n"); break; }
            if (time_us_64() - last > 500000) { last = time_us_64(); printf("\r  %lu KB", (unsigned long)(total / 1024)); fflush(stdout); }
        } else if (shown < 4096) {
            for (int i = 0; i < n && shown < 4096; i++, shown++) putchar(buf[i] == '\r' ? ' ' : (buf[i] < 32 && buf[i] != '\n' && buf[i] != '\t') ? '.' : buf[i]);
        }
    }
    webget_poll(&st);
    if (to_file) f_close(&f);
    double secs = (double)(time_us_64() - t0) / 1e6;
    printf("%s%s%lu bytes in %.1f s (%lu KB/s)%s%s\n", to_file ? "\r" : "\n", st.state == WEBGET_ERROR ? ANSI_YELLOW : "",
           (unsigned long)total, secs, (unsigned long)(secs > 0 ? total / secs / 1024 : 0),
           st.state == WEBGET_ERROR ? ": " : "", st.state == WEBGET_ERROR ? st.error : "");
    if (st.state == WEBGET_ERROR) printf(ANSI_RESET);
    webget_close();
}

bool webget_handle(const char *line, void (*idle)(void)) {
    if (strncmp(line, "wget", 4) != 0 || (line[4] && line[4] != ' ')) return false;
    wget_idle = idle;
    static char __uninitialized_psram("webget") args[600];
    snprintf(args, sizeof args, "%s", line + 4);
    char *url = NULL, *file = NULL;
    bool insecure = false;
    for (char *t = strtok(args, " "); t; t = strtok(NULL, " ")) {
        if (!strcasecmp(t, "/i")) insecure = true;
        else if (!url) url = t;
        else if (!file) file = t;
    }
    if (!url) {
        printf("Use: wget URL [FILE] [/i]   (no FILE: the start of it on the screen; /i: an HTTPS\n"
               "     certificate that doesn't check out is used anyway)\n"
               "HTTPS checks certificates against the roots in \\CONFIG\\CACERTS.PEM (%d loaded).\n", tls_client_roots());
        return true;
    }
    wget_run(url, file, insecure);
    return true;
}
