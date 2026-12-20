// remote.c - remote control of the HDMI console from the web page (see remote.h)
//
// The picture: the board keeps a hash of each 16x16 tile as the browser has
// it, not a copy of the screen: a copy in PSRAM, read and written many times
// a second, loads the QSPI bus that flash code and PSRAM share, which slows
// both cores and can make the HDMI output lose its timing.
// Each request hashes the screen's tiles and sends those that differ. A reply
// holds as many as fit in REMOTE_REPLY_MAX; the rest are found and sent with
// the next one (the reply says there are more, so the page asks again at once).
//
// Reply: "SHR2", width (2 bytes), height (2), frame (4), tiles (2), more (1),
// then for each tile its column and row (1 byte each) and its 256 pixels
// packed as /api/screen's are: a control byte n, then n + 1 bytes as they
// are (n < 128) or the next byte n - 126 times (n >= 128). Little-endian.
//
// Frames are numbered. The page says which frame it has; if that isn't the
// last one sent (a reply lost, a new page), the whole picture is sent again.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "gui.h"
#include "eeprom.h"
#include "keyboard.h"
#include "mouse.h"
#include "seclog.h"
#include "video.h"
#include "remote.h"

#ifdef HTTPD_HOST_TEST
#define RC_PSRAM
#define RC_RANDOM(p, n)     do { for (size_t i_ = 0; i_ < (n); i_++) ((uint8_t *)(p))[i_] = (uint8_t)rand(); } while (0)
#else
#include "pwhash.h"
#define RC_PSRAM            __uninitialized_psram("remote")
#define RC_RANDOM(p, n)     pwhash_random((uint8_t *)(p), (n))
#endif

#define W       VIDEO_WIDTH
#define H       VIDEO_HEIGHT
#define TILE    16
#define TX      (W / TILE)
#define TY      (H / TILE)
#define NTILES  (TX * TY)

static uint32_t RC_PSRAM hashes[NTILES];    // each tile as the browser has it (a hash: 4.8 KB; sent[] says which count)
static uint8_t  sent[(NTILES + 7) / 8];     // ... for tiles it has at all
static uint16_t scan_from;                  // a reply that filled up stopped here
static uint8_t  RC_PSRAM reply[REMOTE_REPLY_MAX];
static uint32_t frame;                      // the last frame sent
static uint32_t scan_us, scan_us_max, replies;  // how long building a reply takes ('web remote')

static bool     active;
static uint32_t token;
static uint8_t  peer[4];
static absolute_time_t last_seen;

// The keys the remote holds (its keyboard report) and its mouse buttons
static uint8_t  mods, keys[6];
static uint8_t  held_buttons;
static int      mx = W / 2, my = H / 2;

