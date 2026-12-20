// shredx AI: ask Groq's language models, in a window on the desktop or with
// 'ai QUESTION' at the prompt (also over telnet and SSH). Built in, so it
// runs alongside a program from the SD card (QBasic, say).
//
// The API key is never seen here: it's kept encrypted in the EEPROM
// (credstore.c, 'ai key set'), unlocked by the console password, and
// webget_start_cred() adds it to the request itself, only for api.groq.com
// over HTTPS. A free key: console.groq.com > API Keys.
//
// Settings are in \CONFIG\AI.CFG (Settings opens it in Notepad; a first one
// is written if there isn't one): the model, its options, the longest
// answer, and the instructions the model is given.
//
// In the window: Enter sends, Shift+Enter starts a new line, Esc stops an
// answer, Up (in an empty box) brings back what you last asked, PgUp/PgDn and
// the wheel scroll. Drag over an answer to highlight it, then Ctrl+C (or
// right-click, Copy); right-click a code block for "Copy this code block"
// (just the code, ready for Notepad), or a message to copy all of it.
//
// Written first as a program (ai.binx, kit 10.12): it still talks to shred
// OS through a shred_api_t table, filled in here with shredx's own calls.
// The big buffers come from shredx's PSRAM only while the window is open.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "gui.h"
#include "gui_prog.h"
#include "gfx.h"
#include "console.h"
#include "credstore.h"
#include "webget.h"
#include "shredos.h"

#define AI_PSRAM    __uninitialized_psram("gui_ai")     // internal RAM is scarce
#define AI_CFG_PATH "/CONFIG/AI.CFG"

#define GROQ_URL    "https://api.groq.com/openai/v1/chat/completions"
#define CRED        "groq"

#define TEXT_MAX    (128 * 1024)    // the conversation's text
#define MSG_MAX     400
#define RUN_MAX     8000            // laid-out pieces of text
#define BODY_MAX    15000           // the request (shred OS sends up to 16 KB with the headers)
#define IN_MAX      6000            // what you type
#define IN_LINES    6               // the box grows to this many lines, then scrolls
#define WIN_W       640
#define WIN_H       460
#define M           8               // margin
#define SB_W        12              // scroll bar
#define BAR_H       36
#define HANG        14              // indent of a message's text

static shred_api_t api_tab;      // shredx's calls (set up in api_init())
static const shred_api_t *api = &api_tab;

// ---------------------------------------------------------------------------
// Settings (\CONFIG\AI.CFG)
// ---------------------------------------------------------------------------

static const char *const default_cfg =
    "# Settings for shredx's AI (and 'ai QUESTION'). Lines starting with # are notes.\r\n"
    "#\r\n"
    "# model: one of Groq's (console.groq.com/docs/models), e.g.\r\n"
    "#   openai/gpt-oss-120b   openai/gpt-oss-20b   (faster)\r\n"
    "model = openai/gpt-oss-120b\r\n"
    "#\r\n"
    "# options: added to the request as they are (JSON). For the gpt-oss models,\r\n"
    "# reasoning_effort is low, medium or high (slower, more thorough). For a\r\n"
    "# model that thinks out loud, try:  options = \"reasoning_format\":\"hidden\"\r\n"
    "options = \"include_reasoning\":false,\"reasoning_effort\":\"low\"\r\n"
    "#\r\n"
    "# The longest answer, in tokens (a token is about 4 letters)\r\n"
    "max_tokens = 2048\r\n"
    "#\r\n"
    "# What the model is told first. One line.\r\n"
    "system = You are a helpful assistant on shred OS, running on a small RP2350 "
    "computer. Its screen shows plain ASCII text only: no emoji, no tables, no "
    "LaTeX. Use short paragraphs, simple lists and ``` code blocks. Be concise "
    "unless asked for detail.\r\n";

static char AI_PSRAM cfg_model[80];
static char AI_PSRAM cfg_options[300];
static char AI_PSRAM cfg_system[1200];
static int cfg_max_tokens;

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
    return s;
}

static void load_cfg(void) {
    static char AI_PSRAM text[4096];
    snprintf(cfg_model, sizeof cfg_model, "openai/gpt-oss-120b");
    snprintf(cfg_options, sizeof cfg_options, "\"include_reasoning\":false,\"reasoning_effort\":\"low\"");
    cfg_max_tokens = 2048;
    const char *sys = strstr(default_cfg, "system = ") + 9;
    snprintf(cfg_system, sizeof cfg_system, "%.*s", (int)(strstr(sys, "\r\n") - sys), sys);

    static FIL AI_PSRAM f;
    UINT n = 0;
    if (f_open(&f, AI_CFG_PATH, FA_READ) != FR_OK) {
        f_mkdir("/CONFIG");
        if (f_open(&f, AI_CFG_PATH, FA_WRITE | FA_CREATE_NEW) == FR_OK) {
            UINT w;
            f_write(&f, default_cfg, (UINT)strlen(default_cfg), &w);
            f_close(&f);
        }
        return;
    }
    f_read(&f, text, sizeof text - 1, &n);
    f_close(&f);
    if (n == 0) return;
    text[n] = '\0';
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        char *l = trim(line);
        char *eq = strchr(l, '=');
        if (*l && *l != '#' && eq) {
            *eq = '\0';
            char *k = trim(l), *v = trim(eq + 1);
            if (!strcasecmp(k, "model") && *v) snprintf(cfg_model, sizeof cfg_model, "%s", v);
            else if (!strcasecmp(k, "options")) snprintf(cfg_options, sizeof cfg_options, "%s", v);
            else if (!strcasecmp(k, "max_tokens")) { int t = atoi(v); if (t >= 16 && t <= 65536) cfg_max_tokens = t; }
            else if (!strcasecmp(k, "system")) snprintf(cfg_system, sizeof cfg_system, "%s", v);
        }
        line = next;
    }
}

// ---------------------------------------------------------------------------
// The conversation
// ---------------------------------------------------------------------------

enum { R_USER, R_AI, R_NOTE };
typedef struct {
    uint8_t  role;
    bool     failed;            // an answer that didn't come (not sent back next time)
    uint32_t start, len;
    int32_t  y0, y1;            // where it's laid out
} msg_t;

static char *text;              // all the messages, one after another (the window's, while it's open)
static uint32_t text_len;
static AI_PSRAM msg_t msgs[MSG_MAX];
static int nmsg;

// The part of a message to show and send: a model that thinks out loud
// puts that in <think>...</think> first
static void visible(int m, const char **p, uint32_t *n) {
    const char *s = text + msgs[m].start;
    uint32_t len = msgs[m].len;
    if (msgs[m].role == R_AI && len >= 7 && !strncmp(s, "<think>", 7)) {
        const char *e = NULL;
        for (uint32_t i = 7; i + 8 <= len; i++) if (!strncmp(s + i, "</think>", 8)) { e = s + i + 8; break; }
        if (!e) { *p = s + len; *n = 0; return; }
        while (e < s + len && (*e == '\n' || *e == ' ')) e++;
        len -= (uint32_t)(e - s);
        s = e;
    }
    *p = s;
    *n = len;
}

// Room for more: the oldest messages go
static bool moved;              // drop_oldest() moved the text: lay it all out again

static void drop_oldest(void) {
    moved = true;
    if (nmsg < 2) { nmsg = 0; text_len = 0; return; }
    uint32_t cut = msgs[1].start;
    memmove(text, text + cut, text_len - cut);
    text_len -= cut;
    memmove(msgs, msgs + 1, sizeof(msg_t) * (nmsg - 1));
    nmsg--;
    for (int i = 0; i < nmsg; i++) msgs[i].start -= cut;
}

static int add_msg(int role) {
    while (nmsg >= MSG_MAX || (nmsg > 1 && text_len > TEXT_MAX - 2048)) drop_oldest();
    msg_t *m = &msgs[nmsg];
    memset(m, 0, sizeof *m);
    m->role = (uint8_t)role;
    m->start = text_len;
    return nmsg++;
}

// Adds to the last message (only the last one grows)
static void append(const char *s, uint32_t n) {
    if (!nmsg) return;
    while (text_len + n > TEXT_MAX && nmsg > 1) drop_oldest();
    if (text_len + n > TEXT_MAX) n = TEXT_MAX - text_len;
    memcpy(text + text_len, s, n);
    text_len += n;
    msgs[nmsg - 1].len += n;
}

// ---------------------------------------------------------------------------
// Text from the model to ASCII (the fonts are ASCII)
// ---------------------------------------------------------------------------

