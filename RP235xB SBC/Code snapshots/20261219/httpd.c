#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "net.h"
#include "pwstore.h"
#include "seclog.h"
#include "spibus.h"
#include "video.h"
#include "w5500.h"
#include "httpd.h"
#include "httpd_page.h"
#include "tls.h"
#include "fwupdate.h"
#include "webcon.h"
#include "backup.h"
#include "remote.h"

#ifdef HTTPD_HOST_TEST
#define WEB_PSRAM
#define WEB_PSRAM_READY()   true
#else
#include "psramctl.h"
#include "ppool.h"
#define WEB_PSRAM           __uninitialized_psram("web")    // big buffers live in PSRAM: internal RAM is scarce
#define WEB_PSRAM_READY()   psramctl_ready()
#endif

// The server listens on several sockets, so a second browser (or a second
// connection from the same one) is accepted instead of refused. It still
// answers one request at a time: the others wait in their sockets' buffers.
static const int web_socks[WEB_SOCKETS] = WEB_SOCKET_LIST;
#define HEAD_MAX            2048            // the request line and headers
#define OUT_MAX             2048            // one send: two network packets, so the PC acknowledges at once
#define STORE_BUF           16384           // uploads are written to the card in pieces this big (see ftpd.c)
#define PATH_MAX_LEN        240
#define SLICE_US            15000           // most time one call spends on a request
#define POLL_IDLE_MS        20
#define IDLE_MS             10000           // a connection that says nothing for this long is dropped
#define FINISH_MS           5000            // how long to wait for the last data to be acknowledged
// Keep-alive: the browser sends its next request on the same connection,
// instead of a new connection for each (which made the Console tab's typing
// slow). While a connection waits for its next request, another socket's
// request can be answered.
#define KEEP_IDLE_MS        5000            // a kept connection with nothing more to ask is closed
#define WRONG_TRIES         5               // wrong passwords in a row before a pause ...
#define LOCKOUT_MS          30000           // ... of this long, during which no password is checked

#define CLOSE_MS            1000            // a TLS goodbye (close_notify) gets this long to go out

typedef enum { ST_OFF, ST_LISTEN, ST_HEAD, ST_BODY, ST_SEND, ST_FINISH } state_t;
typedef enum { SRC_NONE, SRC_PAGE, SRC_FILE, SRC_DIR, SRC_SCREEN, SRC_BUF, SRC_ZIP, SRC_ZERO } source_t;

static state_t  state = ST_OFF;
static int      mode = 0;                   // WEB_HTTP and/or WEB_HTTPS while on
static bool     log_on = false;
static uint8_t  peer_ip[4];
static absolute_time_t next_poll, last_activity, finish_by;
static unsigned long requests;              // answered since the server started

static pwstore_t pw = { .name = "Web", .tag = { 'W', 'P' }, .addr = WEB_EEPROM_ADDR };

// A browser sends the password with every request, and checking it properly
// takes thousands of hash rounds. So after one full check the accepted
// "Authorization" value is remembered as a single keyed hash (the key is made
// afresh at each start-up and never stored); later requests cost one round.
static bool     session_ok;
static bool     keep_ok;                    // this request's connection may stay open after the reply
static bool     keep;                       // ...and the reply said so
// Each socket's connection, between requests
typedef struct {
    bool open;                              // a browser is connected
    bool lent;                              // closed and lent out (httpd_lend_sockets)
    bool borrowed;                          // lent for longer (httpd_borrow_socket: the radio)
    bool tls;                               // HTTPS: its bytes go through tls.c (core 1)
    bool announced;                         // its TLS handshake has been logged
    bool closing;                           // TLS: saying goodbye before the socket closes
    int  replies;                           // answered on it so far
    absolute_time_t last;                   // its last activity
    absolute_time_t close_by;
} conn_t;
static conn_t   conns[WEB_SOCKETS];
static int      cur;                        // index of the connection being answered (state ST_HEAD .. ST_FINISH)
static int      sock;                       // ... and its W5500 socket
static int      next_turn;                  // the connection looked at first next time (taking turns)
static uint8_t  session_key[PWHASH_SALT_LEN], session_hash[PWHASH_LEN];
static int      wrong_tries;
static absolute_time_t locked_until;

// The request
static char     WEB_PSRAM head[HEAD_MAX + 1];
static int      head_len;
static char     WEB_PSRAM q_path[PATH_MAX_LEN + 1], WEB_PSRAM q_to[PATH_MAX_LEN + 1];
// An upload is written to NAME.part and only becomes NAME once all of it has
// arrived: one that breaks off leaves the old file as it was
static char     WEB_PSRAM q_part[PATH_MAX_LEN + 8];
static bool     uploading;

#define TARGET_MAX  (PATH_MAX_LEN * 3 + 64)     // every character of a path may arrive as %XX
static char     WEB_PSRAM target[TARGET_MAX + 1];
// Work areas kept off the 4 KB core-0 stack
static char     WEB_PSRAM text_buf[200], WEB_PSRAM esc_buf[FF_LFN_BUF * 2 + 16];
static uint32_t body_left;                  // upload: bytes still to come

// The reply
static uint8_t  WEB_PSRAM out[OUT_MAX];
static int      out_len, out_pos;
static source_t source;
static size_t   page_pos;
static const uint8_t *buf_src;              // SRC_BUF: a reply prepared in memory
static size_t   buf_len, buf_pos;
static bool     quiet;                      // not in the log (the console tab asks several times a second)
static bool     dir_first;
static FIL      WEB_PSRAM file;
static bool     file_open;
static DIR      WEB_PSRAM dir;
static bool     dir_open;
static FILINFO  WEB_PSRAM finfo;
// A screenshot is a copy of the whole HDMI picture taken in one go, so that
// what is sent is one moment and not a mix of several (sending takes a while).
#define SHOT_BYTES  (VIDEO_WIDTH * VIDEO_HEIGHT)
// (borrowed from the PSRAM pool while the picture is being watched, given
// back 10 seconds after the last request for it)
static uint8_t *shot;
static uint64_t shot_used_at;
static size_t   shot_pos;
static uint8_t  WEB_PSRAM sbuf[STORE_BUF];  // upload data waiting to be written to the card
static size_t   slen;
static uint32_t stored;

static const char *peer_text(void) {
    static char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", peer_ip[0], peer_ip[1], peer_ip[2], peer_ip[3]);
    return text;
}

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

// "%2F" and "+" in a request's address, in place. False if it is malformed.
static bool url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '%') {
            int a = hex_digit(s[1]), b = a < 0 ? -1 : hex_digit(s[2]);
            if (b < 0) return false;
            int c = a * 16 + b;
            if (c == 0) return false;
            *o++ = (char)c;
            s += 2;
        } else {
            *o++ = (*s == '+') ? ' ' : *s;
        }
    }
    *o = '\0';
    return true;
}

// The value of "name=" in a query string, decoded. False if absent or too long.
static bool query_get(const char *query, const char *name, char *to, size_t n) {
    size_t nl = strlen(name);
    for (const char *p = query; p && *p; ) {
        const char *end = strchr(p, '&');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > nl && p[nl] == '=' && strncmp(p, name, nl) == 0) {
            if (len - nl - 1 >= n) return false;
            memcpy(to, p + nl + 1, len - nl - 1);
            to[len - nl - 1] = '\0';
            return url_decode(to);
        }
        p = end ? end + 1 : NULL;
    }
    return false;
}

// A path from a request, made safe to hand to the file system: it must start
// at the top of the card and stay inside WEB_FILES_ROOT, with no ".." steps
// and nothing a FAT name can't hold. Backslashes become slashes.
static bool path_ok(char *p) {
    if (p[0] != '/' && p[0] != '\\') return false;
    size_t n = strlen(p);
    if (n > PATH_MAX_LEN) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\\') p[i] = '/';
        else if (c < 0x20 || c == 0x7F || strchr("*?\"<>|:", c)) return false;
    }
    for (const char *s = p; *s; ) {                 // each part between slashes
        while (*s == '/') s++;
        const char *e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == 2 && s[0] == '.' && s[1] == '.') return false;
        if (len == 1 && s[0] == '.') return false;
        s += len;
    }
    while (n > 1 && p[n - 1] == '/') p[--n] = '\0';     // "/docs/" -> "/docs"
    size_t rl = strlen(WEB_FILES_ROOT);
    if (rl > 1 && (strncasecmp(p, WEB_FILES_ROOT, rl) != 0 || (p[rl] != '\0' && p[rl] != '/'))) return false;
    return true;
}