static const char *ip_text(const uint8_t ip[4]) {
    static char t[16];
    snprintf(t, sizeof t, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return t;
}

// ---------------------------------------------------------------------------
// The setting ("RC", 1, flags, check)
// ---------------------------------------------------------------------------

static bool loaded, allowed;

static uint8_t check(const uint8_t *r) { uint8_t c = 0x5A; for (int i = 0; i < 7; i++) c ^= r[i]; return c; }

static void load(void) {
    if (loaded) return;
    loaded = true;
    uint8_t r[8];
    if (eeprom_present() && eeprom_read(REMOTE_EEPROM_ADDR, r, sizeof r) && r[0] == 'R' && r[1] == 'C' && r[2] == 1 &&
        r[7] == check(r))
        allowed = r[3] & 1;
}

bool remote_allowed(void) { load(); return allowed; }

bool remote_set_allowed(bool on) {
    load();
    allowed = on;
    uint8_t r[8] = { 'R', 'C', 1, on ? 1 : 0, 0, 0, 0, 0 }, back[8];
    r[7] = check(r);
    seclog(SEC_CHANGE, "Web remote control %s", on ? "allowed" : "turned off");
    if (!on) remote_end_all("remote control was turned off");
    return eeprom_present() && eeprom_write(REMOTE_EEPROM_ADDR, r, sizeof r) &&
           eeprom_read(REMOTE_EEPROM_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
}

bool remote_active(void) { return active; }

bool remote_holder(uint8_t ip[4]) {
    if (active && ip) memcpy(ip, peer, 4);
    return active;
}

// ---------------------------------------------------------------------------
// Keys and the mouse
// ---------------------------------------------------------------------------

static void send_keys(void) {
    uint8_t r[8] = { mods, 0, keys[0], keys[1], keys[2], keys[3], keys[4], keys[5] };
    // Core 1 takes them a millisecond at a time: wait a little if it's behind
    for (int tries = 0; !keyboard_remote(r) && tries < 200; tries++) sleep_us(100);
}

static void key(uint8_t usage, bool down) {
    if (usage >= 0xE0 && usage <= 0xE7) {           // Ctrl, Shift, Alt, Windows (left, then right)
        uint8_t bit = (uint8_t)(1u << (usage - 0xE0));
        uint8_t was = mods;
        mods = down ? (uint8_t)(mods | bit) : (uint8_t)(mods & ~bit);
        if (mods != was) send_keys();
        return;
    }
    if (usage < 4) return;
    int at = -1, free_at = -1;
    for (int i = 0; i < 6; i++) {
        if (keys[i] == usage) at = i;
        if (!keys[i] && free_at < 0) free_at = i;
    }
    if (down && at < 0 && free_at >= 0) keys[free_at] = usage;
    else if (!down && at >= 0) keys[at] = 0;
    else return;
    send_keys();
}

// The mouse's own scale is the 640x480 picture
static void pointer(int wheel) { mouse_remote(mx * 640 / W, my * 480 / H, held_buttons, wheel); }

static void let_go(void) {
    bool any = mods != 0;
    for (int i = 0; i < 6; i++) any |= keys[i] != 0;
    mods = 0;
    memset(keys, 0, sizeof keys);
    if (any) send_keys();
    if (held_buttons) { held_buttons = 0; pointer(0); }
}

static long num(const char **p) {
    char *e;
    long v = strtol(*p, &e, 10);
    *p = e;
    if (**p == ',') (*p)++;
    return v;
}

static volatile uint32_t input_count;           // batches of keys and pointer moves (blank.c)
uint32_t remote_input_count(void) { return input_count; }

int remote_input(uint32_t tok, const char *ev) {
    if (!active || tok != token) return -1;
    last_seen = get_absolute_time();
    if (*ev) input_count++;
    int n = 0;
    for (const char *p = ev; *p; ) {
        char c = *p++;
        if (c == 'd' || c == 'u') {
            char *e;
            unsigned long u = strtoul(p, &e, 16);
            if (e == p) break;
            p = e;
            if (u < 256) key((uint8_t)u, c == 'd');
            n++;
        } else if (c == 'm') {
            mx = (int)num(&p);
            my = (int)num(&p);
            held_buttons = (uint8_t)num(&p);
            pointer(0);
            n++;
        } else if (c == 'w') {
            mx = (int)num(&p);
            my = (int)num(&p);
            int steps = (int)num(&p);
            pointer(steps);
            n++;
        } else if (c == 'r') {
            let_go();
            n++;
        }
        while (*p && *p != '.') p++;                // (anything else in this event: skipped)
        if (*p == '.') p++;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Pasting
// ---------------------------------------------------------------------------

static char     RC_PSRAM paste_buf[REMOTE_PASTE_MAX + 1];
static int      paste_len;              // arriving
static int      type_pos, type_len;     // being typed into the console (remote_task)
static uint32_t pastes;

// Ctrl+V, as if pressed on the remote's keyboard (its Ctrl may be down already:
// the browser's own Ctrl+V brought the text)
static void press_ctrl_v(void) {
    uint8_t had = mods;
    if (!(mods & 0x11)) { mods |= 0x01; send_keys(); }
    key(0x19, true);                                // V
    key(0x19, false);
    if (!(had & 0x11)) { mods = had; send_keys(); }
}

// Copying: shredx's clipboard, for the remote's own (at most 'max' bytes:
// *cut if there was more). Its version, so the page can tell a new copy
static uint32_t copies;

int remote_clip(uint32_t tok, char *out, int max, uint32_t *ver, bool *cut) {
    if (!active || tok != token) return -1;
    last_seen = get_absolute_time();
    *cut = false;
    *ver = gui_clip_version();
    if (!gui_running()) return 0;
    int n;
    const char *c = gui_clip_get(&n);
    if (!c || n <= 0) return 0;
    if (n > max) { n = max; *cut = true; }
    memcpy(out, c, (size_t)n);
    copies++;
    return n;
}

int remote_paste(uint32_t tok, const char *piece, bool first, bool last) {
    if (!active || tok != token) return -1;
    last_seen = get_absolute_time();
    input_count++;
    if (first) paste_len = 0;
    int n = (int)strlen(piece);
    if (paste_len + n > REMOTE_PASTE_MAX) { paste_len = 0; return -2; }
    // ASCII only (what the fonts have); \r\n and \r become \n
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)piece[i];
        if (c == '\r') { if (piece[i + 1] != '\n') paste_buf[paste_len++] = '\n'; continue; }
        if (c == '\n' || c == '\t' || (c >= 32 && c < 127)) paste_buf[paste_len++] = (char)c;
    }
    int got = paste_len;
    if (last && paste_len) {
        pastes++;
        // On the desktop: onto shredx's clipboard, then Ctrl+V in whatever
        // window has the keyboard (the Terminal types it into the console)
        if (gui_running()) {
            gui_clip_set(paste_buf, paste_len);
            press_ctrl_v();
        } else {
            type_pos = 0;
            type_len = paste_len;               // typed by remote_task, as the console takes it
        }
        paste_len = 0;
    }
    return got;
}

// Pasted text into the console, as fast as it reads it
static void type_some(void) {
    if (type_pos >= type_len) return;
    int room = console_session_input_room(CONSOLE_LOCAL);
    while (room-- > 0 && type_pos < type_len) {
        char c = paste_buf[type_pos++];
        if (c == '\n') c = '\r';
        if (c == '\t') c = ' ';
        console_session_input(CONSOLE_LOCAL, (uint8_t)c);
    }
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

// The session is over; why: NULL when the browser let go
static void end(const char *why) {
    if (!active) return;
    let_go();
    mouse_remote_end();
    active = false;
    token = 0;
    type_pos = type_len = paste_len = 0;            // (the rest of a paste isn't typed)
    if (!why) {
        console_alert("Web: %s let go of remote control\n", ip_text(peer));
        seclog(SEC_CHANGE, "Web remote control: %s let go", ip_text(peer));
    } else {
        console_alert(ANSI_YELLOW "Web: remote control from %s ended: %s" ANSI_RESET "\n", ip_text(peer), why);
        seclog(SEC_CHANGE, "Web remote control: %s's ended: %s", ip_text(peer), why);
    }
}

int remote_open(const uint8_t ip[4], bool take, uint32_t *tok, uint8_t holder[4]) {
    if (!remote_allowed()) {
        console_alert(ANSI_YELLOW "Web: %s tried to take remote control, but it's off ('web remote on')" ANSI_RESET "\n",
                       ip_text(ip));
        seclog(SEC_FAIL, "Web remote control: %s tried, but it's off", ip_text(ip));
        return REMOTE_OFF;
    }
    if (!video_fb()) return REMOTE_NOMEM;
    if (active && !take) {
        if (holder) memcpy(holder, peer, 4);
        return REMOTE_BUSY;
    }
    char from[16] = "";
    if (active) {                                   // taken over: the first one's keys come up
        snprintf(from, sizeof from, "%s", ip_text(peer));
        let_go();
    }
    do RC_RANDOM(&token, sizeof token); while (!token);
    memcpy(peer, ip, 4);
    active = true;
    last_seen = get_absolute_time();
    frame = 0;                                      // the first picture is all of it
    mods = held_buttons = 0;
    memset(keys, 0, sizeof keys);
    *tok = token;
    if (from[0]) {
        console_alert(ANSI_YELLOW "Web: %s took remote control from %s" ANSI_RESET "\n", ip_text(ip), from);
        seclog(SEC_SIGNIN, "Web remote control: %s took over from %s", ip_text(ip), from);
    } else {
        console_alert(ANSI_YELLOW "Web: %s took remote control of the screen" ANSI_RESET "\n", ip_text(ip));
        seclog(SEC_SIGNIN, "Web remote control: %s took control", ip_text(ip));
    }
    return REMOTE_OK;
}

void remote_close(uint32_t tok) {
    if (active && tok == token) end(NULL);
}

void remote_end_all(const char *why) { end(why); }

void remote_task(void) {
    type_some();
    if (active && absolute_time_diff_us(last_seen, get_absolute_time()) > (int64_t)REMOTE_IDLE_MS * 1000)
        end("the browser went quiet");
}

// ---------------------------------------------------------------------------
// The picture
// ---------------------------------------------------------------------------

// A tile's 256 pixels copied out of the screen (one moment), and its hash
static uint32_t grab(const uint8_t *fb, int t, uint8_t px[TILE * TILE]) {
    size_t at = (size_t)(t / TX) * TILE * W + (size_t)(t % TX) * TILE;
    uint32_t h = 2166136261u;
    for (int row = 0; row < TILE; row++, at += W) {
        const uint32_t *src = (const uint32_t *)(fb + at);
        uint32_t *dst = (uint32_t *)(px + row * TILE);
        for (int k = 0; k < TILE / 4; k++) {
            uint32_t v = src[k];
            dst[k] = v;
            h = (h ^ v) * 16777619u;                // FNV-1a, a word at a time
            h ^= h >> 15;
        }
    }
    return h;
}

// One tile packed into o (at most 2 + 256 + 3 bytes); returns the bytes used
static int pack_tile(int t, const uint8_t *px, uint8_t *o) {
    int k = 0, pos = 0, total = TILE * TILE;
    o[k++] = (uint8_t)(t % TX);
    o[k++] = (uint8_t)(t / TX);
    while (pos < total) {
        int left = total - pos, run = 1;
        uint8_t v = px[pos];
        while (run < left && run < 129 && px[pos + run] == v) run++;
        if (run >= 3) {
            o[k++] = (uint8_t)(126 + run);
            o[k++] = v;
            pos += run;
            continue;
        }
        int n = 0;                                  // bytes as they are, up to a run of three
        while (n < 128 && n < left) {
            if (n + 2 < left && px[pos + n] == px[pos + n + 1] && px[pos + n] == px[pos + n + 2]) break;
            n++;
        }
        if (n == 0) n = 1;
        o[k++] = (uint8_t)(n - 1);
        memcpy(o + k, px + pos, (size_t)n);
        k += n;
        pos += n;
    }
    return k;
}

const uint8_t *remote_screen(uint32_t tok, uint32_t have, int *len) {
    *len = 0;
    if (!active || tok != token) return NULL;
    last_seen = get_absolute_time();
    const uint8_t *fb = video_fb();
    if (!fb) { *len = -1; return NULL; }
    uint64_t t0 = time_us_64();
    if (have == 0 || have != frame) memset(sent, 0, sizeof sent);     // the browser has nothing we know of
    do frame++; while (!frame);
    // Each tile is hashed straight from the screen (internal RAM) and compared
    // with the hash of what was sent; one that differs is packed into the
    // reply. One that doesn't fit stays unsent and is found again next time.
    // Only the reply itself goes to PSRAM, so this hardly touches the QSPI
    // bus that flash code and the PSRAM share.
    static uint8_t px[TILE * TILE];
    int k = 15, count = 0;
    bool more = false;
    for (int t = (int)scan_from, n = 0; n < NTILES; n++, t = t + 1 == NTILES ? 0 : t + 1) {
        uint32_t h = grab(fb, t, px);
        bool known = sent[t >> 3] & (1u << (t & 7));
        if (known && hashes[t] == h) continue;
        if (k > REMOTE_REPLY_MAX - (2 + TILE * TILE + 3)) {
            more = true;
            scan_from = (uint16_t)t;                // (next time, start here: the screen fills in order)
            break;
        }
        k += pack_tile(t, px, reply + k);
        hashes[t] = h;
        sent[t >> 3] |= (uint8_t)(1u << (t & 7));
        count++;
    }
    if (!more) scan_from = 0;
    const uint8_t head[15] = { 'S', 'H', 'R', '2', W & 0xFF, W >> 8, H & 0xFF, H >> 8,
                               (uint8_t)frame, (uint8_t)(frame >> 8), (uint8_t)(frame >> 16), (uint8_t)(frame >> 24),
                               (uint8_t)count, (uint8_t)(count >> 8), more };
    memcpy(reply, head, sizeof head);
    *len = k;
    scan_us = (uint32_t)(time_us_64() - t0);
    if (scan_us > scan_us_max) scan_us_max = scan_us;
    replies++;
    return reply;
}

// ---------------------------------------------------------------------------
// 'web remote'
// ---------------------------------------------------------------------------

bool remote_command(const char *arg) {
    while (*arg == ' ') arg++;
    if (strcmp(arg, "on") == 0) {
        bool saved = remote_set_allowed(true);
        printf("Remote control allowed: the web page's Screen tab can take over the\n"
               "HDMI screen's keyboard and mouse (over HTTPS, with the web password).\n");
        if (!saved) printf(ANSI_YELLOW "Only until a restart: the EEPROM didn't take it." ANSI_RESET "\n");
    } else if (strcmp(arg, "off") == 0) {
        bool saved = remote_set_allowed(false);
        printf("Remote control off.\n");
        if (!saved) printf(ANSI_YELLOW "Only until a restart: the EEPROM didn't take it." ANSI_RESET "\n");
    } else if (strcmp(arg, "end") == 0) {
        if (!active) printf("Nobody has remote control.\n");
        else end("cut off at the board ('web remote end')");
    } else if (!*arg) {
        printf("Remote control : %s\n", remote_allowed() ? ANSI_BGREEN "allowed" ANSI_RESET " (HTTPS only)" : "off ('web remote on' allows it)");
        if (active) printf("In control     : %s\n", ip_text(peer));
        if (pastes) printf("Pasted         : %lu times\n", (unsigned long)pastes);
        if (copies) printf("Copied         : %lu times\n", (unsigned long)copies);
        if (replies) printf("Picture        : %lu replies, each built in %lu us (longest %lu us)\n",
                            (unsigned long)replies, (unsigned long)scan_us, (unsigned long)scan_us_max);
    } else {
        printf("Use: web remote [on|off|end]   (end: cut off whoever has control)\n");
    }
    return true;
}