static const char *ascii_for(uint32_t cp) {
    switch (cp) {
        case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x200A: case 0x202F: return " ";
        case 0x200B: case 0x200C: case 0x200D: case 0xFE0F: case 0xFEFF: return "";
        case 0x2018: case 0x2019: case 0x201A: case 0x2032: return "'";
        case 0x201C: case 0x201D: case 0x201E: case 0x2033: return "\"";
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2212: return "-";
        case 0x2014: case 0x2015: return "--";
        case 0x2026: return "...";
        case 0x2022: case 0x25CF: case 0x25AA: case 0x25E6: case 0x2023: case 0x2043: return "*";
        case 0x00D7: return "x";
        case 0x00F7: return "/";
        case 0x00B7: return ".";
        case 0x00B0: return " deg";
        case 0x00B1: return "+/-";
        case 0x00A9: return "(c)";
        case 0x00AE: return "(R)";
        case 0x2122: return "(TM)";
        case 0x00BD: return "1/2";
        case 0x00BC: return "1/4";
        case 0x00BE: return "3/4";
        case 0x00B2: return "^2";
        case 0x00B3: return "^3";
        case 0x00B5: case 0x03BC: return "u";
        case 0x2190: return "<-";
        case 0x2192: return "->";
        case 0x2194: return "<->";
        case 0x21D2: return "=>";
        case 0x2264: return "<=";
        case 0x2265: return ">=";
        case 0x2260: return "!=";
        case 0x2248: return "~";
        case 0x221E: return "inf";
        case 0x221A: return "sqrt";
        case 0x2713: case 0x2714: case 0x2705: return "[x]";
        case 0x2717: case 0x2718: case 0x274C: return "[ ]";
        case 0x20AC: return "EUR";
        case 0x00A3: return "GBP";
        case 0x00A5: return "JPY";
        case 0x03C0: return "pi";
        case 0x0394: return "delta";
        case 0x03A9: return "ohm";
        case 0x2126: return "ohm";
        case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: case 0x00E4: case 0x00E5: return "a";
        case 0x00E7: return "c";
        case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB: return "e";
        case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF: return "i";
        case 0x00F1: return "n";
        case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: case 0x00F8: return "o";
        case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC: return "u";
        case 0x00FD: case 0x00FF: return "y";
        case 0x00DF: return "ss";
        case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: case 0x00C4: case 0x00C5: return "A";
        case 0x00C7: return "C";
        case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB: return "E";
        case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: return "I";
        case 0x00D1: return "N";
        case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: case 0x00D6: case 0x00D8: return "O";
        case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC: return "U";
    }
    if (cp >= 0x1F000 && cp <= 0x1FAFF) return "";          // emoji
    if (cp >= 0x2600 && cp <= 0x27BF) return "";            // symbols, dingbats
    if (cp >= 0x2500 && cp <= 0x257F) return cp == 0x2502 ? "|" : "-";   // box drawing
    return "?";
}

// A JSON string (starting after its opening quote) decoded and turned to
// ASCII into out; returns where it ended (after the closing quote)
static const char *json_string(const char *p, const char *end, char *out, int *out_n, int out_max) {
    int n = 0;
    while (p < end && *p != '"') {
        uint32_t cp;
        if (*p == '\\' && p + 1 < end) {
            p++;
            char e = *p++;
            switch (e) {
                case 'n': cp = '\n'; break;
                case 't': cp = '\t'; break;
                case 'r': cp = '\r'; break;
                case 'b': case 'f': cp = ' '; break;
                case 'u': {
                    cp = 0;
                    for (int i = 0; i < 4 && p < end; i++, p++) {
                        char c = *p;
                        cp = cp * 16 + (uint32_t)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
                    }
                    if (cp >= 0xD800 && cp < 0xDC00 && p + 6 <= end && p[0] == '\\' && p[1] == 'u') {
                        uint32_t lo = 0;
                        for (int i = 2; i < 6; i++) {
                            char c = p[i];
                            lo = lo * 16 + (uint32_t)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
                        }
                        if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6; }
                    }
                    break;
                }
                default: cp = (uint8_t)e; break;   // \" \\ \/
            }
        } else {
            uint8_t c = (uint8_t)*p++;
            if (c < 0x80) cp = c;
            else {
                int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
                cp = more == 3 ? c & 7 : more == 2 ? c & 15 : c & 31;
                for (int i = 0; i < more && p < end && ((uint8_t)*p & 0xC0) == 0x80; i++) cp = (cp << 6) | ((uint8_t)*p++ & 63);
                if (!more) cp = '?';
            }
        }
        if (cp == '\r') continue;
        if (cp == '\t') { for (int i = 0; i < 4 && n < out_max; i++) out[n++] = ' '; continue; }
        if (cp == '\n' || (cp >= 32 && cp < 127)) { if (n < out_max) out[n++] = (char)cp; continue; }
        for (const char *a = ascii_for(cp); *a && n < out_max; a++) out[n++] = *a;
    }
    *out_n = n;
    return p < end ? p + 1 : p;
}

// The value of "key": a string, after the given place; NULL if it isn't one
static const char *find_string(const char *p, const char *end, const char *key) {
    char k[40];
    snprintf(k, sizeof k, "\"%s\"", key);
    size_t kl = strlen(k);
    for (; p + kl <= end; p++) {
        if (memcmp(p, k, kl)) continue;
        const char *q = p + kl;
        while (q < end && (*q == ' ' || *q == ':')) q++;
        if (q < end && *q == '"') return q + 1;
        return NULL;
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// The request
// ---------------------------------------------------------------------------

static char AI_PSRAM body[BODY_MAX + 16];
static int body_n;

static void put(const char *s) {
    size_t n = strlen(s);
    if (body_n + (int)n < BODY_MAX) { memcpy(body + body_n, s, n); body_n += (int)n; }
}

static int esc_len(const char *s, uint32_t n) {
    int k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        k += c == '"' || c == '\\' || c == '\n' || c == '\t' ? 2 : c < 32 ? 6 : 1;
    }
    return k;
}

static void put_esc(const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n && body_n < BODY_MAX - 8; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == '"' || c == '\\') { body[body_n++] = '\\'; body[body_n++] = (char)c; }
        else if (c == '\n') { body[body_n++] = '\\'; body[body_n++] = 'n'; }
        else if (c == '\t') { body[body_n++] = '\\'; body[body_n++] = 't'; }
        else if (c < 32) body_n += snprintf(body + body_n, 7, "\\u%04x", c);
        else if (c >= 127) body[body_n++] = '?';
        else body[body_n++] = (char)c;
    }
}

// The request for the conversation up to message 'upto' (the question just
// asked): the newest messages that fit
static void build_body(int upto) {
    char head[200];
    body_n = 0;
    put("{\"model\":\"");
    put_esc(cfg_model, strlen(cfg_model));
    snprintf(head, sizeof head, "\",\"stream\":true,\"max_completion_tokens\":%d,", cfg_max_tokens);
    put(head);
    if (cfg_options[0]) { put(cfg_options); put(","); }
    put("\"messages\":[{\"role\":\"system\",\"content\":\"");
    put_esc(cfg_system, strlen(cfg_system));
    put("\"}");
    int room = BODY_MAX - body_n - 64;
    // From the newest back, as many as fit
    int first = upto + 1;
    for (int m = upto; m >= 0; m--) {
        if (msgs[m].role == R_NOTE || msgs[m].failed) continue;
        const char *p; uint32_t n;
        visible(m, &p, &n);
        if (!n) continue;
        int need = esc_len(p, n) + 40;
        if (need > room) {
            if (m == upto) first = m;      // the question alone: it's cut to fit
            break;
        }
        room -= need;
        first = m;
    }
    for (int m = first; m <= upto; m++) {
        if (msgs[m].role == R_NOTE || msgs[m].failed) continue;
        const char *p; uint32_t n;
        visible(m, &p, &n);
        if (!n) continue;
        put(msgs[m].role == R_USER ? ",{\"role\":\"user\",\"content\":\"" : ",{\"role\":\"assistant\",\"content\":\"");
        if (body_n + esc_len(p, n) > BODY_MAX - 80) n = (uint32_t)(BODY_MAX - 80 - body_n) / 2;  // (only the question can be this long)
        put_esc(p, n);
        put("\"}");
    }
    put("]}");
}

// The request for one question on its own (at the prompt)
static void build_single(const char *q, uint32_t n) {
    char head[200];
    body_n = 0;
    put("{\"model\":\"");
    put_esc(cfg_model, strlen(cfg_model));
    snprintf(head, sizeof head, "\",\"stream\":true,\"max_completion_tokens\":%d,", cfg_max_tokens);
    put(head);
    if (cfg_options[0]) { put(cfg_options); put(","); }
    put("\"messages\":[{\"role\":\"system\",\"content\":\"");
    put_esc(cfg_system, strlen(cfg_system));
    put("\"},{\"role\":\"user\",\"content\":\"");
    if ((int)n > (BODY_MAX - body_n - 80) / 2) n = (uint32_t)(BODY_MAX - body_n - 80) / 2;
    put_esc(q, n);
    put("\"}]}");
}

// ---------------------------------------------------------------------------
// The answer, as it streams in (server-sent events)
// ---------------------------------------------------------------------------

enum { NET_IDLE, NET_WAIT, NET_STREAM, NET_ERRBODY };
static int net = NET_IDLE;
enum { OWN_WINDOW = 1, OWN_PROMPT };
static int net_owner;           // who asked: the window or 'ai' at the prompt (one at a time)
static uint64_t net_t0;
static AI_PSRAM char line[8192];
static int line_n;
static AI_PSRAM char errbody[2048];
static int err_n, http_status;
static bool got_done, cut_short;
static void (*on_text)(const char *s, int n);   // where the answer goes
static void (*on_end)(const char *error);       // NULL: it came

static void sse_line(void) {
    line[line_n] = '\0';
    const char *p = line, *end = line + line_n;
    if (line_n < 6 || strncmp(p, "data:", 5)) return;
    p += 5;
    while (p < end && *p == ' ') p++;
    if (!strncmp(p, "[DONE]", 6)) { got_done = true; return; }
    const char *d = strstr(p, "\"delta\"");
    if (d) {
        const char *s = find_string(d, end, "content");
        if (s) {
            static char AI_PSRAM out[4096];
            int n;
            json_string(s, end, out, &n, sizeof out);
            if (n) on_text(out, n);
        }
    }
    if (strstr(p, "\"finish_reason\":\"length\"")) cut_short = true;
    const char *e = strstr(p, "\"error\"");
    if (e) {
        const char *s = find_string(e, end, "message");
        if (s) {
            static char AI_PSRAM out[300];
            int n;
            json_string(s, end, out, &n, sizeof out - 1);
            out[n] = '\0';
            got_done = true;
            on_end(out);
            net = NET_IDLE;
        }
    }
}

static void stop_net(void) {
    api->web_close();
    net = NET_IDLE;
}