// Text for inside a JSON string. Returns the length written (never more than n - 1).
static int json_escape(char *to, int n, const char *s) {
    int o = 0;
    for (; *s && o < n - 7; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { to[o++] = '\\'; to[o++] = (char)c; }
        else if (c < 0x20) o += snprintf(to + o, 7, "\\u%04x", c);
        else to[o++] = (char)c;
    }
    to[o] = '\0';
    return o;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Base64 to text. Returns the length, or -1 if it is malformed or too long.
static int b64_decode(const char *s, char *to, int n) {
    int o = 0, bits = 0;
    unsigned acc = 0;
    for (; *s && *s != '='; s++) {
        int v = b64_value(*s);
        if (v < 0) return -1;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= n - 1) return -1;
            to[o++] = (char)((acc >> bits) & 0xFF);
        }
    }
    to[o] = '\0';
    return o;
}

// The value of a header in the request ("Content-Length"), or NULL
static const char *header(const char *name) {
    size_t nl = strlen(name);
    for (const char *p = strstr(head, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        const char *h = p + 2;
        if (strncasecmp(h, name, nl) == 0 && h[nl] == ':') {
            h += nl + 1;
            while (*h == ' ') h++;
            return h;
        }
    }
    return NULL;
}

static const char *mime_type(const char *path) {
    static const struct { const char *ext, *type; } types[] = {
        { "html", "text/html; charset=utf-8" }, { "htm", "text/html; charset=utf-8" },
        { "css", "text/css" }, { "js", "text/javascript" }, { "json", "application/json" },
        { "txt", "text/plain; charset=utf-8" }, { "bat", "text/plain; charset=utf-8" },
        { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "gif", "image/gif" },
        { "svg", "image/svg+xml" }, { "ico", "image/x-icon" }, { "bmp", "image/bmp" },
        { "wav", "audio/wav" }, { "mp3", "audio/mpeg" }, { "pdf", "application/pdf" },
    };
    const char *dot = strrchr(path, '.');
    if (dot && !strchr(dot, '/'))
        for (size_t i = 0; i < sizeof types / sizeof *types; i++)
            if (strcasecmp(dot + 1, types[i].ext) == 0) return types[i].type;
    return "application/octet-stream";
}

// ---------------------------------------------------------------------------
// Replies
// ---------------------------------------------------------------------------

static void upload_abandon(void) {
    if (!uploading) return;
    uploading = false;
    if (file_open) { f_close(&file); file_open = false; }
    f_unlink(q_part);
}

static uint64_t zip_len;                    // a backup download: its length, and how much went out
static uint64_t zip_sent;
static bool     zip_test;                   // ?test=KB: only the start of it, to time the connection
static uint64_t zip_t0;                     // when it started
static uint32_t zero_left;                  // /api/speed: zeros still to send

static void source_close(void) {
    if (source == SRC_ZIP) {                        // a backup download ends (finished or broken off)
        uint32_t bad = backup_zip_failed();
        backup_zip_close();
        if (zip_test) {
            zip_test = false;
        } else if (zip_sent >= zip_len) {
            uint64_t us = time_us_64() - zip_t0;
            backup_note_web_rate(us > 3000000 && zip_len > (1u << 20) ? (uint32_t)(zip_len * 1000000ull / us) : 0);   // (the next estimate; 0: too short to tell)
            console_notify("Web: backup download finished (%llu MB, %lu KB/s)\n", (unsigned long long)(zip_len >> 20),
                           (unsigned long)(us ? zip_len * 1000000ull / us / 1024 : 0));
            if (bad) console_notify(ANSI_YELLOW "Web: %lu file%s couldn't be read and went into it as zeros"
                                    ANSI_RESET "\n", (unsigned long)bad, bad == 1 ? "" : "s");
        } else console_notify(ANSI_YELLOW "Web: backup download broken off after %llu of %llu MB" ANSI_RESET "\n",
                              (unsigned long long)(zip_sent >> 20), (unsigned long long)(zip_len >> 20));
    }
    if (file_open) { f_close(&file); file_open = false; }
    if (dir_open)  { f_closedir(&dir); dir_open = false; }
    source = SRC_NONE;
}

// Start a reply: the status line and headers go into 'out'. length < 0 means
// "until the connection closes". 'extra' is more header lines, each ending \r\n.
static void reply_head(int code, const char *reason, const char *type, long long length, const char *extra) {
    out_pos = 0;
    keep = keep_ok && length >= 0;
    keep_ok = false;
    conns[cur].replies++;
    out_len = snprintf((char *)out, OUT_MAX,
                       "HTTP/1.1 %d %s\r\nServer: shred OS\r\nConnection: %s\r\nCache-Control: no-store\r\n"
                       "X-Content-Type-Options: nosniff\r\nContent-Type: %s\r\n",
                       code, reason, keep ? "keep-alive" : "close", type);
    if (length >= 0) out_len += snprintf((char *)out + out_len, (size_t)(OUT_MAX - out_len), "Content-Length: %lld\r\n", length);
    out_len += snprintf((char *)out + out_len, (size_t)(OUT_MAX - out_len), "%s\r\n", extra ? extra : "");
    if (out_len > OUT_MAX) out_len = OUT_MAX;
    state = ST_SEND;
    requests++;
    if (log_on && !quiet) console_notify(ANSI_GRAY "Web > %d %s" ANSI_RESET "\n", code, reason);
}

// A whole short reply: a line of plain text (errors, and "ok")
static void reply_text(int code, const char *reason, const char *fmt, ...) {
    char *text = text_buf;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text_buf, fmt, ap);
    va_end(ap);
    source_close();
    reply_head(code, reason, "text/plain; charset=utf-8", (long)strlen(text),
               code == 401 ? "WWW-Authenticate: Basic realm=\"shred OS\", charset=\"UTF-8\"\r\n" : NULL);
    int room = OUT_MAX - out_len, n = (int)strlen(text);
    if (n > room) n = room;
    memcpy(out + out_len, text, (size_t)n);
    out_len += n;
}

static void reply_fr(FRESULT r, const char *what) {
    switch (r) {
        case FR_NO_FILE: case FR_NO_PATH: reply_text(404, "Not Found", "%s: no such file or folder", what); break;
        case FR_EXIST:          reply_text(409, "Conflict", "%s: already exists", what); break;
        case FR_DENIED:         reply_text(409, "Conflict", "%s: refused (a folder that isn't empty, a read-only file, or a full card)", what); break;
        case FR_INVALID_NAME:   reply_text(400, "Bad Request", "%s: not a valid name", what); break;
        case FR_NOT_READY: case FR_NOT_ENABLED: case FR_NO_FILESYSTEM:
                                reply_text(503, "Service Unavailable", "no SD card"); break;
        default:                reply_text(500, "Internal Server Error", "%s: file system error %d", what, (int)r); break;
    }
}

// One entry of a folder listing, as JSON, onto the end of 'out'
static void list_entry(const FILINFO *fi) {
    char *name = esc_buf;
    json_escape(name, sizeof esc_buf, fi->fname);
    unsigned h = fi->ftime >> 11, h12 = h % 12 ? h % 12 : 12;
    out_len += snprintf((char *)out + out_len, (size_t)(OUT_MAX - out_len),
                        "%s{\"n\":\"%s\",\"d\":%d,\"s\":%llu,\"t\":\"%04u-%02u-%02u %02u:%02u %s\"}",
                        dir_first ? "" : ",", name, (fi->fattrib & AM_DIR) ? 1 : 0, (unsigned long long)fi->fsize,
                        (unsigned)((fi->fdate >> 9) + 1980), (unsigned)((fi->fdate >> 5) & 15), (unsigned)(fi->fdate & 31),
                        h12, (unsigned)((fi->ftime >> 5) & 63), h < 12 ? "AM" : "PM");
    dir_first = false;
}