// Why an error page says it failed
static void finish_error(void) {
    static char AI_PSRAM why[400];
    errbody[err_n] = '\0';
    const char *m = find_string(errbody, errbody + err_n, "message");
    char msg[300] = "";
    if (m) { int n; json_string(m, errbody + err_n, msg, &n, sizeof msg - 1); msg[n] = '\0'; }
    if (http_status == 401)
        snprintf(why, sizeof why, "Groq didn't accept the API key (401). Store it again with 'ai key set'.");
    else if (http_status == 429)
        snprintf(why, sizeof why, "Too many requests for the free plan (429): %s", msg[0] ? msg : "wait a little and try again.");
    else
        snprintf(why, sizeof why, "Groq said %d%s%s", http_status, msg[0] ? ": " : "", msg);
    stop_net();
    on_end(why);
}

static void net_step(void) {
    static shred_web_status_t AI_PSRAM st;          // (static: core 0's stack is only 4 KB)
    int s = api->web_poll(&st);
    if (net == NET_WAIT) {
        if (s == SHRED_WEB_ERROR || s == SHRED_WEB_CERT || s == SHRED_WEB_IDLE) {
            static char AI_PSRAM why[260];
            snprintf(why, sizeof why, "%s", st.error[0] ? st.error : "the request didn't go");
            stop_net();
            on_end(why);
            return;
        }
        if (s < SHRED_WEB_BODY) return;
        http_status = st.status;
        net = st.status == 200 ? NET_STREAM : NET_ERRBODY;
        line_n = err_n = 0;
    }
    static char AI_PSRAM buf[2048];
    for (int rounds = 0; rounds < 8 && net != NET_IDLE; rounds++) {
        int n = api->web_read(buf, sizeof buf);
        if (n == 0) return;
        if (n < 0) {
            if (net == NET_ERRBODY) { finish_error(); return; }
            if (line_n) sse_line();
            stop_net();
            if (!got_done) on_end("the answer stopped part way (the connection closed)");
            else on_end(NULL);
            return;
        }
        if (net == NET_ERRBODY) {
            int k = n < (int)sizeof errbody - 1 - err_n ? n : (int)sizeof errbody - 1 - err_n;
            memcpy(errbody + err_n, buf, k);
            err_n += k;
            continue;
        }
        for (int i = 0; i < n && net == NET_STREAM; i++) {
            char c = buf[i];
            if (c == '\n') { sse_line(); line_n = 0; }
            else if (c != '\r' && line_n < (int)sizeof line - 1) line[line_n++] = c;
        }
    }
}

// Checks the key and starts; false (and why) if it can't. upto: the window's
// question (its message), or -1 with the question itself (the prompt)
static bool start_request(int upto, const char *q, uint32_t qn, int owner, const char **why) {
    if (net != NET_IDLE) {
        *why = net_owner == OWN_WINDOW ? "the AI window is answering a question: try again when it's done"
                                       : "'ai' at the prompt is answering a question: try again when it's done";
        return false;
    }
    if (webget_in_use()) { *why = "the web is busy (wget or a program is fetching something): try again in a moment"; return false; }
    int k = api->key_state(CRED);
    if (k == SHRED_APIKEY_NONE) {
        *why = "No Groq API key is stored yet. Get a free one at console.groq.com (API Keys), "
               "then type 'ai key set' at the console: it's kept encrypted in the EEPROM and never shown.";
        return false;
    }
    if (k == SHRED_APIKEY_LOCKED) {
        *why = "The Groq API key is locked. Sign in at the console, or type 'ai unlock' there, "
               "and ask again.";
        return false;
    }
    load_cfg();
    if (upto >= 0) build_body(upto); else build_single(q, qn);
    got_done = cut_short = false;
    line_n = err_n = 0;
    if (api->web_start_key(GROQ_URL, "POST", body, body_n, "application/json", 0, CRED) < 0) {
        static char AI_PSRAM e[260];
        static shred_web_status_t AI_PSRAM st;
        api->web_poll(&st);
        snprintf(e, sizeof e, "%s", st.error[0] ? st.error : "the request couldn't start");
        api->web_close();
        *why = e;
        return false;
    }
    net = NET_WAIT;
    net_owner = owner;
    net_t0 = api->time_us();
    return true;
}

// ---------------------------------------------------------------------------
// At the prompt: ai QUESTION
// ---------------------------------------------------------------------------

static int col;
static AI_PSRAM char word[100];
static int word_n;
static bool c_done;
static const char *c_error;

static void c_flush_word(void) {
    if (!word_n) return;
    if (col + word_n > 79 && col) { putchar('\n'); col = 0; }
    for (int i = 0; i < word_n; i++) putchar(word[i]);
    col += word_n;
    word_n = 0;
}

static void c_text(const char *s, int n) {
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\n') { c_flush_word(); putchar('\n'); col = 0; }
        else if (c == ' ') {
            c_flush_word();
            if (col && col < 79) { putchar(' '); col++; }
        } else {
            if (word_n == (int)sizeof word) c_flush_word();
            word[word_n++] = c;
        }
    }
}

static void c_end(const char *error) { c_done = true; c_error = error; }

static void (*prompt_idle)(void);

static void console_ask(const char *q) {
    const char *why;
    col = word_n = 0;
    c_done = false;
    c_error = NULL;
    on_text = c_text;
    on_end = c_end;
    if (!start_request(-1, q, (uint32_t)strlen(q), OWN_PROMPT, &why)) { printf("ai: %s\n", why); return; }
    printf("(asking %s; any key stops)\n", cfg_model);
    while (!c_done) {
        net_step();
        if (c_done) break;
        if (console_key_pressed()) { stop_net(); c_flush_word(); printf("\n(stopped)\n"); return; }
        if (prompt_idle) prompt_idle();
    }
    c_flush_word();
    if (col) putchar('\n');
    if (c_error) { printf("ai: %s\n", c_error); return; }
    if (cut_short) printf("(cut short: the answer reached max_tokens in \\CONFIG\\AI.CFG)\n");
}

// ---------------------------------------------------------------------------
// The window: layout of the conversation
// ---------------------------------------------------------------------------

enum { F_TEXT, F_BOLD, F_MONO, F_N };
typedef struct {
    const char *s;
    uint16_t len;
    int16_t  x;
    int32_t  y;
    uint8_t  font, color;
    uint8_t  kind;              // K_TEXT, K_CODEBG (a code line's background), K_RULE
} run_t;
enum { K_TEXT, K_CODEBG, K_RULE };

static int win;                 // (the table's calls take a window number; shredx's ignore it)
static gui_win_t *aw;
static int cw, chh;             // the inside
static int font_id[F_N], font_h[F_N];
static uint8_t cwid[F_N][96];
static int lh;                  // a line
static run_t *runs;
static int nruns;

// The code blocks (``` ... ```), for "Copy this code block"
typedef struct { uint16_t msg; uint32_t start, len; int32_t y0, y1; } block_t;
#define BLOCK_MAX 256
static AI_PSRAM block_t blocks[BLOCK_MAX];
static int nblocks;

// Text picked with the mouse: offsets into text (anchor, and where it's dragged to)
static int32_t sel_a = -1, sel_b = -1;
static bool selecting;
static bool has_sel(void) { return sel_a >= 0 && sel_b >= 0 && sel_a != sel_b; }
static int32_t total_h, scroll_y;
static int text_right;          // where lines wrap
static bool follow = true;      // keep the newest in view

#define C_BG        SHRED_RGB(255, 255, 255)
#define C_USERBG    SHRED_RGB(219, 237, 255)
#define C_NOTEBG    SHRED_RGB(255, 246, 200)
#define C_CODEBG    SHRED_RGB(237, 237, 237)
#define C_TEXT      SHRED_RGB(0, 0, 0)
#define C_CODE      SHRED_RGB(0, 73, 0)
#define C_NOTE      SHRED_RGB(146, 73, 0)

static int cwidth(int f, char c) {
    uint8_t u = (uint8_t)c;
    return cwid[f][u >= 32 && u < 127 ? u - 32 : '?' - 32];
}

static int twidth(int f, const char *s, int n) {
    int w = 0;
    for (int i = 0; i < n; i++) w += cwidth(f, s[i]);
    return w;
}

static void emit(const char *s, int n, int x, int32_t y, int f, uint8_t color, int kind) {
    // Joined to the run before it when it carries straight on
    if (nruns && kind == K_TEXT) {
        run_t *r = &runs[nruns - 1];
        if (r->kind == K_TEXT && r->y == y && r->font == f && r->color == color && r->s + r->len == s && r->len + n < 60000) {
            r->len = (uint16_t)(r->len + n);
            return;
        }
    }
    if (nruns >= RUN_MAX) return;
    run_t *r = &runs[nruns++];
    r->s = s;
    r->len = (uint16_t)n;
    r->x = (int16_t)x;
    r->y = y;
    r->font = (uint8_t)f;
    r->color = color;
    r->kind = (uint8_t)kind;
}

// One line of text (not code), word-wrapped between left and text_right,
// later lines starting at hang; ** and ` change the font
static int32_t lay_line(const char *s, int n, int left, int hang, int32_t y, int base_font, uint8_t color) {
    int x = left;
    bool bold = base_font == F_BOLD, mono = false;
    int i = 0;
    while (i < n) {
        if (!mono && i + 1 < n && s[i] == '*' && s[i + 1] == '*') { bold = !bold; i += 2; continue; }
        if (s[i] == '`') { mono = !mono; i++; continue; }
        // A piece: spaces, then letters, up to a space or a marker
        int a = i;
        while (i < n && s[i] == ' ') i++;
        while (i < n && s[i] != ' ' && s[i] != '`' && !(!mono && i + 1 < n && s[i] == '*' && s[i + 1] == '*')) i++;
        int f = mono ? F_MONO : bold ? F_BOLD : F_TEXT;
        uint8_t col = mono ? C_CODE : color;
        const char *p = s + a;
        int len = i - a;
        if (x == left || x == hang) while (len && *p == ' ') { p++; len--; }
        int w = twidth(f, p, len);
        if (x + w > text_right && x > hang && x > left) {
            y += lh;
            x = hang;
            while (len && *p == ' ') { p++; len--; }
            w = twidth(f, p, len);
        }
        // Wider than a whole line: cut it where it fills one
        while (len && x + w > text_right) {
            int k = 0, ww = 0;
            while (k < len && x + ww + cwidth(f, p[k]) <= text_right) ww += cwidth(f, p[k++]);
            if (!k) k = 1;
            emit(p, k, x, y, f, col, K_TEXT);
            p += k;
            len -= k;
            y += lh;
            x = hang;
            w = twidth(f, p, len);
        }
        if (len) { emit(p, len, x, y, f, col, K_TEXT); x += w; }
    }
    return y + lh;
}

// A code line: mono, cut wherever it fills a line, on a grey band
static int32_t lay_code(const char *s, int n, int left, int32_t y) {
    if (!n) { emit(s, 0, left, y, F_MONO, C_CODE, K_CODEBG); return y + lh; }
    while (n > 0) {
        int k = 0, w = 0;
        while (k < n && left + 4 + w + cwidth(F_MONO, s[k]) <= text_right) w += cwidth(F_MONO, s[k++]);
        if (!k) k = 1;
        emit(s, 0, left, y, F_MONO, C_CODE, K_CODEBG);
        emit(s, k, left + 4, y, F_MONO, C_CODE, K_TEXT);
        s += k;
        n -= k;
        y += lh;
    }
    return y;
}

static bool starts(const char *s, int n, const char *w) {
    int k = (int)strlen(w);
    return n >= k && !strncmp(s, w, k);
}

static void lay_msg(int m, int32_t y) {
    msg_t *g = &msgs[m];
    g->y0 = y;
    y += 4;
    int left = M + HANG;
    // The header
    if (g->role == R_USER) emit("You", 3, M, y, F_BOLD, SHRED_C_ACCENT, K_TEXT);
    else if (g->role == R_AI) emit("AI", 2, M, y, F_BOLD, SHRED_RGB(109, 0, 146), K_TEXT);
    else emit("Note", 4, M, y, F_BOLD, C_NOTE, K_TEXT);
    y += lh;
    const char *p;
    uint32_t n;
    visible(m, &p, &n);
    uint8_t color = g->role == R_NOTE ? C_NOTE : C_TEXT;
    bool code = false;
    const char *end = p + n;
    block_t *blk = NULL;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        int ln = (int)(e - p);
        // The leading spaces, for lists and code
        int sp = 0;
        while (sp < ln && p[sp] == ' ') sp++;
        if (g->role != R_USER && starts(p + sp, ln - sp, "```")) {
            code = !code;
            if (code && nblocks < BLOCK_MAX) {                  // a block starts on the next line
                blk = &blocks[nblocks++];
                blk->msg = (uint16_t)m;
                blk->start = (uint32_t)((e < end ? e + 1 : end) - text);
                blk->len = 0;
                blk->y0 = blk->y1 = y;
            } else if (!code && blk) {
                blk->len = (uint32_t)(p - text) - blk->start;
                blk->y1 = y;
                blk = NULL;
            }
            if (!code) y += 2;
        } else if (code) {
            y = lay_code(p, ln, left, y);
        } else if (g->role == R_USER) {
            y = lay_line(p, ln, left, left, y, F_TEXT, color);
        } else if (sp == ln) {
            y += lh / 2;                                    // a blank line
        } else if (p[sp] == '#') {
            int k = sp;
            while (k < ln && p[k] == '#') k++;
            while (k < ln && p[k] == ' ') k++;
            y += 2;
            y = lay_line(p + k, ln - k, left, left, y, F_BOLD, color);
        } else if (ln - sp >= 3 && (starts(p + sp, ln - sp, "---") || starts(p + sp, ln - sp, "***") || starts(p + sp, ln - sp, "___")) &&
                   strspn(p + sp, "-*_ ") >= (size_t)(ln - sp)) {
            emit(p, 0, left, y + lh / 2, F_TEXT, SHRED_C_TEXT_DIM, K_RULE);
            y += lh;
        } else if (ln - sp >= 2 && (p[sp] == '-' || p[sp] == '*' || p[sp] == '+') && p[sp + 1] == ' ') {
            int ind = left + (sp / 2) * 14;
            emit("-", 1, ind, y, F_TEXT, color, K_TEXT);
            y = lay_line(p + sp + 2, ln - sp - 2, ind + 12, ind + 12, y, F_TEXT, color);
        } else if (p[sp] >= '0' && p[sp] <= '9') {
            int k = sp;
            while (k < ln && p[k] >= '0' && p[k] <= '9') k++;
            if (k + 1 < ln && (p[k] == '.' || p[k] == ')') && p[k + 1] == ' ') {
                int ind = left + (sp / 2) * 14;
                emit(p + sp, k + 1 - sp, ind, y, F_TEXT, color, K_TEXT);
                int nw = twidth(F_TEXT, p + sp, k + 1 - sp) + 4;
                if (nw < 18) nw = 18;
                y = lay_line(p + k + 2, ln - k - 2, ind + nw, ind + nw, y, F_TEXT, color);
            } else y = lay_line(p + sp, ln - sp, left, left, y, F_TEXT, color);
        } else if (p[sp] == '|') {
            y = lay_code(p + sp, ln - sp, left, y);          // a table, as it is
        } else if (p[sp] == '>') {
            int k = sp + 1;
            if (k < ln && p[k] == ' ') k++;
            emit(p, 0, left, y, F_TEXT, SHRED_C_TEXT_DIM, K_CODEBG);
            y = lay_line(p + k, ln - k, left + 10, left + 10, y, F_TEXT, SHRED_C_TEXT_DIM);
        } else {
            y = lay_line(p + sp, ln - sp, left, left, y, F_TEXT, color);
        }
        p = e < end ? e + 1 : end;
    }
    if (blk) { blk->len = (uint32_t)(end - text) - blk->start; blk->y1 = y; }    // (not closed: to the end)
    if (g->role == R_AI && n == 0) y += lh;                 // room for the dots
    g->y1 = y + 4;
}

static void relayout_from(int m) {
    // Throws away the runs of message m and later, and lays them out again
    if (moved) { moved = false; m = 0; sel_a = sel_b = -1; selecting = false; }
    if (m <= 0) { nruns = 0; m = 0; nblocks = 0; }
    else {
        while (nblocks && blocks[nblocks - 1].msg >= m) nblocks--;
        int32_t y0 = msgs[m].y0;
        while (nruns && runs[nruns - 1].y >= y0) nruns--;
    }
    int32_t y = m ? msgs[m - 1].y1 + 4 : 4;
    for (int i = m; i < nmsg; i++) {
        lay_msg(i, y);
        y = msgs[i].y1 + 4;
    }
    total_h = y + 4;
}

// ---------------------------------------------------------------------------
// The window: the box you type in, and the buttons
// ---------------------------------------------------------------------------

static AI_PSRAM char in[IN_MAX + 1];
static int in_n, in_cur, in_top;
static AI_PSRAM int in_line[IN_MAX / 4 + 2];             // where each line of the box starts
static int in_lines;
static AI_PSRAM char last_q[IN_MAX + 1];
static bool focus_in = true;

enum { B_SEND, B_NEW, B_COPY, B_SET, B_COUNT };
static int hot_btn = -1, down_btn = -1;
static bool drag_sb;
static int drag_dy;
static AI_PSRAM char status[160];
static int status_kind;         // 0 plain, 1 busy, 2 error

static int bar_y(void) { return chh - BAR_H; }
static int box_lines(void) { return in_lines < 1 ? 1 : in_lines > IN_LINES ? IN_LINES : in_lines; }
static int box_h(void) { return box_lines() * font_h[F_TEXT] + 10; }
static int box_y(void) { return bar_y() - box_h() - 2; }
static int view_h(void) { return box_y() - M; }
static int box_text_w(void) { return cw - 2 * M - 12; }

static void lay_input(void) {
    int w = box_text_w();
    in_lines = 0;
    int i = 0;
    in_line[in_lines++] = 0;
    int x = 0, last_space = -1;
    for (; i < in_n; i++) {
        char c = in[i];
        if (c == '\n') {
            if (in_lines < (int)(sizeof in_line / sizeof in_line[0]) - 1) in_line[in_lines++] = i + 1;
            x = 0; last_space = -1;
            continue;
        }
        int cwd = cwidth(F_TEXT, c);
        if (x + cwd > w && x > 0) {
            int at = last_space > in_line[in_lines - 1] ? last_space + 1 : i;
            if (in_lines < (int)(sizeof in_line / sizeof in_line[0]) - 1) in_line[in_lines++] = at;
            x = twidth(F_TEXT, in + at, i - at);
            last_space = -1;
        }
        if (c == ' ') last_space = i;
        x += cwd;
    }
    in_line[in_lines] = in_n + 1;
}

static int cur_line(void) {
    int l = 0;
    while (l + 1 < in_lines && in_line[l + 1] <= in_cur) l++;
    return l;
}

static int line_end(int l) {
    int e = l + 1 < in_lines ? in_line[l + 1] : in_n;
    if (e > in_line[l] && e <= in_n && l + 1 < in_lines && in[e - 1] == '\n') e--;
    return e;
}

static void keep_cursor_in_view(void) {
    int l = cur_line();
    if (l < in_top) in_top = l;
    if (l >= in_top + box_lines()) in_top = l - box_lines() + 1;
    if (in_top > in_lines - box_lines()) in_top = in_lines - box_lines();
    if (in_top < 0) in_top = 0;
}

static void btn_rect(int b, int *x, int *y, int *w, int *h) {
    static const int bx[B_COUNT] = { M, M + 76, M + 162, M + 260 };
    static const int bw[B_COUNT] = { 70, 80, 92, 70 };
    *x = bx[b];
    *y = bar_y() + 5;
    *w = bw[b];
    *h = 26;
}

static void say(int kind, const char *fmt, const char *arg) {
    snprintf(status, sizeof status, fmt, arg ? arg : "");
    status_kind = kind;
}