// Put the next piece of the reply into 'out'. False when there is no more.
static bool refill(void) {
    out_pos = out_len = 0;
    switch (source) {
        case SRC_PAGE: {
            size_t left = sizeof httpd_page - 1 - page_pos, n = left < OUT_MAX ? left : OUT_MAX;
            memcpy(out, httpd_page + page_pos, n);
            page_pos += n;
            out_len = (int)n;
            if (n == 0) source = SRC_NONE;
            return n > 0;
        }
        case SRC_FILE: {
            UINT got = 0;
            if (f_read(&file, out, OUT_MAX, &got) != FR_OK || got == 0) { source_close(); return false; }
            out_len = (int)got;
            return true;
        }
        case SRC_DIR: {
            while (dir_open && out_len + (int)(FF_LFN_BUF * 2 + 96) < OUT_MAX) {
                if (f_readdir(&dir, &finfo) != FR_OK || finfo.fname[0] == '\0') {
                    f_closedir(&dir);
                    dir_open = false;
                    out_len += snprintf((char *)out + out_len, (size_t)(OUT_MAX - out_len), "]}");
                    break;
                }
                if (finfo.fattrib & (AM_HID | AM_SYS)) continue;
                list_entry(&finfo);
            }
            if (out_len == 0) source = SRC_NONE;
            return out_len > 0;
        }
        case SRC_ZIP: {
            int want = OUT_MAX;
            if (zip_test && zip_len - zip_sent < (uint64_t)want) want = (int)(zip_len - zip_sent);
            int n = want > 0 ? backup_zip_fill(out, want) : 0;
            if (n <= 0) { source_close(); return false; }
            out_len = n;
            zip_sent += (uint64_t)n;
            return true;
        }
        case SRC_ZERO: {
            int n = zero_left < OUT_MAX ? (int)zero_left : OUT_MAX;
            if (n <= 0) { source = SRC_NONE; return false; }
            memset(out, 0, (size_t)n);
            zero_left -= (uint32_t)n;
            out_len = n;
            return true;
        }
        case SRC_BUF: {
            size_t left = buf_len - buf_pos, n = left < OUT_MAX ? left : OUT_MAX;
            memcpy(out, buf_src + buf_pos, n);
            buf_pos += n;
            out_len = (int)n;
            if (n == 0) source = SRC_NONE;
            return n > 0;
        }
        case SRC_SCREEN: {
            // The picture, packed: mostly it is long runs of one color. A
            // control byte n, then: n < 128, n + 1 bytes as they are;
            // n >= 128, the next byte repeated n - 126 times (2 to 129).
            while (shot_pos < SHOT_BYTES && out_len <= OUT_MAX - 130) {
                size_t left = SHOT_BYTES - shot_pos, run = 1;
                uint8_t v = shot[shot_pos];
                while (run < left && run < 129 && shot[shot_pos + run] == v) run++;
                if (run >= 3) {
                    out[out_len++] = (uint8_t)(126 + run);
                    out[out_len++] = v;
                    shot_pos += run;
                    continue;
                }
                // Bytes as they are, up to where a run of three or more begins
                size_t n = 0;
                while (n < 128 && n < left) {
                    if (n + 2 < left && shot[shot_pos + n] == shot[shot_pos + n + 1] &&
                        shot[shot_pos + n] == shot[shot_pos + n + 2]) break;
                    n++;
                }
                if (n == 0) n = 1;
                out[out_len++] = (uint8_t)(n - 1);
                memcpy(out + out_len, shot + shot_pos, n);
                out_len += (int)n;
                shot_pos += n;
            }
            if (out_len == 0) source = SRC_NONE;
            return out_len > 0;
        }
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// The password
// ---------------------------------------------------------------------------

// Checks the request's "Authorization" header. Returns true if it may go
// ahead; otherwise the refusal has been prepared.
static bool authorized(void) {
    const char *a = header("Authorization");
    char b64[96], text[72];
    b64[0] = '\0';
    if (a && strncasecmp(a, "Basic ", 6) == 0) {
        a += 6;
        size_t n = strcspn(a, "\r\n ");
        if (n < sizeof b64) { memcpy(b64, a, n); b64[n] = '\0'; }
    }
    if (!b64[0]) {                                  // the browser's first try has none: it will ask and come back
        reply_text(401, "Unauthorized", "This is shred OS. Enter the web password (any user name).");
        return false;
    }
    uint8_t h[PWHASH_LEN];
    if (session_ok) {
        pwhash_derive(b64, session_key, sizeof session_key, 1, h);
        if (pwhash_equal(h, session_hash, PWHASH_LEN)) return true;
    }
    if (!time_reached(locked_until)) {
        reply_text(429, "Too Many Requests", "Too many wrong passwords. Wait half a minute.");
        return false;
    }
    const char *typed = NULL;
    if (b64_decode(b64, text, sizeof text) >= 0) {
        typed = strchr(text, ':');                  // "user:password": any user name
        if (typed) typed++;
    }
    bool ok = typed && strlen(typed) <= PWSTORE_PASSWORD_MAX && pwstore_check(&pw, typed);
    memset(text, 0, sizeof text);
    if (ok) {
        pwhash_random(session_key, sizeof session_key);
        pwhash_derive(b64, session_key, sizeof session_key, 1, session_hash);
        session_ok = true;
        wrong_tries = 0;
        console_notify("Web: %s signed in\n", peer_text());
        seclog(SEC_SIGNIN, "Web: %s signed in", peer_text());
        return true;
    }
    wrong_tries++;
    seclog(SEC_FAIL, "Web: %s gave a wrong password (attempt %d of %d)", peer_text(), wrong_tries, WRONG_TRIES);
    console_notify(ANSI_YELLOW "Web: %s gave a wrong password (attempt %d of %d)" ANSI_RESET "\n",
                   peer_text(), wrong_tries, WRONG_TRIES);
    if (wrong_tries >= WRONG_TRIES) {
        wrong_tries = 0;
        locked_until = make_timeout_time_ms(LOCKOUT_MS);
        console_notify(ANSI_YELLOW "Web: no passwords will be checked for %d seconds" ANSI_RESET "\n", LOCKOUT_MS / 1000);
        seclog(SEC_FAIL, "Web: too many wrong passwords, checks paused for %d seconds", LOCKOUT_MS / 1000);
    }
    reply_text(401, "Unauthorized", "Wrong password.");
    return false;
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

static void serve_file(const char *path, bool download) {
    FRESULT r = f_stat(path, &finfo);
    if (r == FR_OK && (finfo.fattrib & AM_DIR)) r = FR_NO_FILE;
    if (r == FR_OK) r = f_open(&file, path, FA_READ);
    if (r != FR_OK) { reply_fr(r, path); return; }
    file_open = true;
    source = SRC_FILE;
    reply_head(200, "OK", download ? "application/octet-stream" : mime_type(path), (long long)f_size(&file),
               download ? "Content-Disposition: attachment\r\n" : NULL);
}

// The request's head is complete (in 'head', ending "\r\n\r\n"); 'extra' bytes
// of a body arrived with it and sit at head + head_len.
// The Console tab (webcon.c): open, read, keys, close
static void console_request(const char *what, const char *query) {
    char v[24];
    uint32_t id = query_get(query, "id", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 16) : 0;
    if (strcmp(what, "open") == 0) {
        uint32_t tok, at;
        uint8_t busy[4];
        bool take = query_get(query, "take", v, sizeof v) && v[0] == '1';
        int r = webcon_open(peer_ip, take, &tok, &at, busy);
        if (r == WEBCON_BUSY) reply_text(409, "Conflict", "in use from %u.%u.%u.%u", busy[0], busy[1], busy[2], busy[3]);
        else if (r == WEBCON_CLOSING) reply_text(409, "Conflict", "the last session's command is still ending; try again");
        else if (r != WEBCON_OK) reply_text(503, "Service Unavailable", "no PSRAM");
        else reply_text(200, "OK", "{\"id\":\"%08lx\",\"seq\":%lu}", (unsigned long)tok, (unsigned long)at);
    } else if (strcmp(what, "read") == 0) {
        uint32_t since = query_get(query, "since", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 0, next;
        bool lost;
        int n = webcon_read(id, since, sbuf, 8192, &next, &lost);      // sbuf is free: no upload is running
        if (n < 0) { reply_text(410, "Gone", "the console session has ended"); return; }
        char extra[64];
        snprintf(extra, sizeof extra, "X-Seq: %lu\r\n%s", (unsigned long)next, lost ? "X-Lost: 1\r\n" : "");
        reply_head(200, "OK", "application/octet-stream", n, extra);
        buf_src = sbuf;
        buf_len = (size_t)n;
        buf_pos = 0;
        source = SRC_BUF;
    } else if (strcmp(what, "keys") == 0) {
        char *k = q_to;                             // up to PATH_MAX_LEN keys a request
        if (!query_get(query, "k", k, sizeof q_to)) { reply_text(400, "Bad Request", "no keys (or too many)"); return; }
        int took = webcon_keys(id, (const uint8_t *)k, (int)strlen(k));
        if (took < 0) reply_text(410, "Gone", "the console session has ended");
        else reply_text(200, "OK", "%d", took);
    } else if (strcmp(what, "close") == 0) {
        webcon_close(id);
        reply_text(200, "OK", "ok");
    } else {
        reply_text(404, "Not Found", "no such request");
    }
}

// The Screen tab's remote control (remote.c): open, screen, input, close.
// HTTPS only: the keys typed would otherwise cross the network readable.
static void remote_request(const char *what, const char *query) {
    char v[24];
    uint32_t id = query_get(query, "id", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 16) : 0;
    if (!conns[cur].tls) {
        if (strcmp(what, "open") == 0) {
            console_alert(ANSI_YELLOW "Web: %s tried to take remote control over plain HTTP (HTTPS only)" ANSI_RESET "\n", peer_text());
            seclog(SEC_FAIL, "Web remote control: %s tried over plain HTTP", peer_text());
        }
        reply_text(403, "Forbidden", "remote control works only over HTTPS: open the https:// address");
        return;
    }
    if (strcmp(what, "open") == 0) {
        uint32_t tok;
        uint8_t busy[4];
        bool take = query_get(query, "take", v, sizeof v) && v[0] == '1';
        int r = remote_open(peer_ip, take, &tok, busy);
        if (r == REMOTE_OFF) reply_text(403, "Forbidden", "remote control is off: 'web remote on' at the board allows it");
        else if (r == REMOTE_BUSY) reply_text(409, "Conflict", "in use from %u.%u.%u.%u", busy[0], busy[1], busy[2], busy[3]);
        else if (r != REMOTE_OK) reply_text(503, "Service Unavailable", "the HDMI picture isn't running");
        else reply_text(200, "OK", "{\"id\":\"%08lx\"}", (unsigned long)tok);
    } else if (strcmp(what, "screen") == 0) {
        uint32_t have = query_get(query, "have", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 0;
        int n;
        const uint8_t *r = remote_screen(id, have, &n);
        if (!r) {
            if (n < 0) reply_text(503, "Service Unavailable", "the HDMI picture isn't running");
            else reply_text(410, "Gone", "remote control has ended");
            return;
        }
        reply_head(200, "OK", "application/octet-stream", n, NULL);
        buf_src = r;
        buf_len = (size_t)n;
        buf_pos = 0;
        source = SRC_BUF;
    } else if (strcmp(what, "input") == 0) {
        static char WEB_PSRAM e[TARGET_MAX + 1];
        if (!query_get(query, "e", e, sizeof e)) { reply_text(400, "Bad Request", "no events (or too many)"); return; }
        int took = remote_input(id, e);
        if (took < 0) reply_text(410, "Gone", "remote control has ended");
        else reply_text(200, "OK", "%d", took);
    } else if (strcmp(what, "paste") == 0) {
        static char WEB_PSRAM t[TARGET_MAX + 1];
        if (!query_get(query, "t", t, sizeof t)) { reply_text(400, "Bad Request", "no text (or too much at once)"); return; }
        bool first = query_get(query, "s", v, sizeof v) && v[0] == '1';
        bool last = query_get(query, "e", v, sizeof v) && v[0] == '1';
        int got = remote_paste(id, t, first, last);
        if (got == -1) reply_text(410, "Gone", "remote control has ended");
        else if (got == -2) reply_text(413, "Payload Too Large", "too much to paste (at most %d KB)", REMOTE_PASTE_MAX / 1024);
        else reply_text(200, "OK", "%d", got);
    } else if (strcmp(what, "clip") == 0) {
        static char WEB_PSRAM clip[REMOTE_PASTE_MAX];
        uint32_t ver;
        bool cut;
        int n = remote_clip(id, clip, sizeof clip, &ver, &cut);
        if (n < 0) { reply_text(410, "Gone", "remote control has ended"); return; }
        char extra[64];
        snprintf(extra, sizeof extra, "X-Clip: %lu\r\n%s", (unsigned long)ver, cut ? "X-Cut: 1\r\n" : "");
        reply_head(200, "OK", "text/plain; charset=us-ascii", n, extra);
        buf_src = (const uint8_t *)clip;
        buf_len = (size_t)n;
        buf_pos = 0;
        source = SRC_BUF;
    } else if (strcmp(what, "close") == 0) {
        remote_close(id);
        reply_text(200, "OK", "ok");
    } else {
        reply_text(404, "Not Found", "no such request");
    }
}

// The Firmware tab (fwupdate.c): status (GET), check a .uf2 already uploaded
// to the card, install it, roll back, cancel (POST with the X-Shred header).
// Installing and rolling back: HTTPS only, and logged.
static void firmware_request(const char *what, const char *query) {
    char err[240];
    if (strcmp(what, "status") == 0) {
        char *json = (char *)sbuf;                  // free while no upload is running
        int n = fwu_status_json(json, 1500);
        reply_head(200, "OK", "application/json", n, NULL);
        if (n > OUT_MAX - out_len) n = OUT_MAX - out_len;
        memcpy(out + out_len, json, (size_t)n);
        out_len += n;
        return;
    }
    if (strcmp(what, "cancel") == 0) { fwu_discard(); reply_text(200, "OK", "ok"); return; }
    if (strcmp(what, "check") == 0) {
        if (!fs_mounted()) { reply_text(503, "Service Unavailable", "no SD card"); return; }
        if (!query_get(query, "path", q_path, sizeof q_path) || !path_ok(q_path)) { reply_text(400, "Bad Request", "bad or missing path"); return; }
        fw_info_t i;
        if (!fwu_load_file(q_path, &i, err, sizeof err)) { reply_text(422, "Unprocessable Content", "%s", err); return; }
        firmware_request("status", NULL);
        return;
    }
    bool install = strcmp(what, "install") == 0, back = strcmp(what, "rollback") == 0;
    if (!install && !back) { reply_text(404, "Not Found", "no such request"); return; }
    if (!conns[cur].tls) {
        console_alert(ANSI_YELLOW "Web: %s tried to %s the firmware over plain HTTP (HTTPS only)" ANSI_RESET "\n",
                      peer_text(), install ? "update" : "roll back");
        seclog(SEC_FAIL, "Web firmware %s: %s tried over plain HTTP", install ? "update" : "rollback", peer_text());
        reply_text(403, "Forbidden", "the firmware can be changed only over HTTPS: open the https:// address");
        return;
    }
    fw_info_t i;
    bool ok = install ? fwu_install(FWSRC_WEB, true, err, sizeof err) : fwu_rollback(true, err, sizeof err);
    if (!ok) { reply_text(409, "Conflict", "%s", err); return; }
    if (install && fwu_loaded(&i)) seclog(SEC_FIRMWARE, "Web: %s installed shred OS %s", peer_text(), i.label);
    else seclog(SEC_FIRMWARE, "Web: %s rolled shred OS back", peer_text());
    seclog_flush();
    reply_text(200, "OK", "restarting");
}

static void handle_request(int extra) {
    keep_ok = false;
    char *line_end = strstr(head, "\r\n");
    char method[8];
    if (!line_end) { reply_text(400, "Bad Request", "bad request"); return; }
    *line_end = '\0';
    char fmt[24];
    snprintf(fmt, sizeof fmt, "%%7s %%%ds", TARGET_MAX);
    int got = sscanf(head, fmt, method, target);
    quiet = got == 2 && (strncmp(target, "/api/console/", 13) == 0 || strncmp(target, "/api/remote/screen", 18) == 0 ||
                         strncmp(target, "/api/remote/input", 17) == 0 || strncmp(target, "/api/remote/paste", 17) == 0 ||
                         strncmp(target, "/api/remote/clip", 16) == 0);
    if (log_on && !quiet) console_notify(ANSI_GRAY "Web < %s %s (%s)" ANSI_RESET "\n", got >= 1 ? method : "?", got == 2 ? target : "?", peer_text());
    *line_end = '\r';
    if (got != 2 || target[0] != '/') { reply_text(400, "Bad Request", "bad request"); return; }
    {   // The connection can stay open if nothing more of this request is still to come
        const char *c = header("Connection"), *cl = header("Content-Length");
        keep_ok = extra == 0 && !(cl && strtoul(cl, NULL, 10) > 0) && !(c && strncasecmp(c, "close", 5) == 0);
    }
    bool is_get = strcmp(method, "GET") == 0, is_post = strcmp(method, "POST") == 0;
    if (!is_get && !is_post) { reply_text(405, "Method Not Allowed", "only GET and POST"); return; }

    if (!authorized()) return;

    char *query = strchr(target, '?');
    if (query) *query++ = '\0';
    if (!url_decode(target)) { reply_text(400, "Bad Request", "bad address"); return; }

    // Anything that changes the card must be a POST with our header: a page on
    // some other site can make a browser send a plain request here, but not
    // one with a header of its own choosing.
    bool changes = strcmp(target, "/api/put") == 0 || strcmp(target, "/api/delete") == 0 ||
                   strcmp(target, "/api/mkdir") == 0 || strcmp(target, "/api/rename") == 0 ||
                   strcmp(target, "/api/console/open") == 0 || strcmp(target, "/api/console/keys") == 0 ||
                   strcmp(target, "/api/console/close") == 0 || strcmp(target, "/api/remote/open") == 0 ||
                   strcmp(target, "/api/remote/input") == 0 || strcmp(target, "/api/remote/close") == 0 ||
                   strcmp(target, "/api/remote/paste") == 0 || strncmp(target, "/api/firmware/", 14) == 0;
    if (strcmp(target, "/api/firmware/status") == 0) changes = false;      // (the one firmware request that only reads)
    if (changes && (!is_post || !header("X-Shred"))) {
        reply_text(403, "Forbidden", "this request must be a POST with an X-Shred header");
        return;
    }
    if (is_post && !changes) { reply_text(405, "Method Not Allowed", "nothing here takes a POST"); return; }

    bool has_path = query_get(query, "path", q_path, sizeof q_path) && path_ok(q_path);

    if (strcmp(target, "/") == 0) {
        source = SRC_PAGE;
        page_pos = 0;
        reply_head(200, "OK", "text/html; charset=utf-8", (long)(sizeof httpd_page - 1), NULL);
    } else if (strcmp(target, "/api/status") == 0) {
        char *json = (char *)sbuf;                  // free while no upload is running
        int n = sysinfo_json(json, 1500, requests);
        reply_head(200, "OK", "application/json", n, NULL);
        if (n > OUT_MAX - out_len) n = OUT_MAX - out_len;
        memcpy(out + out_len, json, (size_t)n);
        out_len += n;
    } else if (strcmp(target, "/api/screen") == 0) {
        // The HDMI picture as it is this moment: 8 bytes ("SHR1", width,
        // height), then the pixels (one byte each, RRRGGGBB) packed as refill() says
        const uint8_t *fb = video_running() ? video_fb() : NULL;
        if (!fb) { reply_text(503, "Service Unavailable", "video isn't running"); return; }
#ifndef HTTPD_HOST_TEST
        if (!shot) { shot = ppool_alloc(SHOT_BYTES, PP_SYS); ppool_label(shot, "web screen view"); }
#else
        static uint8_t host_shot[SHOT_BYTES];
        shot = host_shot;
#endif
        if (!shot) { reply_text(503, "Service Unavailable", "not enough free PSRAM for the picture (300 KB)"); return; }
        shot_used_at = time_us_64();
        memcpy(shot, fb, SHOT_BYTES);
        shot_pos = 0;
        source = SRC_SCREEN;
        reply_head(200, "OK", "application/octet-stream", -1, NULL);
        static const uint8_t magic[8] = { 'S', 'H', 'R', '1', VIDEO_WIDTH & 0xFF, VIDEO_WIDTH >> 8, VIDEO_HEIGHT & 0xFF, VIDEO_HEIGHT >> 8 };
        memcpy(out + out_len, magic, sizeof magic);
        out_len += (int)sizeof magic;
    } else if (strncmp(target, "/api/console/", 13) == 0) {
        console_request(target + 13, query);
    } else if (strncmp(target, "/api/remote/", 12) == 0) {
        remote_request(target + 12, query);
    } else if (strncmp(target, "/api/firmware/", 14) == 0) {
        firmware_request(target + 14, query);
    } else if (strncmp(target, "/api/", 5) == 0 && !fs_mounted()) {
        reply_text(503, "Service Unavailable", "no SD card");
    } else if (strcmp(target, "/api/list") == 0) {
        if (!has_path) { reply_text(400, "Bad Request", "bad or missing path"); return; }
        FRESULT r = f_opendir(&dir, q_path);
        if (r != FR_OK) { reply_fr(r, q_path); return; }
        dir_open = true;
        dir_first = true;
        source = SRC_DIR;
        reply_head(200, "OK", "application/json", -1, NULL);
        json_escape(esc_buf, sizeof esc_buf, q_path);
        out_len += snprintf((char *)out + out_len, (size_t)(OUT_MAX - out_len), "{\"path\":\"%s\",\"entries\":[", esc_buf);
    } else if (strcmp(target, "/api/speed") == 0) {            // KB of zeros (the page times it, for estimates)
        char v[12];
        uint32_t kb = query_get(query, "kb", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 256;
        if (kb < 16) kb = 16;
        if (kb > 4096) kb = 4096;
        source_close();
        zero_left = kb * 1024u;
        quiet = true;
        reply_head(200, "OK", "application/octet-stream", (long long)zero_left, NULL);
        source = SRC_ZERO;
    } else if (strcmp(target, "/api/backup") == 0) {           // the whole card as a ZIP (?info=1: just how big)
        uint64_t len = 0, bytes = 0;
        uint32_t files = 0;
        char name[40], err[80], v[8];
        bool info = query_get(query, "info", v, sizeof v);
        uint32_t test_kb = query_get(query, "test", v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 0;
        if (!backup_zip_start(&len, &files, &bytes, name, sizeof name, err, sizeof err)) {
            reply_text(409, "Conflict", "%s", err);
            return;
        }
        if (info) {
            backup_zip_close();
            int k = snprintf(text_buf, sizeof text_buf, "{\"files\":%lu,\"bytes\":%llu,\"zip\":%llu,\"rate\":%lu}",
                             (unsigned long)files, (unsigned long long)bytes, (unsigned long long)len, (unsigned long)backup_web_rate());
            source_close();
            reply_head(200, "OK", "application/json", k, NULL);
            memcpy(out + out_len, text_buf, (size_t)k);
            out_len += k;
            return;
        }
        source_close();
        zip_sent = 0;
        if (test_kb) {                              // the start of the real thing (the card read as it will be)
            if (test_kb > 4096) test_kb = 4096;
            zip_len = (uint64_t)test_kb * 1024u < len ? (uint64_t)test_kb * 1024u : len;
            zip_test = true;
            quiet = true;
            reply_head(200, "OK", "application/octet-stream", (long long)zip_len, NULL);
            source = SRC_ZIP;
            return;
        }
        zip_len = len;
        zip_t0 = time_us_64();
        snprintf(text_buf, sizeof text_buf, "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
        reply_head(200, "OK", "application/zip", (long long)len, text_buf);
        source = SRC_ZIP;
        console_notify("Web: backup download started (%lu files, %llu MB) for %s\n", (unsigned long)files,
                       (unsigned long long)(len >> 20), peer_text());
    } else if (strcmp(target, "/api/get") == 0) {
        if (!has_path) { reply_text(400, "Bad Request", "bad or missing path"); return; }
        serve_file(q_path, true);
    } else if (strcmp(target, "/api/delete") == 0) {
        if (!has_path || strcmp(q_path, "/") == 0) { reply_text(400, "Bad Request", "bad or missing path"); return; }
        FRESULT r = f_unlink(q_path);
        if (r != FR_OK) reply_fr(r, q_path); else reply_text(200, "OK", "ok");
    } else if (strcmp(target, "/api/mkdir") == 0) {
        if (!has_path) { reply_text(400, "Bad Request", "bad or missing path"); return; }
        FRESULT r = f_mkdir(q_path);
        if (r != FR_OK) reply_fr(r, q_path); else reply_text(200, "OK", "ok");
    } else if (strcmp(target, "/api/rename") == 0) {
        bool ok = query_get(query, "from", q_path, sizeof q_path) && path_ok(q_path) && strcmp(q_path, "/") != 0 &&
                  query_get(query, "to", q_to, sizeof q_to) && path_ok(q_to);
        if (!ok) { reply_text(400, "Bad Request", "bad or missing names"); return; }
        FRESULT r = f_rename(q_path, q_to);
        if (r != FR_OK) reply_fr(r, q_to); else reply_text(200, "OK", "ok");
    } else if (strcmp(target, "/api/put") == 0) {
        keep_ok = false;                            // uploads: one a connection, as before
        const char *cl = header("Content-Length");
        if (!has_path || !cl || !isdigit((unsigned char)*cl)) { reply_text(400, "Bad Request", "bad path, or no Content-Length"); return; }
        unsigned long long want = strtoull(cl, NULL, 10);
        if (want > 0xFFFFFFFFull) { reply_text(413, "Content Too Large", "too big"); return; }
        FRESULT r = f_stat(q_path, &finfo);
        if (r == FR_OK && (finfo.fattrib & AM_DIR)) { reply_text(409, "Conflict", "%s is a folder", q_path); return; }
        if (strlen(q_path) + 6 > PATH_MAX_LEN) { reply_text(400, "Bad Request", "name too long"); return; }
        snprintf(q_part, sizeof q_part, "%s.part", q_path);
        r = f_open(&file, q_part, FA_WRITE | FA_CREATE_ALWAYS);
        if (r != FR_OK) { reply_fr(r, q_path); return; }
        file_open = true;
        uploading = true;
        body_left = (uint32_t)want;
        stored = 0;
        slen = 0;
        size_t take = (size_t)extra < body_left ? (size_t)extra : body_left;    // what came with the head
        memcpy(sbuf, head + head_len, take);
        slen = take;
        body_left -= (uint32_t)take;
        state = ST_BODY;
    } else if (strncmp(target, "/api/", 5) == 0) {
        reply_text(404, "Not Found", "no such request");
    } else {
        // A file from \wwwroot
        char *p = target;
        if (!path_ok(p) || strlen(p) + sizeof WEB_ROOT > PATH_MAX_LEN) { reply_text(404, "Not Found", "not found"); return; }
        snprintf(q_path, sizeof q_path, "%s%s", WEB_ROOT, p);
        if (!fs_mounted()) { reply_text(404, "Not Found", "not found"); return; }
        serve_file(q_path, false);
    }
}

// Write the collected upload data to the card. False (with the refusal
// prepared) if the card won't take it.
static bool store_flush(void) {
    UINT put = 0;
    if (slen == 0) return true;
    FRESULT r = f_write(&file, sbuf, (UINT)slen, &put);
    bool ok = (r == FR_OK && put == slen);
    stored += put;
    slen = 0;
    if (!ok) {
        upload_abandon();                           // don't leave half a file (the old one stays)
        reply_text(507, "Insufficient Storage", "writing failed (card full?)");
    }
    return ok;
}

// ---------------------------------------------------------------------------
// The connection
// ---------------------------------------------------------------------------

// In "both" mode the first socket stays plain HTTP and the others are HTTPS
static bool socket_is_tls(int i) {
    return (mode & WEB_HTTPS) && (!(mode & WEB_HTTP) || i > 0);
}

static void listen_on(int i) {
    conn_t *c = &conns[i];
    if (c->tls) tls_abort(i);
    c->open = c->closing = c->announced = false;
    c->tls = socket_is_tls(i);
    if (w5500_present()) w5500_tcp_listen(web_socks[i], c->tls ? WEB_PORT_TLS : WEB_PORT);
}

// Drop it now
static void drop_conn(int i) {
    w5500_tcp_disconnect(web_socks[i]);
    listen_on(i);
}

// Close it: a TLS connection first says goodbye (close_notify), which the
// browser needs to know the reply wasn't cut short
static void close_conn(int i) {
    conn_t *c = &conns[i];
    if (c->tls && c->open && tls_state(i) == TLS_OPEN) {
        tls_close(i);
        c->closing = true;
        c->close_by = make_timeout_time_ms(CLOSE_MS);
        return;
    }
    drop_conn(i);
}

static void finish_close(int i) {
    conn_t *c = &conns[i];
    int s = web_socks[i];
    uint8_t st = w5500_socket_status(s);
    bool alive = st == W5500_SOCK_ESTABLISHED || st == W5500_SOCK_CLOSE_WAIT;
    if (alive) tls_pump(i, s);
    int ts = tls_state(i);
    bool said = ts != TLS_OPEN && ts != TLS_HANDSHAKE && tls_flushed(i) && !w5500_tcp_sending(s);
    if (!alive || said || time_reached(c->close_by)) drop_conn(i);
}

// The connection being answered: its bytes, plain or through TLS
static size_t conn_recv(uint8_t *d, size_t n) {
    if (!conns[cur].tls) return w5500_tcp_recv(sock, d, n);
    tls_pump(cur, sock);
    return tls_read(cur, d, n);
}

static size_t conn_send(const uint8_t *d, size_t n) {
    if (!conns[cur].tls) return w5500_tcp_send(sock, d, n);
    size_t took = tls_write(cur, d, n);
    tls_pump(cur, sock);
    return took;
}

// Still sending (or, for TLS, still encrypting) what was handed over
static bool conn_sending(void) {
    if (!conns[cur].tls) return w5500_tcp_sending(sock);
    tls_pump(cur, sock);
    return !tls_flushed(cur) || w5500_tcp_sending(sock);
}

// Nothing more can arrive from the browser (it closed its side, and all it sent has been read)
static bool conn_drained(uint8_t st) {
    if (st != W5500_SOCK_CLOSE_WAIT || w5500_tcp_available(sock) > 0) return false;
    if (!conns[cur].tls) return true;
    int ts = tls_state(cur);
    return (ts != TLS_OPEN && ts != TLS_HANDSHAKE) || !tls_in_pending(cur);
}

// TLS: keep every connection's encrypted bytes moving (handshakes go on while another is answered)
static void pump_all(void) {
    for (int i = 0; i < WEB_SOCKETS; i++)
        if (conns[i].tls && conns[i].open && !conns[i].lent && !conns[i].borrowed) tls_pump(i, web_socks[i]);
}

// The request is over (answered, or given up): back to waiting for the next one
static void request_done(bool keep_open) {
    upload_abandon();                               // an upload that didn't finish (timed out, dropped)
    source_close();
    head_len = out_len = out_pos = 0;
    slen = 0;
    if (keep_open) conns[cur].last = get_absolute_time();
    else close_conn(cur);
    state = ST_LISTEN;
}

static void hang_up(void) { request_done(false); }

// Between requests: look after every socket, and pick a request to answer
static void pick_request(void) {
    absolute_time_t now = get_absolute_time();
    bool any_open = false;
    for (int k = 0; k < WEB_SOCKETS; k++) {
        int i = (next_turn + k) % WEB_SOCKETS;
        conn_t *c = &conns[i];
        if (c->lent || c->borrowed) continue;
        if (c->closing) { finish_close(i); any_open = true; continue; }
        int s = web_socks[i];
        uint8_t st = w5500_socket_status(s);
        if (st == W5500_SOCK_ESTABLISHED || st == W5500_SOCK_CLOSE_WAIT) {
            if (!c->open) {
                c->open = true; c->replies = 0; c->last = now;
                if (c->tls) tls_open(i);            // core 1 starts the handshake
            }
            bool arriving;
            if (c->tls) {
                tls_pump(i, s);
                int ts = tls_state(i);
                if (ts == TLS_FAILED || ts == TLS_CLOSED || ts == TLS_IDLE) {
                    if (ts == TLS_FAILED && log_on) {
                        uint8_t ip[4];
                        w5500_tcp_peer(s, ip, NULL);
                        console_notify(ANSI_GRAY "Web: HTTPS from %u.%u.%u.%u failed: %s" ANSI_RESET "\n", ip[0], ip[1], ip[2], ip[3], tls_error(i));
                    }
                    drop_conn(i);
                    continue;
                }
                if (ts == TLS_OPEN && !c->announced) {
                    c->announced = true;
                    c->last = now;
                    if (log_on) console_notify(ANSI_GRAY "Web: HTTPS connection (%s)" ANSI_RESET "\n", tls_info(i));
                }
                if (ts == TLS_HANDSHAKE) {
                    if (absolute_time_diff_us(c->last, now) > (int64_t)IDLE_MS * 1000) drop_conn(i);
                    else any_open = true;
                    continue;
                }
                arriving = tls_available(i) > 0;
            } else {
                arriving = w5500_tcp_available(s) > 0;
            }
            if (arriving) {                         // a request is arriving: answer it
                cur = i;
                sock = s;
                next_turn = (i + 1) % WEB_SOCKETS;
                w5500_tcp_peer(sock, peer_ip, NULL);
                state = ST_HEAD;
                head_len = 0;
                last_activity = now;
                return;
            }
            int limit = c->replies > 0 ? KEEP_IDLE_MS : IDLE_MS;
            bool gone = st == W5500_SOCK_CLOSE_WAIT && (!c->tls || (!tls_in_pending(i) && w5500_tcp_available(s) == 0));
            if (gone || absolute_time_diff_us(c->last, now) > (int64_t)limit * 1000) close_conn(i);
            if (c->open) any_open = true;
        } else if (st == W5500_SOCK_CLOSED) {
            listen_on(i);                           // closed under us (cable out, chip reset) or by the browser
        } else if (st != W5500_SOCK_LISTEN) {
            any_open = true;                        // opening or closing: look again soon
        }
    }
    // With connections open, their next requests are looked for at every call;
    // with none, a few times a second is enough
    next_poll = any_open ? now : make_timeout_time_ms(POLL_IDLE_MS);
}

static bool can_use_bus(void) {
    return get_core_num() == 0 && !spibus_busy();
}

static void task(void) {
    pump_all();
    uint8_t st = state == ST_LISTEN ? 0 : w5500_socket_status(sock);
    absolute_time_t slice = make_timeout_time_us(SLICE_US);

    if (state == ST_LISTEN) {
        pick_request();
        if (state == ST_LISTEN) return;
        st = w5500_socket_status(sock);
    }

    bool alive = (st == W5500_SOCK_ESTABLISHED || st == W5500_SOCK_CLOSE_WAIT);
    if (!alive) { hang_up(); return; }
    if (absolute_time_diff_us(last_activity, get_absolute_time()) > (int64_t)IDLE_MS * 1000) { hang_up(); return; }

    if (state == ST_HEAD) {
        size_t got = conn_recv((uint8_t *)head + head_len, (size_t)(HEAD_MAX - head_len));
        if (got == 0) {
            if (conn_drained(st)) hang_up();        // gone without asking for anything
            else if (conns[cur].tls && tls_state(cur) != TLS_OPEN) hang_up();
            return;
        }
        last_activity = get_absolute_time();
        int scan_from = head_len > 3 ? head_len - 3 : 0;
        head_len += (int)got;
        head[head_len] = '\0';
        char *end = strstr(head + scan_from, "\r\n\r\n");
        if (!end) {
            if (head_len >= HEAD_MAX) reply_text(431, "Request Header Fields Too Large", "request too long");
            return;
        }
        int total = head_len;
        head_len = (int)(end + 4 - head);           // the body, if any, starts here
        end[2] = '\0';                              // the header text ends after its last line, before the body
        handle_request(total - head_len);
        return;
    }

    if (state == ST_BODY) {
        for (;;) {
            if (body_left == 0) {
                if (!store_flush()) return;
                FRESULT r = f_close(&file);
                file_open = false;
                uploading = false;
                if (r == FR_OK) {                   // all here: it replaces the old file
                    FRESULT u = f_unlink(q_path);
                    r = (u == FR_OK || u == FR_NO_FILE) ? f_rename(q_part, q_path) : u;
                }
                if (r != FR_OK) { f_unlink(q_part); reply_fr(r, q_path); return; }
                reply_text(200, "OK", "ok %lu", (unsigned long)stored);
                return;
            }
            size_t want = STORE_BUF - slen;
            if (want > body_left) want = body_left;
            size_t got = conn_recv(sbuf + slen, want);
            if (got == 0) {
                if (conn_drained(st) || (conns[cur].tls && tls_state(cur) != TLS_OPEN)) {   // gave up part way
                    upload_abandon();
                    hang_up();
                }
                return;
            }
            last_activity = get_absolute_time();
            slen += got;
            body_left -= (uint32_t)got;
            if (slen == STORE_BUF && !store_flush()) return;
            if (time_reached(slice)) return;
        }
    }

    if (state == ST_SEND) {
        for (;;) {
            if (out_pos >= out_len && !refill()) {
                if (keep) {                         // the connection stays for its next request
                    keep = false;
                    request_done(true);
                    return;
                }
                state = ST_FINISH;
                finish_by = make_timeout_time_ms(FINISH_MS);
                return;
            }
            size_t took = conn_send(out + out_pos, (size_t)(out_len - out_pos));
            if (took == 0) {                        // the last piece is still being encrypted or sent:
                if (time_reached(slice)) return;    // wait for it while this turn lasts (going round the
                if (!conns[cur].tls) {              // main loop first can take 100 ms with shredx on, and
                    uint8_t s2 = w5500_socket_status(sock);     // one piece a turn is 20 KB/s)
                    if (s2 != W5500_SOCK_ESTABLISHED && s2 != W5500_SOCK_CLOSE_WAIT) return;
                }
                busy_wait_us(50);
                continue;
            }
            out_pos += (int)took;
            last_activity = get_absolute_time();
            if (time_reached(slice)) return;
        }
    }

    if (state == ST_FINISH) {                       // everything handed over: wait until it has really gone
        if (!conn_sending() || time_reached(finish_by)) hang_up();
    }
}

int httpd_lend_sockets(int *socks, int max) {
    int n = 0;
    if (state == ST_OFF) return 0;
    for (int i = 1; i < WEB_SOCKETS && n < max; i++) {        // never the first: the server keeps going on it
        conn_t *c = &conns[i];
        bool busy = c->open || c->lent || c->borrowed || (state != ST_LISTEN && cur == i);
        if (busy || w5500_socket_status(web_socks[i]) != W5500_SOCK_LISTEN) continue;
        w5500_socket_close(web_socks[i]);
        c->lent = true;
        socks[n++] = web_socks[i];
    }
    return n;
}

// One socket for as long as it's wanted (the radio). Off: any of the web
// server's sockets that is closed. -1 if none can be spared.
int httpd_borrow_socket(void) {
    for (int i = WEB_SOCKETS - 1; i >= 1 || (state == ST_OFF && i >= 0); i--) {
        conn_t *c = &conns[i];
        if (c->borrowed || c->lent) continue;
        int s = web_socks[i];
        if (state == ST_OFF) {
            if (w5500_socket_status(s) != W5500_SOCK_CLOSED) continue;
        } else {
            bool busy = c->open || (state != ST_LISTEN && cur == i);
            if (busy || w5500_socket_status(s) != W5500_SOCK_LISTEN) continue;
            w5500_socket_close(s);
        }
        c->borrowed = true;
        return s;
    }
    return -1;
}

void httpd_give_back(int sock) {
    for (int i = 0; i < WEB_SOCKETS; i++) {
        if (web_socks[i] != sock || !conns[i].borrowed) continue;
        conns[i].borrowed = false;
        w5500_socket_close(sock);
        if (state != ST_OFF) listen_on(i);
    }
}

void httpd_return_sockets(void) {
    for (int i = 0; i < WEB_SOCKETS; i++) {
        if (!conns[i].lent) continue;
        conns[i].lent = false;
        w5500_socket_close(web_socks[i]);
        if (state != ST_OFF) listen_on(i);
    }
}

void httpd_task(void) {
#ifndef HTTPD_HOST_TEST
    if (shot && source != SRC_SCREEN && time_us_64() - shot_used_at > 10000000u) { ppool_free(shot); shot = NULL; }
#endif
    static bool busy = false;
    if (state == ST_OFF || busy || !can_use_bus()) return;
    webcon_task();                                  // a Console tab that has gone quiet
    if (state == ST_LISTEN && !time_reached(next_poll)) return;
    busy = true;
    task();
    busy = false;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_addresses(void) {
    uint8_t ip[4] = { 0 };
    w5500_get_ip(ip, NULL, NULL);
    if (!net_ready()) {
        printf("Web server on%s\n", w5500_present() ? " (no network address yet)" : " (no W5500 found yet)");
        return;
    }
    if (mode & WEB_HTTPS) printf("Web server on: https://%u.%u.%u.%u/\n", ip[0], ip[1], ip[2], ip[3]);
    if (mode & WEB_HTTP)  printf("%s http://%u.%u.%u.%u/%s\n", (mode & WEB_HTTPS) ? "          and" : "Web server on:",
                                 ip[0], ip[1], ip[2], ip[3], (mode & WEB_HTTPS) ? " (not encrypted)" : "");
}

static void stop(void) {
    seclog(SEC_CHANGE, "Web server off");
    source_close();
    for (int i = 0; i < WEB_SOCKETS; i++) {
        if (conns[i].borrowed) continue;            // the radio's: it gives it back
        w5500_tcp_disconnect(web_socks[i]);
        w5500_socket_close(web_socks[i]);
        conns[i].open = conns[i].lent = conns[i].closing = false;
    }
    if (mode & WEB_HTTPS) tls_stop();
    for (int i = 0; i < WEB_SOCKETS; i++) conns[i].tls = false;
    state = ST_OFF;
    mode = 0;
    session_ok = false;
    uint8_t cip[4];
    if (webcon_active(cip)) webcon_close_all();
    remote_end_all("the web server stopped");
}

static void turn_on(int want) {
    pwstore_load(&pw);
    if (!pwhash_selftest()) { printf(ANSI_RED "Web server not started: the password hashing self-test failed" ANSI_RESET "\n"); return; }
    if (!pw.set) {
        printf(ANSI_YELLOW "Web server not started: it needs a password." ANSI_RESET "\nSet one with 'web passwd', then 'web on'.\n");
        return;
    }
    if (!WEB_PSRAM_READY()) { printf(ANSI_RED "Web server not started: it keeps its buffers in PSRAM, which wasn't found" ANSI_RESET "\n"); return; }
    if (state != ST_OFF && want == mode) { print_addresses(); return; }
    if (state != ST_OFF) stop();                    // a different mode: start again
    if ((want & WEB_HTTPS) && !tls_start()) {       // key and certificate ready, core 1 serving
        printf("Web server not started.\n");
        return;
    }
    mode = want;
    state = ST_LISTEN;
    next_poll = get_absolute_time();
    head_len = out_len = out_pos = 0;
    for (int i = 0; i < WEB_SOCKETS; i++) { conns[i].tls = false; if (!conns[i].borrowed) listen_on(i); }
    seclog(SEC_CHANGE, "Web server on: %s", mode == WEB_HTTP ? "HTTP (not encrypted)" : mode == WEB_HTTPS ? "HTTPS" : "HTTPS and HTTP (not encrypted)");
    print_addresses();
    if (mode & WEB_HTTP)
        printf(ANSI_YELLOW "Warning: plain HTTP isn't secure. The web password and everything on the page\n"
               "cross the network unencrypted; %s" ANSI_RESET "\n",
               (mode & WEB_HTTPS) ? "use the https:// address ('web on https'\nturns HTTP off)."
                                  : "'web on https' serves the same pages encrypted.");
}

static void turn_off(void) {
    if (state == ST_OFF) { printf("Web server is off\n"); return; }
    stop();
    printf("Web server off\n");
}

static void status(void) {
    pwstore_load(&pw);
    printf("Web server   : ");
    if (state == ST_OFF) printf("off ('web on' starts it)\n");
    else {
        int open = 0;
        for (int i = 0; i < WEB_SOCKETS; i++) open += conns[i].open;
        printf(ANSI_BGREEN "on" ANSI_RESET ", %s, %lu requests answered, %d connection%s open\n",
               mode == WEB_HTTP ? "HTTP (port 80, not encrypted)" : mode == WEB_HTTPS ? "HTTPS (port 443)" : "HTTPS (port 443) and HTTP (port 80)",
               requests, open, open == 1 ? "" : "s");
        for (int i = 0; i < WEB_SOCKETS; i++)
            if (conns[i].tls && conns[i].open && tls_state(i) == TLS_OPEN) printf("Encryption   : %s\n", tls_info(i));
    }
    if (pw.set) printf("Password     : set (salted hash, %lu iterations)\n", (unsigned long)pw.iterations);
    else        printf("Password     : " ANSI_YELLOW "none" ANSI_RESET ": the server won't start until 'web passwd' sets one\n");
    printf("Certificate  : 'cert' shows it (HTTPS)\n");
    printf("Pages        : Status, Files, Screen, Console; other files from \\wwwroot\n");
    uint8_t cip[4];
    if (webcon_active(cip)) printf("Console tab  : open in the browser at %u.%u.%u.%u\n", cip[0], cip[1], cip[2], cip[3]);
    printf("Remote ctrl  : %s", remote_allowed() ? "allowed (HTTPS only)" : "off ('web remote on')");
    if (remote_holder(cip)) printf(", in use from %u.%u.%u.%u", cip[0], cip[1], cip[2], cip[3]);
    printf("\n");
    printf("File manager : the whole SD card\n");
    printf("Sockets      : W5500");
    for (int i = 0; i < WEB_SOCKETS; i++) printf(" %d%s", web_socks[i], state != ST_OFF ? (conns[i].tls ? " (HTTPS)" : " (HTTP)") : "");
    printf("; one request answered at a time\n");
}

static void usage(void) {
    printf("Usage: web               show the web server's state\n");
    printf("       web on [MODE]     start the server (needs a password). MODE:\n");
    printf("                           http   port %d, not encrypted (the default)\n", WEB_PORT);
    printf("                           https  port %d, encrypted on core 1 ('cert')\n", WEB_PORT_TLS);
    printf("                           both   HTTPS, and plain HTTP on one socket\n");
    printf("                         put it in \\AUTOEXEC.BAT to start it at power-on\n");
    printf("       web off           stop it\n");
    printf("       web passwd [N]    set or remove the password, kept as a salted hash\n");
    printf("                         in the EEPROM; N = hash iterations (default %d)\n", PWSTORE_ITERATIONS);
    printf("       web log on|off    show each request (and HTTPS handshake) on the\n");
    printf("                         consoles\n");
    printf("       web remote on|off allow the Screen tab to use the HDMI screen's\n");
    printf("                         keyboard and mouse (HTTPS only; off by default;\n");
    printf("                         kept in the EEPROM). 'web remote end' cuts it off\n");
    printf("Then open https://ADDRESS/ (or http://) in a browser ('net' shows the address).\n");
    printf("Plain HTTP isn't encrypted: the password crosses the network readable.\n");
}

int httpd_mode(void) { return state == ST_OFF ? 0 : mode; }

uint32_t httpd_iterations(void) {
    pwstore_load(&pw);
    return pw.set ? pw.iterations : 0;
}

// shredx's Settings: set or ("") remove the password; no password, no web server
int httpd_set_password(const char *text, char *msg, size_t n) {
    int r = pwstore_set(&pw, text, msg, n);
    if (r != PWSTORE_FAILED) session_ok = false;    // whoever was signed in must sign in again
    if (r == PWSTORE_REMOVED && state != ST_OFF) turn_off();
    return r;
}

bool httpd_handle(const char *cmd) {
    if (strncmp(cmd, "web", 3) != 0 || (cmd[3] != '\0' && cmd[3] != ' ')) return false;
    const char *arg = cmd + 3;
    while (*arg == ' ') arg++;
    if (*arg == '\0')                   status();
    else if (strcmp(arg, "on") == 0 || strcmp(arg, "on http") == 0) turn_on(WEB_HTTP);
    else if (strcmp(arg, "on https") == 0) turn_on(WEB_HTTPS);
    else if (strcmp(arg, "on both") == 0)  turn_on(WEB_HTTP | WEB_HTTPS);
    else if (strcmp(arg, "off") == 0)   turn_off();
    else if (strncmp(arg, "passwd", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *n = arg + 6;
        while (*n == ' ') n++;
        bool removed = pwstore_command(&pw, "web", n);
        session_ok = false;                         // whoever was signed in must sign in again
        if (removed && state != ST_OFF) turn_off(); // no password, no web server
    } else if (strncmp(arg, "remote", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        remote_command(arg + 6);
    } else if (strcmp(arg, "log on") == 0 || strcmp(arg, "log off") == 0) {
        log_on = (arg[5] == 'n');
        printf("Web log %s\n", log_on ? "on: every request is shown here" : "off");
    } else usage();
    return true;
}