// ---------------------------------------------------------------------------
// The window: drawing
// ---------------------------------------------------------------------------

static void draw_runs(int top, int bottom) {
    static char AI_PSRAM tmp[1024];
    int32_t y0 = scroll_y - lh, y1 = scroll_y + (bottom - top);
    // The message backgrounds
    for (int m = 0; m < nmsg; m++) {
        if (msgs[m].y1 < scroll_y || msgs[m].y0 > y1) continue;
        if (msgs[m].role == R_AI) continue;
        int a = top + (int)(msgs[m].y0 - scroll_y), b = top + (int)(msgs[m].y1 - scroll_y);
        if (a < top) a = top;
        if (b > bottom) b = bottom;
        if (b > a) api->draw_fill(win, M / 2, a, text_right + M - M / 2, b - a, msgs[m].role == R_USER ? C_USERBG : C_NOTEBG);
    }
    for (int i = 0; i < nruns; i++) {
        run_t *r = &runs[i];
        if (r->y < y0 || r->y > y1) continue;
        int y = top + (int)(r->y - scroll_y);
        if (r->kind == K_CODEBG) {
            int a = y, b = y + lh;
            if (a < top) a = top;
            if (b > bottom) b = bottom;
            if (b > a) api->draw_fill(win, r->x, a, text_right + 2 - r->x, b - a, r->color == SHRED_C_TEXT_DIM ? C_USERBG : C_CODEBG);
            if (r->color == SHRED_C_TEXT_DIM && b > a) api->draw_fill(win, r->x, a, 3, b - a, SHRED_C_SELECT);
            continue;
        }
        if (r->kind == K_RULE) {
            if (y >= top && y < bottom) api->draw_line(win, r->x, y, text_right, y, SHRED_C_SELECT);
            continue;
        }
        if (y < top - lh || y + lh > bottom + lh) continue;
        if (y < top || y + font_h[r->font] > bottom) continue;   // (no half lines at the edges)
        if (has_sel() && r->s >= text && r->s < text + TEXT_MAX) {
            int32_t lo = sel_a < sel_b ? sel_a : sel_b, hi = sel_a < sel_b ? sel_b : sel_a;
            int32_t o = (int32_t)(r->s - text), a = lo > o ? lo : o, b = hi < o + r->len ? hi : o + r->len;
            if (a < b) {
                int hx = r->x + twidth(r->font, r->s, a - o), hw = twidth(r->font, r->s + (a - o), b - a);
                api->draw_fill(win, hx, y, hw, lh, SHRED_C_SELECT);
            }
        }
        int n = r->len < (int)sizeof tmp - 1 ? r->len : (int)sizeof tmp - 1;
        memcpy(tmp, r->s, n);
        tmp[n] = '\0';
        int dy = (lh - font_h[r->font]) / 2;
        api->draw_text(win, r->x, y + dy, font_id[r->font], tmp, r->color, 0);
    }
    // Dots while the answer hasn't started
    if (net != NET_IDLE && nmsg && msgs[nmsg - 1].role == R_AI) {
        const char *p; uint32_t n;
        visible(nmsg - 1, &p, &n);
        if (!n) {
            int y = top + (int)(msgs[nmsg - 1].y0 + 4 + lh - scroll_y);
            int k = (int)((api->time_us() / 300000) % 4);
            static const char *const dots[4] = { "", ".", "..", "..." };
            bool thinking = msgs[nmsg - 1].len > 0;    // (in <think>)
            snprintf(tmp, sizeof tmp, "%s%s", thinking ? "thinking" : "", dots[k]);
            if (y >= top && y + lh <= bottom) api->draw_text(win, M + HANG, y, font_id[F_TEXT], tmp[0] ? tmp : " ", SHRED_C_TEXT_DIM, 0);
        }
    }
}

static void sb_geom(int *ty, int *th) {
    int vh = view_h();
    if (total_h <= vh) { *ty = M; *th = vh; return; }
    *th = (int)((int64_t)vh * vh / total_h);
    if (*th < 20) *th = 20;
    *ty = M + (int)((int64_t)(vh - *th) * scroll_y / (total_h - vh));
}

static void clamp_scroll(void) {
    int32_t mx = total_h - view_h();
    if (mx < 0) mx = 0;
    if (scroll_y > mx) scroll_y = mx;
    if (scroll_y < 0) scroll_y = 0;
    follow = scroll_y >= mx;
}

static void redraw(void) {
    if (follow) { scroll_y = total_h; }
    clamp_scroll();
    api->draw_fill(win, 0, 0, cw, chh, C_BG);
    // The conversation
    int top = M, bottom = M + view_h();
    if (!nmsg) {
        const char *hello[] = {
            "Ask anything: type below and press Enter.",
            "Answers come from Groq (api.groq.com), with the model in AI.CFG.",
            "Shift+Enter starts a new line; Esc stops an answer.",
        };
        for (int i = 0; i < 3; i++) api->draw_text(win, M + HANG, top + 10 + i * lh, font_id[F_TEXT], hello[i], SHRED_C_TEXT_DIM, 0);
    }
    draw_runs(top, bottom);
    // The scroll bar
    int sx = cw - SB_W - 2;
    api->draw_fill(win, sx, top, SB_W, view_h(), SHRED_RGB(237, 237, 237));
    if (total_h > view_h()) {
        int ty, th;
        sb_geom(&ty, &th);
        api->draw_fill(win, sx + 2, ty, SB_W - 4, th, drag_sb ? SHRED_C_ACCENT : SHRED_C_SELECT);
    }
    // The box
    int by = box_y(), bh = box_h();
    api->draw_fill(win, 0, by - 2, cw, chh - by + 2, SHRED_C_FACE);
    api->draw_fill(win, M, by, cw - 2 * M, bh, C_BG);
    api->draw_frame(win, M, by, cw - 2 * M, bh, focus_in ? SHRED_C_ACCENT : SHRED_C_FRAME);
    static char AI_PSRAM tmp[IN_MAX + 1];
    int fh = font_h[F_TEXT];
    if (!in_n && !focus_in) api->draw_text(win, M + 6, by + 5, font_id[F_TEXT], "Ask something...", SHRED_C_TEXT_DIM, 0);
    for (int l = in_top; l < in_lines && l < in_top + box_lines(); l++) {
        int a = in_line[l], e = line_end(l);
        int n = e - a;
        memcpy(tmp, in + a, n);
        tmp[n] = '\0';
        if (n) api->draw_text(win, M + 6, by + 5 + (l - in_top) * fh, font_id[F_TEXT], tmp, C_TEXT, 0);
    }
    if (!in_n && focus_in) api->draw_text(win, M + 8, by + 5, font_id[F_TEXT], "Ask something...", SHRED_C_TEXT_DIM, 0);
    if (focus_in) {
        int l = cur_line();
        if (l >= in_top && l < in_top + box_lines()) {
            int x = M + 6 + twidth(F_TEXT, in + in_line[l], in_cur - in_line[l]);
            api->draw_fill(win, x, by + 4 + (l - in_top) * fh, 1, fh + 1, C_TEXT);
        }
    }
    if (in_lines > box_lines()) {   // a little bar for the box
        int th = bh * box_lines() / in_lines;
        int ty = by + (bh - th) * in_top / (in_lines - box_lines());
        api->draw_fill(win, cw - M - 4, ty, 3, th, SHRED_C_SELECT);
    }
    // The buttons and the status
    for (int b = 0; b < B_COUNT; b++) {
        int x, y, w, h;
        btn_rect(b, &x, &y, &w, &h);
        const char *label = b == B_SEND ? (net != NET_IDLE ? "Stop" : "Send") : b == B_NEW ? "New chat" : b == B_COPY ? "Copy answer" : "Settings";
        uint32_t look = (b == hot_btn ? SHRED_BTN_HOT : 0) | (b == down_btn && b == hot_btn ? SHRED_BTN_PRESSED : 0);
        if (b == B_SEND && net == NET_IDLE) look |= SHRED_BTN_PRIMARY;
        if (b == B_SEND && net == NET_IDLE && !in_n) look |= SHRED_BTN_DISABLED;
        api->draw_button(win, x, y, w, h, label, look);
    }
    {
        char s[200];
        if (net != NET_IDLE) {
            unsigned secs = (unsigned)((api->time_us() - net_t0) / 1000000);
            snprintf(s, sizeof s, "%s  %u s", net == NET_WAIT ? "Asking..." : "Answering...", secs);
        } else snprintf(s, sizeof s, "%s", status);
        int x, y, w, h;
        btn_rect(B_SET, &x, &y, &w, &h);
        int left = x + w + 10, room = cw - M - left;
        int tw = api->text_width(SHRED_FONT_UI, s);
        uint8_t col = status_kind == 2 ? SHRED_RGB(182, 0, 0) : SHRED_C_TEXT_DIM;
        if (room > 20) api->draw_text(win, tw < room ? cw - M - tw : left, bar_y() + 11, SHRED_FONT_UI, s, col, room);
    }
    api->win_update(win, 0, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// The window: asking
// ---------------------------------------------------------------------------

static uint64_t last_draw;
static void copy_sel(void);

static void w_text(const char *s, int n) {
    int m = nmsg - 1;
    append(s, (uint32_t)n);
    relayout_from(m);
}

static void note(const char *s) {
    int m = add_msg(R_NOTE);
    append(s, (uint32_t)strlen(s));
    relayout_from(m);
    follow = true;
}

static void w_end(const char *error) {
    int m = nmsg - 1;
    if (error) {
        if (m >= 0 && msgs[m].role == R_AI) {
            const char *p; uint32_t n;
            visible(m, &p, &n);
            if (!n) {               // nothing came: the empty answer goes
                text_len = msgs[m].start;
                nmsg--;
            } else msgs[m].failed = true;
        }
        note(error);
        say(2, "Didn't work: see the note", NULL);
    } else {
        if (cut_short) append("\n\n(cut short: it reached max_tokens in AI.CFG)", 46);
        relayout_from(m);
        say(0, "%s", cfg_model);
    }
    net = NET_IDLE;
}

static void send(void) {
    if (net != NET_IDLE || !in_n) return;
    // Trailing blank lines and spaces go
    while (in_n && (in[in_n - 1] == '\n' || in[in_n - 1] == ' ')) in_n--;
    if (!in_n) return;
    memcpy(last_q, in, in_n);
    last_q[in_n] = '\0';
    int m = add_msg(R_USER);
    append(in, (uint32_t)in_n);
    in_n = in_cur = in_top = 0;
    lay_input();
    on_text = w_text;
    on_end = w_end;
    const char *why;
    if (!start_request(m, NULL, 0, OWN_WINDOW, &why)) {
        relayout_from(m);
        msgs[m].failed = true;
        note(why);
        say(2, "Didn't work: see the note", NULL);
        return;
    }
    add_msg(R_AI);
    relayout_from(m);
    follow = true;
    say(0, "", NULL);
}

static void stop_answer(void) {
    if (net == NET_IDLE) return;
    stop_net();
    int m = nmsg - 1;
    if (m >= 0 && msgs[m].role == R_AI) {
        const char *p; uint32_t n;
        visible(m, &p, &n);
        if (!n) { text_len = msgs[m].start; nmsg--; relayout_from(nmsg ? nmsg - 1 : 0); }
        else { append("\n\n(stopped)", 11); relayout_from(m); }
    }
    say(0, "Stopped", NULL);
}

static void copy_msg(int m) {
    const char *p; uint32_t n;
    visible(m, &p, &n);
    api->clip_set(p, (int)n);
    say(0, "Copied (%s)", msgs[m].role == R_USER ? "your question" : msgs[m].role == R_AI ? "the answer" : "the note");
}

static void copy_answer(void) {
    for (int m = nmsg - 1; m >= 0; m--)
        if (msgs[m].role == R_AI) { copy_msg(m); return; }
    say(0, "No answer yet to copy", NULL);
}

static char *clip_out;          // text for the clipboard, with CR LF line ends (the window's)
#define CLIP_OUT_SIZE   (TEXT_MAX + 4096)

static void copy_all(void) {
    char *all = clip_out;
    const int all_size = (int)CLIP_OUT_SIZE;
    int n = 0;
    for (int m = 0; m < nmsg && n < all_size - 64; m++) {
        const char *p; uint32_t k;
        visible(m, &p, &k);
        n += snprintf(all + n, (size_t)(all_size - n), "%s:\r\n", msgs[m].role == R_USER ? "You" : msgs[m].role == R_AI ? "AI" : "Note");
        for (uint32_t i = 0; i < k && n < all_size - 8; i++) {
            if (p[i] == '\n') all[n++] = '\r';
            all[n++] = p[i];
        }
        n += snprintf(all + n, (size_t)(all_size - n), "\r\n\r\n");
    }
    api->clip_set(all, n);
    say(0, "Copied the whole conversation", NULL);
}

static void new_chat(void) {
    stop_answer();
    nmsg = 0;
    text_len = 0;
    sel_a = sel_b = -1;
    selecting = false;
    relayout_from(0);
    scroll_y = 0;
    follow = true;
    say(0, "%s", cfg_model);
}

// ---------------------------------------------------------------------------
// The window: keys and the mouse
// ---------------------------------------------------------------------------

static void insert(const char *s, int n) {
    if (in_n + n > IN_MAX) n = IN_MAX - in_n;
    if (n <= 0) return;
    memmove(in + in_cur + n, in + in_cur, in_n - in_cur);
    memcpy(in + in_cur, s, n);
    in_n += n;
    in_cur += n;
    lay_input();
    keep_cursor_in_view();
}

static void paste(void) {
    static char AI_PSRAM clip[IN_MAX + 1];
    int n = api->clip_get(clip, sizeof clip);
    int k = 0;
    for (int i = 0; i < n; i++) {                    // only what the box can show
        char c = clip[i];
        if (c == '\r') continue;
        if (c == '\t') c = ' ';
        if (c == '\n' || (c >= 32 && c < 127)) clip[k++] = c;
    }
    insert(clip, k);
}

static void move_line(int d) {
    int l = cur_line(), nl = l + d;
    if (nl < 0 || nl >= in_lines) return;
    int x = twidth(F_TEXT, in + in_line[l], in_cur - in_line[l]);
    int a = in_line[nl], e = line_end(nl), w = 0, i = a;
    while (i < e && w + cwidth(F_TEXT, in[i]) / 2 < x) w += cwidth(F_TEXT, in[i++]);
    in_cur = i;
}

static void scroll_by(int32_t d) {
    scroll_y += d;
    follow = false;
    clamp_scroll();
}

static void on_key(const shred_wevent_t *ev) {
    bool ctrl = ev->mods & SHRED_MOD_CTRL, shift = ev->mods & SHRED_MOD_SHIFT;
    switch (ev->key) {
        case SHRED_KEY_ENTER:
            if (shift) insert("\n", 1);
            else send();
            return;
        case SHRED_KEY_ESC:
            if (net != NET_IDLE) stop_answer();
            return;
        case SHRED_KEY_BACKSPACE:
            if (in_cur) { memmove(in + in_cur - 1, in + in_cur, in_n - in_cur); in_cur--; in_n--; lay_input(); keep_cursor_in_view(); }
            return;
        case 0x4C:      // Delete
            if (in_cur < in_n) { memmove(in + in_cur, in + in_cur + 1, in_n - in_cur - 1); in_n--; lay_input(); keep_cursor_in_view(); }
            return;
        case SHRED_KEY_LEFT: if (in_cur) in_cur--; keep_cursor_in_view(); return;
        case SHRED_KEY_RIGHT: if (in_cur < in_n) in_cur++; keep_cursor_in_view(); return;
        case 0x4A:      // Home
            if (ctrl) { scroll_y = 0; follow = false; clamp_scroll(); }
            else in_cur = in_line[cur_line()];
            return;
        case 0x4D:      // End
            if (ctrl) follow = true;
            else in_cur = line_end(cur_line());
            return;
        case SHRED_KEY_UP:
            if (!in_n && last_q[0]) { in_n = in_cur = (int)strlen(last_q); memcpy(in, last_q, in_n); lay_input(); keep_cursor_in_view(); }
            else if (cur_line() > 0) { move_line(-1); keep_cursor_in_view(); }
            else scroll_by(-lh * 3);
            return;
        case SHRED_KEY_DOWN:
            if (cur_line() + 1 < in_lines) { move_line(1); keep_cursor_in_view(); }
            else scroll_by(lh * 3);
            return;
        case 0x4B: scroll_by(-(view_h() - lh)); return;     // Page Up
        case 0x4E: scroll_by(view_h() - lh); return;        // Page Down
    }
    if (ctrl) {
        if (ev->key == SHRED_KEY_A + ('v' - 'a')) paste();
        else if (ev->key == SHRED_KEY_A + ('c' - 'a')) { if (has_sel()) copy_sel(); else copy_answer(); }
        else if (ev->key == SHRED_KEY_A + ('n' - 'a')) new_chat();
        else if (ev->key == SHRED_KEY_A + ('u' - 'a')) { in_n = in_cur = in_top = 0; lay_input(); }
        return;
    }
    if (ev->ch >= 32 && ev->ch < 127) { char c = ev->ch; insert(&c, 1); }
}

static int btn_at(int x, int y) {
    for (int b = 0; b < B_COUNT; b++) {
        int bx, by, bw, bh;
        btn_rect(b, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh) return b;
    }
    return -1;
}

static void press(int b) {
    if (b == B_SEND) { if (net != NET_IDLE) stop_answer(); else send(); }
    else if (b == B_NEW) new_chat();
    else if (b == B_COPY) copy_answer();
    else if (b == B_SET) {
        load_cfg();             // (writes a first one if there isn't one)
        gui_notepad_open(AI_CFG_PATH);
        say(0, "AI.CFG: changes count from the next question", NULL);
    }
}

// The place in the text under (x, y) inside the window: an offset, or -1
static int32_t hit(int x, int y) {
    int32_t cy = y - M + scroll_y;
    int last = -1;
    for (int i = 0; i < nruns; i++) {
        run_t *q = &runs[i];
        if (q->kind != K_TEXT || q->s < text || q->s >= text + TEXT_MAX || !q->len) continue;
        if (q->y > cy) break;
        last = i;
    }
    if (last < 0) {                                   // above everything: the start
        for (int i = 0; i < nruns; i++)
            if (runs[i].kind == K_TEXT && runs[i].s >= text && runs[i].s < text + TEXT_MAX) return (int32_t)(runs[i].s - text);
        return -1;
    }
    run_t *q = &runs[last];
    if (cy >= q->y + lh) return (int32_t)(q->s - text) + q->len;   // in a gap below a line: that line's end
    int first = last;                                 // the runs of this line
    while (first > 0 && runs[first - 1].y == q->y) first--;
    for (int i = first; i <= last; i++) {
        run_t *t = &runs[i];
        if (t->kind != K_TEXT || t->s < text || t->s >= text + TEXT_MAX || !t->len) continue;
        if (x < t->x) return (int32_t)(t->s - text);
        int w = 0;
        for (int k = 0; k < t->len; k++) {
            int cw1 = cwidth(t->font, t->s[k]);
            if (x < t->x + w + cw1 / 2) return (int32_t)(t->s - text) + k;
            w += cw1;
        }
        if (i == last) return (int32_t)(t->s - text) + t->len;
    }
    return (int32_t)(q->s - text) + q->len;
}

static void clip_lines(const char *p, uint32_t n, const char *what);

static bool in_block(int32_t o) {
    for (int b = 0; b < nblocks; b++)
        if (o >= (int32_t)blocks[b].start && o < (int32_t)(blocks[b].start + blocks[b].len)) return true;
    return false;
}

// The highlighted text as it reads: a blank line between messages, and
// without the ** and ``` marks around (not inside) code
static char *scratch;           // copy_sel() and copy_code() put the text together here (the window's)
#define SCRATCH_SIZE    TEXT_MAX

static void copy_sel(void) {
    char *out = scratch;
    const uint32_t out_size = SCRATCH_SIZE;
    int32_t lo = sel_a < sel_b ? sel_a : sel_b, hi = sel_a < sel_b ? sel_b : sel_a;
    uint32_t k = 0;
    bool any = false;
    for (int m = 0; m < nmsg; m++) {
        int32_t a = (int32_t)msgs[m].start, e = a + (int32_t)msgs[m].len;
        if (e <= lo || a >= hi) continue;
        if (a < lo) a = lo;
        if (e > hi) e = hi;
        if (any && k + 2 < out_size) { out[k++] = '\n'; out[k++] = '\n'; }
        any = true;
        for (int32_t i = a; i < e && k + 1 < out_size; ) {
            bool code = in_block(i);
            if (!code && (i == (int32_t)msgs[m].start || text[i - 1] == '\n')) {
                int32_t j = i;
                while (j < e && text[j] == ' ') j++;
                if (j + 3 <= e && !strncmp(text + j, "```", 3)) {         // a fence line goes
                    while (i < e && text[i] != '\n') i++;
                    if (i < e) i++;
                    continue;
                }
            }
            if (!code && i + 1 < e && text[i] == '*' && text[i + 1] == '*') { i += 2; continue; }
            out[k++] = text[i++];
        }
    }
    while (k && out[k - 1] == '\n') k--;
    clip_lines(out, k, "the highlighted text");
}

static int menu_msg = -1, menu_block = -1;
enum { A_SEL, A_BLOCK, A_CODE, A_MSG, A_ALL };
static const char *menu_items[5];
static int menu_act[5], menu_n;

static void menu_add(const char *label, int act) { menu_items[menu_n] = label; menu_act[menu_n++] = act; }

// Text copied for Notepad: CR LF line ends
static void clip_lines(const char *p, uint32_t n, const char *what) {
    char *out = clip_out;
    int k = 0;
    for (uint32_t i = 0; i < n && k < (int)CLIP_OUT_SIZE - 2; i++) {
        if (p[i] == '\n') out[k++] = '\r';
        out[k++] = p[i];
    }
    api->clip_set(out, k);
    say(0, "Copied %s", what);
}

static void copy_block(int b) {
    clip_lines(text + blocks[b].start, blocks[b].len, "the code block");
}

// All of a message's code blocks, one after another
static void copy_code(int m) {
    char *all = scratch;
    uint32_t k = 0;
    for (int b = 0; b < nblocks; b++) {
        if (blocks[b].msg != m) continue;
        uint32_t n = blocks[b].len;
        if (k + n + 2 > SCRATCH_SIZE) break;
        if (k && all[k - 1] != '\n') all[k++] = '\n';
        if (k) all[k++] = '\n';
        memcpy(all + k, text + blocks[b].start, n);
        k += n;
    }
    clip_lines(all, k, "the code");
}

static int blocks_in(int m) {
    int c = 0;
    for (int b = 0; b < nblocks; b++) if (blocks[b].msg == m) c++;
    return c;
}

static void on_mouse(const shred_wevent_t *ev) {
    int x = ev->x, y = ev->y;
    int sx = cw - SB_W - 2;
    if (ev->type == SHRED_WEV_WHEEL) {
        if (y >= box_y() && y < bar_y() && in_lines > box_lines()) {
            in_top -= ev->wheel;
            if (in_top > in_lines - box_lines()) in_top = in_lines - box_lines();
            if (in_top < 0) in_top = 0;
        } else scroll_by(-ev->wheel * lh * 3);
        return;
    }
    if (ev->type == SHRED_WEV_MOUSE_MOVE) {
        if (selecting) {
            if (y < M) scroll_by(-lh);                          // past the edge: it scrolls along
            else if (y >= box_y()) scroll_by(lh);
            int yy = y < M ? M : y >= box_y() ? box_y() - 1 : y;
            int32_t o = hit(x, yy);
            if (o >= 0) sel_b = o;
            return;
        }
        if (drag_sb) {
            int ty, th;
            sb_geom(&ty, &th);
            int vh = view_h();
            if (vh > th) { scroll_y = (int32_t)((int64_t)(y - drag_dy - M) * (total_h - vh) / (vh - th)); follow = false; clamp_scroll(); }
            return;
        }
        hot_btn = btn_at(x, y);
        return;
    }
    if (ev->type == SHRED_WEV_MOUSE_UP) {
        if (selecting) { selecting = false; if (!has_sel()) sel_a = sel_b = -1; return; }
        if (drag_sb) { drag_sb = false; return; }
        int b = btn_at(x, y);
        if (b >= 0 && b == down_btn) press(b);
        down_btn = -1;
        return;
    }
    // Down
    if (ev->button == SHRED_MOUSE_RIGHT && y < box_y()) {
        int32_t cy = y - M + scroll_y;
        menu_msg = menu_block = -1;
        menu_n = 0;
        for (int m = 0; m < nmsg; m++)
            if (cy >= msgs[m].y0 && cy < msgs[m].y1) menu_msg = m;
        for (int b = 0; b < nblocks; b++)
            if (cy >= blocks[b].y0 && cy < blocks[b].y1 + 2) menu_block = b;
        if (has_sel()) menu_add("Copy\tCtrl+C", A_SEL);
        if (menu_block >= 0) menu_add("Copy this code block", A_BLOCK);
        if (menu_msg >= 0 && blocks_in(menu_msg) > 1) menu_add("Copy all the code in this answer", A_CODE);
        if (menu_msg >= 0) menu_add("Copy this message", A_MSG);
        if (nmsg) menu_add("Copy the whole conversation", A_ALL);
        if (menu_n) api->win_menu(win, x, y, menu_items, menu_n);
        return;
    }
    if (x >= sx && y < box_y()) {
        int ty, th;
        sb_geom(&ty, &th);
        if (y >= ty && y < ty + th) { drag_sb = true; drag_dy = y - ty; }
        else scroll_by(y < ty ? -(view_h() - lh) : view_h() - lh);
        return;
    }
    int b = btn_at(x, y);
    if (b >= 0) { down_btn = b; hot_btn = b; return; }
    if (ev->button == SHRED_MOUSE_LEFT && y >= M && y < box_y() && x < sx) {     // the start of a highlight
        int32_t o = hit(x, y);
        sel_a = sel_b = o;
        selecting = o >= 0;
        return;
    }
    int by = box_y();
    if (y >= by && y < by + box_h()) {
        focus_in = true;
        int l = in_top + (y - by - 5) / font_h[F_TEXT];
        if (l < 0) l = 0;
        if (l >= in_lines) l = in_lines - 1;
        int a = in_line[l], e = line_end(l), w = 0, i = a;
        int tx = x - M - 6;
        while (i < e && w + cwidth(F_TEXT, in[i]) / 2 < tx) w += cwidth(F_TEXT, in[i++]);
        in_cur = i;
    }
}

static void on_menu(const shred_wevent_t *ev) {
    if (ev->item < 0 || ev->item >= menu_n) return;
    switch (menu_act[ev->item]) {
        case A_SEL:   if (has_sel()) copy_sel(); break;
        case A_BLOCK: if (menu_block >= 0 && menu_block < nblocks) copy_block(menu_block); break;
        case A_CODE:  if (menu_msg >= 0 && menu_msg < nmsg) copy_code(menu_msg); break;
        case A_MSG:   if (menu_msg >= 0 && menu_msg < nmsg) copy_msg(menu_msg); break;
        default:      copy_all(); break;
    }
    menu_msg = menu_block = -1;
}

static void resized(void) {
    if (aw) { cw = aw->client.w; chh = aw->client.h; }
    text_right = cw - SB_W - 2 - M;
    lay_input();
    keep_cursor_in_view();
    relayout_from(0);
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// shredx's side of the table: the window is aw (the 'win' numbers are ignored)
// ---------------------------------------------------------------------------

static void t_fill(int w_, int x, int y, int w, int h, uint8_t c) { (void)w_; if (aw) gfx_fill(&aw->client, x, y, w, h, c); }
static void t_frame(int w_, int x, int y, int w, int h, uint8_t c) { (void)w_; if (aw) gfx_frame(&aw->client, x, y, w, h, c); }
static void t_line(int w_, int x0, int y0, int x1, int y1, uint8_t c) { (void)w_; if (aw) gfx_line(&aw->client, x0, y0, x1, y1, c); }

static const gfx_font_t *t_font(int f) {
    static const gfx_font_t *const fonts[] = {
        &font_ui, &font_ui_bold, &font_term,
        &font_ui14, &font_ui14_bold, &font_mono14,
    };
    return f >= 0 && f < (int)(sizeof fonts / sizeof fonts[0]) ? fonts[f] : &font_ui;
}

static int t_text(int w_, int x, int y, int font, const char *t, uint8_t color, int max_w) {
    (void)w_;
    if (!aw || !t) return 0;
    return gfx_text(&aw->client, x, y, t_font(font), t, color, GFX_NONE, max_w > 0 ? max_w : 0);
}
static int t_text_width(int font, const char *t) { return t ? gfx_text_width(t_font(font), t) : 0; }
static int t_font_height(int font) { return t_font(font)->h; }

static void t_button(int w_, int x, int y, int w, int h, const char *label, uint32_t look) {
    (void)w_;
    if (!aw) return;
    gfx_surf_t sf = gfx_sub(&aw->client, x, y, w, h);
    bool down = look & SHRED_BTN_PRESSED, hot = look & SHRED_BTN_HOT, primary = look & SHRED_BTN_PRIMARY;
    uint8_t ln = VIDEO_RGB(146, 146, 170);
    uint8_t face = primary ? (down ? GUI_C_ACCENT : hot ? GUI_C_ACCENT_HI : GUI_C_ACCENT)
                           : (down ? GUI_C_SELECT : hot ? VIDEO_RGB(182, 219, 255) : 0xFF);
    gfx_fill(&sf, 0, 0, sf.w, sf.h, face);
    gfx_frame(&sf, 0, 0, sf.w, sf.h, primary ? GUI_C_ACCENT : ln);
    if (!label) return;
    uint8_t fg = (look & SHRED_BTN_DISABLED) ? ln : primary ? 0xFF : GUI_C_TEXT;
    int tw = gfx_text_width(&font_ui, label);
    gfx_text(&sf, (sf.w - tw) / 2, (sf.h - font_ui.h) / 2, &font_ui, label, fg, GFX_NONE, sf.w - 4);
}

static void t_update(int w_, int x, int y, int w, int h) {
    (void)w_; (void)x; (void)y; (void)w; (void)h;
    if (aw) gui_dirty(aw, gfx_rect(0, 0, aw->client.w, aw->client.h));
}

static void menu_chosen(int item, void *ctx) {
    (void)ctx;
    if (!aw) return;
    shred_wevent_t ev = { .type = SHRED_WEV_MENU, .item = (int16_t)item };
    on_menu(&ev);
    redraw();
}

static void t_menu(int w_, int x, int y, const char *const items[], int n) {
    (void)w_;
    if (!aw) return;
    int sx, sy;
    gui_client_to_screen(aw, x, y, &sx, &sy);
    gui_menu(aw, sx, sy, items, n, menu_chosen, NULL);
}

static uint64_t t_time_us(void) { return time_us_64(); }
static int t_web_start_key(const char *url, const char *method, const void *b, int n, const char *type, uint32_t flags, const char *cred) {
    return webget_start_cred(url, method, b, n, type, flags, cred);
}
static int t_web_poll(shred_web_status_t *st) { return webget_poll((webget_status_t *)st); }
static int t_web_read(void *b, int max) { return webget_read(b, max); }
static void t_web_close(void) { webget_close(); }
static int t_key_state(const char *cred) { return credstore_state(cred); }

static void api_init(void) {
    api_tab.version = SHRED_API_VERSION;
    api_tab.draw_fill = t_fill;
    api_tab.draw_frame = t_frame;
    api_tab.draw_line = t_line;
    api_tab.draw_text = t_text;
    api_tab.text_width = t_text_width;
    api_tab.font_height = t_font_height;
    api_tab.draw_button = t_button;
    api_tab.win_update = t_update;
    api_tab.win_menu = t_menu;
    api_tab.clip_set = gprog_clip_set;
    api_tab.clip_get = gprog_clip_get;
    api_tab.time_us = t_time_us;
    api_tab.web_start_key = t_web_start_key;
    api_tab.web_poll = t_web_poll;
    api_tab.web_read = t_web_read;
    api_tab.web_close = t_web_close;
    api_tab.key_state = t_key_state;
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

static void free_window_memory(void) {
    gui_free(text); text = NULL;
    gui_free(runs); runs = NULL;
    gui_free(clip_out); clip_out = NULL;
    gui_free(scratch); scratch = NULL;
}

static void ai_destroy(gui_win_t *w) {
    (void)w;
    if (net != NET_IDLE && net_owner == OWN_WINDOW) stop_net();
    aw = NULL;
    nmsg = 0;
    text_len = 0;
    nruns = nblocks = 0;
    free_window_memory();
}

// Mouse moves come many to a frame, and a redraw repaints the whole window
// (in PSRAM), so they redraw only when something they change shows, and at
// most about 30 times a second; a tick draws what's left over.
#define DRAW_GAP_US 33000
static bool want_draw;

static void draw_now(void) {
    redraw();
    last_draw = time_us_64();
    want_draw = false;
}

static bool ai_event(gui_win_t *w, const gui_event_t *e) {
    (void)w;
    if (e->type == GUI_EV_TICK) {
        uint64_t now = time_us_64();
        if (net != NET_IDLE && net_owner == OWN_WINDOW) {
            uint32_t before = text_len;
            int was = net;
            net_step();
            if (net == NET_IDLE || net != was || (text_len != before && now - last_draw > 60000) || now - last_draw > 250000)
                want_draw = true;
        }
        if (want_draw && aw && (net == NET_IDLE || now - last_draw > DRAW_GAP_US)) draw_now();
        return true;
    }
    int hot0 = hot_btn;
    int32_t sel0 = sel_b, scroll0 = scroll_y;
    shred_wevent_t ev = { .x = (int16_t)e->x, .y = (int16_t)e->y, .button = e->button, .buttons = e->buttons, .dbl = e->dbl };
    switch (e->type) {
        case GUI_EV_CLOSE:
            if (net != NET_IDLE && net_owner == OWN_WINDOW) stop_net();
            return false;                                   // (false: shredx closes it; ai_destroy tidies up)
        case GUI_EV_RESIZE: resized(); break;
        case GUI_EV_KEY:
            ev.type = SHRED_WEV_KEY;
            ev.key = e->key;
            ev.mods = e->mods;
            ev.ch = gui_key_char(e->key, e->mods);
            focus_in = true;
            on_key(&ev);
            break;
        case GUI_EV_MOUSE_DOWN: ev.type = SHRED_WEV_MOUSE_DOWN; on_mouse(&ev); break;
        case GUI_EV_MOUSE_UP:   ev.type = SHRED_WEV_MOUSE_UP; on_mouse(&ev); break;
        case GUI_EV_MOUSE_MOVE: ev.type = SHRED_WEV_MOUSE_MOVE; on_mouse(&ev); break;
        case GUI_EV_WHEEL:      ev.type = SHRED_WEV_WHEEL; ev.wheel = (int8_t)e->wheel; on_mouse(&ev); break;
        case GUI_EV_FOCUS: focus_in = true; break;
        case GUI_EV_BLUR: focus_in = false; break;
        default: return false;
    }
    if (aw) {
        bool burst = e->type == GUI_EV_MOUSE_MOVE || e->type == GUI_EV_WHEEL;
        if (e->type != GUI_EV_MOUSE_MOVE || hot_btn != hot0 || sel_b != sel0 || scroll_y != scroll0) want_draw = true;
        if (want_draw && (!burst || time_us_64() - last_draw > DRAW_GAP_US)) draw_now();
    }
    return true;
}

static void set_fonts(void) {
    font_id[F_TEXT] = SHRED_FONT_UI14;
    font_id[F_BOLD] = SHRED_FONT_BOLD14;
    font_id[F_MONO] = SHRED_FONT_MONO14;
    lh = 0;
    for (int f = 0; f < F_N; f++) {
        font_h[f] = api->font_height(font_id[f]);
        if (font_h[f] + 3 > lh) lh = font_h[f] + 3;
        for (int i = 0; i < 95; i++) {
            char c[2] = { (char)(32 + i), 0 };
            cwid[f][i] = (uint8_t)api->text_width(font_id[f], c);
        }
        cwid[f][95] = cwid[f]['?' - 32];
    }
}

void gui_ai_open(void) {
    if (aw) { gui_window_show(aw); return; }
    api_init();
    text = gui_alloc(TEXT_MAX);
    runs = gui_alloc(sizeof(run_t) * RUN_MAX);
    clip_out = gui_alloc(CLIP_OUT_SIZE);
    scratch = gui_alloc(SCRATCH_SIZE);
    if (!text || !runs || !clip_out || !scratch) {
        free_window_memory();
        gui_message("AI", "Not enough memory for the AI window:\nclose a window or two and try again.");
        return;
    }
    gui_win_t *w = gui_window_new("AI", icon_ai16, WIN_W, WIN_H, GUI_WIN_NORMAL);
    if (!w) { free_window_memory(); return; }
    aw = w;
    w->event = ai_event;
    w->destroy = ai_destroy;
    w->ticks = true;
    w->min_w = 400;
    w->min_h = 260;
    // A fresh start (PSRAM isn't cleared)
    nmsg = 0; text_len = 0; nruns = 0; nblocks = 0;
    in_n = in_cur = in_top = 0; last_q[0] = '\0';
    sel_a = sel_b = -1; selecting = false; follow = true; scroll_y = 0; total_h = 0;
    focus_in = true; hot_btn = down_btn = -1; drag_sb = false; menu_msg = menu_block = -1; menu_n = 0;
    moved = false;
    load_cfg();
    set_fonts();
    resized();
    int k = credstore_state(CRED);
    if (k == SHRED_APIKEY_NONE)
        note("No Groq API key is stored yet. Get a free one at console.groq.com (API Keys), then "
             "type 'ai key set' at the console. It's kept encrypted in the EEPROM, locked with the "
             "console password, and never shown.");
    else if (k == SHRED_APIKEY_LOCKED)
        note("The Groq API key is locked. Sign in at the console, or type 'ai unlock' there.");
    say(0, "%s", cfg_model);
    redraw();
}

// ---------------------------------------------------------------------------
// At the prompt: 'ai QUESTION' (after credstore.c's 'ai key', 'ai unlock', 'ai lock')
// ---------------------------------------------------------------------------

bool gui_ai_handle(const char *line, void (*idle)(void)) {
    if (strncmp(line, "ai", 2) != 0 || (line[2] != '\0' && line[2] != ' ')) return false;
    const char *q = line + 2;
    while (*q == ' ') q++;
    if (!*q) {
        if (gui_running()) { gui_ai_open(); return true; }
        printf("ai QUESTION   asks Groq's AI and prints the answer ('ai' alone, on the shredx\n"
               "              desktop, opens the AI window). The API key: 'ai key'.\n");
        return true;
    }
    api_init();
    load_cfg();
    prompt_idle = idle;
    console_ask(q);
    return true;
}
