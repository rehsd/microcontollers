// SSH server. See sshd.h for what it offers and how the work is split.
//
// Core 1 runs the whole SSH protocol (RFC 4253/4252/4254): version lines, key
// exchange, packet encryption, password requests and the one session channel.
// Core 0 moves the encrypted bytes between the W5500 and core 1, checks the
// passwords (the hashing uses core 0's SHA-256 hardware) and runs the console.
// Between them: four byte rings in PSRAM plus a few flags (link_t).

#define MBEDTLS_ALLOW_PRIVATE_ACCESS            // the key pair's parts, for signing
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
#include "telnetd.h"
#include "tls.h"
#include "w5500.h"
#include "sftp.h"
#include "sshd.h"

#include "mbedtls/base64.h"
#include "mbedtls/chacha20.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/gcm.h"
#include "mbedtls/poly1305.h"
#include "mbedtls/sha256.h"
#include "mbedtls/platform_util.h"

#ifdef SHRED_HOST
#define SSH_PSRAM
#define SSH_PSRAM_READY()   true
#define BARRIER()           __sync_synchronize()
#else
#include "psramctl.h"
#define SSH_PSRAM           __uninitialized_psram("ssh")    // internal RAM is scarce
#define SSH_PSRAM_READY()   psramctl_ready()
#define BARRIER()           __dmb()
#endif

// Per connection (in PSRAM: about 120 KB each). The plain-side rings are big
// enough for a whole SFTP read or write (32 KB, OpenSSH's usual size).
#define C_IN_BYTES      20480           // encrypted, from the network
#define C_OUT_BYTES     16384           // encrypted, to the network
#define P_IN_BYTES      40960           // from the client: keys, or SFTP requests (also the window it's given)
#define P_OUT_BYTES     40960           // to the client: console output, or SFTP replies
#define PKT_IN_MAX      18432           // the longest packet accepted (packet_length)
#define CHAN_MAX_PACKET 16384           // the most data the client may put in one packet
#define PKT_OUT_MAX     8448            // the longest payload sent
#define DATA_CHUNK      8192            // channel data per packet sent
#define REPLY_ROOM      1600            // room kept in c_out before handling a packet (any replies fit)
#define I_C_MAX         2048            // the client's KEXINIT (kept for the exchange hash)
#define SLICE_US        4000
#define POLL_IDLE_MS    50
#define POLL_ACTIVE_US  1000
#define STALL_MS        8000
#define CLOSE_WAIT_MS   500
#define SFTP_SLICE_US   3000            // core 0's time for the file server per turn

#define SERVER_VERSION  "SSH-2.0-shredOS_" CURRENT_BUILD_VERSION

// Message numbers
enum {
    MSG_DISCONNECT = 1, MSG_IGNORE = 2, MSG_UNIMPLEMENTED = 3, MSG_DEBUG = 4,
    MSG_SERVICE_REQUEST = 5, MSG_SERVICE_ACCEPT = 6,
    MSG_KEXINIT = 20, MSG_NEWKEYS = 21, MSG_KEX_ECDH_INIT = 30, MSG_KEX_ECDH_REPLY = 31,
    MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE = 51, MSG_USERAUTH_SUCCESS = 52,
    MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_FAILURE = 82,
    MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION = 91, MSG_CHANNEL_OPEN_FAILURE = 92,
    MSG_CHANNEL_WINDOW_ADJUST = 93, MSG_CHANNEL_DATA = 94, MSG_CHANNEL_EXTENDED_DATA = 95,
    MSG_CHANNEL_EOF = 96, MSG_CHANNEL_CLOSE = 97, MSG_CHANNEL_REQUEST = 98,
    MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100,
};
// Disconnect reasons
enum { DIS_PROTOCOL_ERROR = 2, DIS_KEY_EXCHANGE_FAILED = 3, DIS_MAC_ERROR = 5,
       DIS_SERVICE_NOT_AVAILABLE = 7, DIS_BY_APPLICATION = 11, DIS_NO_MORE_AUTH = 14 };

// ---------------------------------------------------------------------------
// Byte rings: one writer, one reader, on different cores (as in tls.c)
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t head, tail;
} ring_t;

static uint32_t ring_used(const ring_t *r) { uint32_t u = r->head - r->tail; BARRIER(); return u; }
static uint32_t ring_free(const ring_t *r) { return r->size - ring_used(r); }

static uint32_t ring_put(ring_t *r, const uint8_t *d, uint32_t n) {
    uint32_t room = ring_free(r);
    if (n > room) n = room;
    uint32_t at = r->head % r->size, first = r->size - at < n ? r->size - at : n;
    memcpy(r->buf + at, d, first);
    memcpy(r->buf, d + first, n - first);
    BARRIER();
    r->head += n;
    return n;
}

static uint32_t ring_peek(ring_t *r, uint8_t *d, uint32_t n) {
    uint32_t used = ring_used(r);
    if (n > used) n = used;
    uint32_t at = r->tail % r->size, first = r->size - at < n ? r->size - at : n;
    memcpy(d, r->buf + at, first);
    memcpy(d + first, r->buf, n - first);
    return n;
}

static void ring_skip(ring_t *r, uint32_t n) { BARRIER(); r->tail += n; }
static uint32_t ring_get(ring_t *r, uint8_t *d, uint32_t n) { n = ring_peek(r, d, n); ring_skip(r, n); return n; }

static uint8_t *ring_read_span(ring_t *r, uint32_t *n) {
    uint32_t used = ring_used(r), at = r->tail % r->size;
    *n = r->size - at < used ? r->size - at : used;
    return r->buf + at;
}
static uint8_t *ring_write_span(ring_t *r, uint32_t *n) {
    uint32_t room = ring_free(r), at = r->head % r->size;
    *n = r->size - at < room ? r->size - at : room;
    return r->buf + at;
}
static void ring_wrote(ring_t *r, uint32_t n) { BARRIER(); r->head += n; }

// ---------------------------------------------------------------------------
// What the cores share
// ---------------------------------------------------------------------------

enum { WANT_IDLE, WANT_RUN, WANT_CLOSE };
enum { L_IDLE, L_HANDSHAKE, L_AUTHED, L_CLOSED, L_FAILED };
enum { MODE_NONE, MODE_SHELL, MODE_SFTP };

typedef struct {
    // written by core 0
    volatile uint32_t gen;                  // a new number for each connection
    volatile uint8_t  want;
    char              close_msg[64];        // with WANT_CLOSE: said to the client
    volatile uint32_t auth_done;            // equals auth_seq once a password is checked
    volatile uint8_t  auth_ok;
    // written by core 1
    volatile uint32_t ready_gen;
    volatile uint8_t  state;
    volatile uint8_t  mode;                 // what the client asked for: MODE_SHELL or MODE_SFTP
    volatile uint8_t  eof;                  // the client has sent all it will (SFTP: it's finished)
    volatile uint32_t auth_seq;             // a password waiting to be checked when != auth_done
    char              user[33];
    char              pass[PWSTORE_PASSWORD_MAX + 1];
    volatile uint8_t  pass_too_long;
    char              client[64];           // its version line
    char              algs[80];             // key exchange and cipher, once agreed
    char              why[96];              // why core 1 closed or failed
    ring_t            c_in, c_out, p_in, p_out;
} link_t;

static link_t SSH_PSRAM links[SSH_CONNS];
static uint8_t SSH_PSRAM ring_mem[SSH_CONNS][C_IN_BYTES + C_OUT_BYTES + P_IN_BYTES + P_OUT_BYTES];
static bool rings_made;

// The host key, between a job on core 1 and core 0
typedef struct {
    uint8_t  d[32];                         // in: the stored key (if have); out: a new one (if made)
    bool     have, made;
    char     fp[64];                        // out: "SHA256:..."
    char     msg[100];
} hostkey_job_t;
static hostkey_job_t SSH_PSRAM K;

// ---------------------------------------------------------------------------
// Core 1: reading and writing SSH's data types
// ---------------------------------------------------------------------------

typedef struct { const uint8_t *p; size_t n; bool bad; } rd_t;

static uint8_t rd_u8(rd_t *r) { if (r->n < 1) { r->bad = true; return 0; } r->n--; return *r->p++; }
static uint32_t rd_u32(rd_t *r) {
    if (r->n < 4) { r->bad = true; r->n = 0; return 0; }
    uint32_t v = (uint32_t)r->p[0] << 24 | (uint32_t)r->p[1] << 16 | (uint32_t)r->p[2] << 8 | r->p[3];
    r->p += 4; r->n -= 4;
    return v;
}
static const uint8_t *rd_str(rd_t *r, size_t *len) {
    uint32_t n = rd_u32(r);
    if (r->bad || n > r->n) { r->bad = true; r->n = 0; *len = 0; return (const uint8_t *)""; }
    const uint8_t *s = r->p;
    r->p += n; r->n -= n;
    *len = n;
    return s;
}
static bool str_is(const uint8_t *s, size_t n, const char *want) { return n == strlen(want) && memcmp(s, want, n) == 0; }

typedef struct { uint8_t *p; size_t n, cap; bool over; } wr_t;

static void wr_bytes(wr_t *w, const void *d, size_t n) {
    if (w->n + n > w->cap) { w->over = true; return; }
    memcpy(w->p + w->n, d, n);
    w->n += n;
}
static void wr_u8(wr_t *w, uint8_t v) { wr_bytes(w, &v, 1); }
static void wr_u32(wr_t *w, uint32_t v) { uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; wr_bytes(w, b, 4); }
static void wr_str(wr_t *w, const void *d, size_t n) { wr_u32(w, (uint32_t)n); wr_bytes(w, d, n); }
static void wr_cstr(wr_t *w, const char *s) { wr_str(w, s, strlen(s)); }
// An unsigned big-endian number as an mpint: no leading zeros, a 0 in front if the top bit is set
static void wr_mpint(wr_t *w, const uint8_t *d, size_t n) {
    while (n && *d == 0) { d++; n--; }
    bool pad = n && (*d & 0x80);
    wr_u32(w, (uint32_t)(n + pad));
    if (pad) wr_u8(w, 0);
    wr_bytes(w, d, n);
}

static void put_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t get_u32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void hash_str(mbedtls_sha256_context *h, const void *d, size_t n) {
    uint8_t l[4];
    put_u32(l, (uint32_t)n);
    mbedtls_sha256_update(h, l, 4);
    mbedtls_sha256_update(h, d, n);
}

// ---------------------------------------------------------------------------
// Core 1: the algorithms offered (most preferred first)
// ---------------------------------------------------------------------------

enum { KEX_X25519, KEX_P256 };
static const char *const kex_names[] = { "curve25519-sha256", "curve25519-sha256@libssh.org", "ecdh-sha2-nistp256" };
static const int kex_algs[] = { KEX_X25519, KEX_X25519, KEX_P256 };
#define KEX_LIST    "curve25519-sha256,curve25519-sha256@libssh.org,ecdh-sha2-nistp256,kex-strict-s-v00@openssh.com"
#define HOSTKEY     "ecdsa-sha2-nistp256"

enum { CIPHER_NONE, CIPHER_CHACHA, CIPHER_AES256GCM, CIPHER_AES128GCM };
static const char *const cipher_names[] = { "chacha20-poly1305@openssh.com", "aes256-gcm@openssh.com", "aes128-gcm@openssh.com" };
static const int cipher_algs[] = { CIPHER_CHACHA, CIPHER_AES256GCM, CIPHER_AES128GCM };
#define CIPHER_LIST "chacha20-poly1305@openssh.com,aes256-gcm@openssh.com,aes128-gcm@openssh.com"
// MACs: the ciphers above carry their own, so whatever is agreed here isn't
// used; the list is only there for clients that insist on agreeing one
#define MAC_LIST    "hmac-sha2-256,hmac-sha2-512"

// The first name in the client's list that we have: its index in ours, or -1
static int choose(const uint8_t *list, size_t len, const char *const *ours, int n) {
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && list[j] != ',') j++;
        for (int k = 0; k < n; k++)
            if (j - i == strlen(ours[k]) && memcmp(list + i, ours[k], j - i) == 0) return k;
        i = j + 1;
    }
    return -1;
}
static bool in_list(const uint8_t *list, size_t len, const char *name) { const char *one[1] = { name }; return choose(list, len, one, 1) == 0; }
static size_t first_len(const uint8_t *list, size_t len) { size_t j = 0; while (j < len && list[j] != ',') j++; return j; }

// ---------------------------------------------------------------------------
// Core 1: the connection's state
// ---------------------------------------------------------------------------

typedef struct {
    int     alg;                            // CIPHER_...
    uint8_t key[64];                        // chacha: main key, then the length key
    uint8_t iv[12];                         // GCM: 4 fixed bytes, then a counter
    mbedtls_gcm_context gcm;
    bool    gcm_live;
} dir_t;

typedef struct {
    // the version lines
    char     v_c[256];
    uint16_t v_len;
    bool     got_version;
    // key exchange
    uint8_t  i_c[I_C_MAX], i_s[512];
    size_t   i_c_len, i_s_len;
    bool     kexinit_sent, kexinit_recv;    // this exchange's
    bool     newkeys_ready;                 // keys made and NEWKEYS sent; the client's NEWKEYS awaited
    bool     kexed;                         // the first exchange is done
    bool     strict;
    bool     ignore_guess;                  // the client guessed wrong: drop its next key exchange packet
    int      kex, c2s, s2c;
    uint8_t  session_id[32];
    dir_t    tx, rx, next_tx, next_rx;
    uint32_t seq_tx, seq_rx;
    // sign-in
    bool     service_ok, authed, auth_wait;
    int      fails;
    // the session channel
    bool     chan_open, chan_closed, close_sent;
    bool     closing;                       // core 0 is ending it: the channel close is sent, the client's awaited
    uint32_t peer_chan, remote_window, remote_max;
    uint32_t local_window;                  // what the client may still send
    // a packet coming in
    uint8_t  in[PKT_IN_MAX + 64];
    uint32_t in_need;                       // 0 while the length isn't known
    uint32_t in_seq;                        // the sequence number of the packet in 'in'
    // a packet going out
    uint8_t  out[PKT_OUT_MAX + 64];
    uint8_t  pay[PKT_OUT_MAX];
} conn_t;

static conn_t SSH_PSRAM conns[SSH_CONNS];
static link_t *Lk;                          // core 1: the connection being worked on
static conn_t *Ck;

// The host key (core 1's), one for both connections
typedef struct {
    mbedtls_ecp_keypair host;
    bool     host_ok;
    uint8_t  host_blob[104];
    size_t   host_blob_len;
} host_t;
static host_t SSH_PSRAM H;
static uint8_t SSH_PSRAM dbuf[DATA_CHUNK];

static void dir_free(dir_t *d) {
    if (d->gcm_live) mbedtls_gcm_free(&d->gcm);
    mbedtls_platform_zeroize(d, sizeof *d);
}

static void conn_reset(void) {
    dir_free(&Ck->tx); dir_free(&Ck->rx); dir_free(&Ck->next_tx); dir_free(&Ck->next_rx);
    mbedtls_platform_zeroize(Ck->session_id, sizeof Ck->session_id);
    Ck->v_len = 0; Ck->got_version = false;
    Ck->i_c_len = Ck->i_s_len = 0;
    Ck->kexinit_sent = Ck->kexinit_recv = Ck->newkeys_ready = Ck->kexed = Ck->strict = Ck->ignore_guess = false;
    Ck->seq_tx = Ck->seq_rx = 0;
    Ck->service_ok = Ck->authed = Ck->auth_wait = false;
    Ck->fails = 0;
    Ck->chan_open = Ck->chan_closed = Ck->close_sent = Ck->closing = false;
    Ck->remote_window = Ck->remote_max = Ck->local_window = 0;
    Ck->in_need = 0;
}

// ---------------------------------------------------------------------------
// Core 1: packets
// ---------------------------------------------------------------------------

static int block_size(int alg) { return alg == CIPHER_AES256GCM || alg == CIPHER_AES128GCM ? 16 : 8; }
static bool aead(int alg)       { return alg != CIPHER_NONE; }

static void chacha_nonce(uint8_t n[12], uint32_t seq) { memset(n, 0, 8); put_u32(n + 8, seq); }

// Seal and queue one payload. False if c_out can't take it (nothing is sent).
static bool send_payload(const uint8_t *pay, size_t n) {
    dir_t *d = &Ck->tx;
    int bs = block_size(d->alg);
    size_t body = 1 + n;                    // padding length byte + payload
    size_t pad = bs - ((aead(d->alg) ? body : body + 4) % bs);
    if (pad < 4) pad += bs;
    size_t len = body + pad;                // packet_length
    size_t total = 4 + len + (aead(d->alg) ? 16 : 0);
    if (total > sizeof Ck->out || ring_free(&Lk->c_out) < total) return false;
    uint8_t *p = Ck->out;
    put_u32(p, (uint32_t)len);
    p[4] = (uint8_t)pad;
    memcpy(p + 5, pay, n);
    tls_random(NULL, p + 5 + n, pad);
    if (d->alg == CIPHER_CHACHA) {
        uint8_t nonce[12], poly_key[32] = { 0 };
        chacha_nonce(nonce, Ck->seq_tx);
        mbedtls_chacha20_crypt(d->key + 32, nonce, 0, 4, p, p);
        mbedtls_chacha20_crypt(d->key, nonce, 0, 32, poly_key, poly_key);
        mbedtls_chacha20_crypt(d->key, nonce, 1, len, p + 4, p + 4);
        mbedtls_poly1305_mac(poly_key, p, 4 + len, p + 4 + len);
        mbedtls_platform_zeroize(poly_key, sizeof poly_key);
    } else if (aead(d->alg)) {
        mbedtls_gcm_crypt_and_tag(&d->gcm, MBEDTLS_GCM_ENCRYPT, len, d->iv, 12, p, 4, p + 4, p + 4, 16, p + 4 + len);
        for (int i = 11; i >= 4 && ++d->iv[i] == 0; i--) {}     // the invocation counter
    }
    ring_put(&Lk->c_out, p, (uint32_t)total);
    Ck->seq_tx++;
    return true;
}

static void c1_fail(int reason, const char *why);

// Assemble, check and decrypt the next packet. 1: its payload is in Ck->in + 5
// (length *n); 0: not all here yet; -1: failed (c1_fail done).
static int recv_packet(const uint8_t **payload, size_t *n) {
    dir_t *d = &Ck->rx;
    size_t tag = aead(d->alg) ? 16 : 0;
    if (Ck->in_need == 0) {
        if (ring_used(&Lk->c_in) < 4) return 0;
        uint8_t l[4];
        ring_peek(&Lk->c_in, l, 4);
        if (d->alg == CIPHER_CHACHA) {
            uint8_t nonce[12];
            chacha_nonce(nonce, Ck->seq_rx);
            mbedtls_chacha20_crypt(d->key + 32, nonce, 0, 4, l, l);
        }
        uint32_t len = get_u32(l);
        int bs = block_size(d->alg);
        if (len < 8 || len > PKT_IN_MAX || (aead(d->alg) ? len : len + 4) % (uint32_t)bs != 0) {
            c1_fail(DIS_PROTOCOL_ERROR, "a damaged packet (not SSH, or a wrong key)");
            return -1;
        }
        Ck->in_need = 4 + len + (uint32_t)tag;
    }
    if (ring_used(&Lk->c_in) < Ck->in_need) return 0;
    ring_get(&Lk->c_in, Ck->in, Ck->in_need);
    uint32_t total = Ck->in_need;
    Ck->in_need = 0;
    uint32_t len = total - 4 - (uint32_t)tag;
    uint8_t *p = Ck->in;
    if (d->alg == CIPHER_CHACHA) {
        uint8_t nonce[12], poly_key[32] = { 0 }, mac[16];
        chacha_nonce(nonce, Ck->seq_rx);
        mbedtls_chacha20_crypt(d->key, nonce, 0, 32, poly_key, poly_key);
        mbedtls_poly1305_mac(poly_key, p, 4 + len, mac);
        mbedtls_platform_zeroize(poly_key, sizeof poly_key);
        uint8_t diff = 0;
        for (int i = 0; i < 16; i++) diff |= mac[i] ^ p[4 + len + i];
        if (diff) { c1_fail(DIS_MAC_ERROR, "a packet failed its integrity check"); return -1; }
        mbedtls_chacha20_crypt(d->key, nonce, 1, len, p + 4, p + 4);
    } else if (aead(d->alg)) {
        if (mbedtls_gcm_auth_decrypt(&d->gcm, len, d->iv, 12, p, 4, p + 4 + len, 16, p + 4, p + 4) != 0) {
            c1_fail(DIS_MAC_ERROR, "a packet failed its integrity check");
            return -1;
        }
        for (int i = 11; i >= 4 && ++d->iv[i] == 0; i--) {}
    }
    uint8_t pad = p[4];
    if (pad < 4 || (uint32_t)pad + 1 > len) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged packet"); return -1; }
    Ck->in_seq = Ck->seq_rx++;
    *payload = p + 5;
    *n = len - 1 - pad;
    return 1;
}

static void send_disconnect(int reason, const char *text) {
    wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
    wr_u8(&w, MSG_DISCONNECT);
    wr_u32(&w, (uint32_t)reason);
    wr_cstr(&w, text);
    wr_cstr(&w, "");
    send_payload(Ck->pay, w.n);
}

static void c1_fail(int reason, const char *why) {
    if (Ck->got_version) send_disconnect(reason, why);
    snprintf(Lk->why, sizeof Lk->why, "%s", why);
    BARRIER();
    Lk->state = L_FAILED;
}

static void c1_close(const char *why) {
    snprintf(Lk->why, sizeof Lk->why, "%s", why);
    BARRIER();
    Lk->state = L_CLOSED;
}

// ---------------------------------------------------------------------------
// Core 1: key exchange
// ---------------------------------------------------------------------------

static void send_kexinit(void) {
    wr_t w = { Ck->i_s, 0, sizeof Ck->i_s, false };
    wr_u8(&w, MSG_KEXINIT);
    uint8_t cookie[16];
    tls_random(NULL, cookie, sizeof cookie);
    wr_bytes(&w, cookie, 16);
    wr_cstr(&w, KEX_LIST);
    wr_cstr(&w, HOSTKEY);
    wr_cstr(&w, CIPHER_LIST); wr_cstr(&w, CIPHER_LIST);
    wr_cstr(&w, MAC_LIST);    wr_cstr(&w, MAC_LIST);
    wr_cstr(&w, "none");      wr_cstr(&w, "none");
    wr_cstr(&w, "");          wr_cstr(&w, "");
    wr_u8(&w, 0);
    wr_u32(&w, 0);
    Ck->i_s_len = w.n;
    send_payload(Ck->i_s, Ck->i_s_len);
    Ck->kexinit_sent = true;
}

static void on_kexinit(const uint8_t *pay, size_t n) {
    if (Ck->kexinit_recv) { c1_fail(DIS_PROTOCOL_ERROR, "a second key exchange before the first ended"); return; }
    if (n > I_C_MAX) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "the client's key exchange offer is too long"); return; }
    memcpy(Ck->i_c, pay, n);
    Ck->i_c_len = n;
    rd_t r = { pay + 17, n - 17, n < 17 };
    size_t ln[10];
    const uint8_t *l[10];
    for (int i = 0; i < 10; i++) l[i] = rd_str(&r, &ln[i]);
    bool guess = rd_u8(&r) != 0;
    if (r.bad) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged key exchange offer"); return; }
    if (!Ck->kexed) {
        Ck->strict = in_list(l[0], ln[0], "kex-strict-c-v00@openssh.com");
        if (Ck->strict && Ck->in_seq != 0) { c1_fail(DIS_PROTOCOL_ERROR, "strict key exchange: the offer wasn't the first packet"); return; }
    }
    int k = choose(l[0], ln[0], kex_names, 3);
    int c2s = choose(l[2], ln[2], cipher_names, 3), s2c = choose(l[3], ln[3], cipher_names, 3);
    if (k < 0)   { c1_fail(DIS_KEY_EXCHANGE_FAILED, "no key exchange method in common"); return; }
    if (!in_list(l[1], ln[1], HOSTKEY)) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "the client doesn't take ECDSA P-256 host keys"); return; }
    if (c2s < 0 || s2c < 0) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "no cipher in common (needs ChaCha20-Poly1305 or AES-GCM)"); return; }
    if (!in_list(l[6], ln[6], "none") || !in_list(l[7], ln[7], "none")) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "the client insists on compression"); return; }
    Ck->kex = kex_algs[k];
    Ck->c2s = cipher_algs[c2s];
    Ck->s2c = cipher_algs[s2c];
    // A guessed first packet is used only if both guesses were right
    Ck->ignore_guess = guess && !(first_len(l[0], ln[0]) == strlen(kex_names[k]) && memcmp(l[0], kex_names[k], strlen(kex_names[k])) == 0 &&
                                first_len(l[1], ln[1]) == strlen(HOSTKEY) && memcmp(l[1], HOSTKEY, strlen(HOSTKEY)) == 0);
    Ck->kexinit_recv = true;
    if (!Ck->kexed) snprintf(Lk->algs, sizeof Lk->algs, "%s, %s", kex_names[k], cipher_names[s2c]);
    if (!Ck->kexinit_sent) send_kexinit();        // the client started a new exchange
}

// One key or IV: HASH(K || H || letter || session_id), extended as needed
static void derive(const uint8_t *kmp, size_t kmp_len, const uint8_t h[32], char letter, uint8_t *out, size_t need) {
    uint8_t blk[64];
    mbedtls_sha256_context s;
    mbedtls_sha256_init(&s);
    mbedtls_sha256_starts(&s, 0);
    mbedtls_sha256_update(&s, kmp, kmp_len);
    mbedtls_sha256_update(&s, h, 32);
    mbedtls_sha256_update(&s, (const uint8_t *)&letter, 1);
    mbedtls_sha256_update(&s, Ck->session_id, 32);
    mbedtls_sha256_finish(&s, blk);
    size_t have = 32;
    while (have < need) {
        mbedtls_sha256_starts(&s, 0);
        mbedtls_sha256_update(&s, kmp, kmp_len);
        mbedtls_sha256_update(&s, h, 32);
        mbedtls_sha256_update(&s, blk, have);
        mbedtls_sha256_finish(&s, blk + have);
        have += 32;
    }
    mbedtls_sha256_free(&s);
    memcpy(out, blk, need);
    mbedtls_platform_zeroize(blk, sizeof blk);
}

static void make_dir(dir_t *d, int alg, const uint8_t *kmp, size_t kmp_len, const uint8_t h[32], char iv_letter, char key_letter) {
    dir_free(d);
    d->alg = alg;
    if (alg == CIPHER_CHACHA) derive(kmp, kmp_len, h, key_letter, d->key, 64);
    else {
        derive(kmp, kmp_len, h, iv_letter, d->iv, 12);
        derive(kmp, kmp_len, h, key_letter, d->key, alg == CIPHER_AES256GCM ? 32 : 16);
    }
}

static bool start_dir(dir_t *d) {
    if (d->alg == CIPHER_AES256GCM || d->alg == CIPHER_AES128GCM) {
        mbedtls_gcm_init(&d->gcm);
        d->gcm_live = true;
        if (mbedtls_gcm_setkey(&d->gcm, MBEDTLS_CIPHER_ID_AES, d->key, d->alg == CIPHER_AES256GCM ? 256 : 128) != 0) return false;
    }
    return true;
}

// The client's ephemeral key: work out the shared secret and send ours, signed
static void on_ecdh_init(const uint8_t *pay, size_t n) {
    if (Ck->ignore_guess) { Ck->ignore_guess = false; return; }
    if (!Ck->kexinit_recv || Ck->newkeys_ready) { c1_fail(DIS_PROTOCOL_ERROR, "key exchange messages out of order"); return; }
    rd_t r = { pay + 1, n - 1, false };
    size_t qc_len;
    const uint8_t *qc = rd_str(&r, &qc_len);
    if (r.bad) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged key exchange message"); return; }

    mbedtls_ecp_group g;
    mbedtls_mpi d, z;
    mbedtls_ecp_point q, qpeer;
    mbedtls_ecp_group_init(&g); mbedtls_mpi_init(&d); mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&q); mbedtls_ecp_point_init(&qpeer);
    uint8_t qs[65], kraw[32], kmp[40], h[32], dig[32];
    size_t qs_len = 0;
    int e;
    bool x = Ck->kex == KEX_X25519;
    if (x && qc_len != 32) { e = -1; goto bad_key; }
    if (!x && (qc_len != 65 || qc[0] != 4)) { e = -1; goto bad_key; }
    e = mbedtls_ecp_group_load(&g, x ? MBEDTLS_ECP_DP_CURVE25519 : MBEDTLS_ECP_DP_SECP256R1);
    if (!e) e = mbedtls_ecp_point_read_binary(&g, &qpeer, qc, qc_len);
    if (!e) e = mbedtls_ecp_check_pubkey(&g, &qpeer);
    if (e) goto bad_key;
    e = mbedtls_ecp_gen_keypair(&g, &d, &q, tls_random, NULL);
    if (!e) e = mbedtls_ecp_point_write_binary(&g, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &qs_len, qs, sizeof qs);
    if (!e) e = mbedtls_ecdh_compute_shared(&g, &z, &qpeer, &d, tls_random, NULL);
    if (!e) e = x ? mbedtls_mpi_write_binary_le(&z, kraw, 32) : mbedtls_mpi_write_binary(&z, kraw, 32);
    if (e) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "the key exchange arithmetic failed"); goto done; }
    {
        uint8_t any = 0;
        for (int i = 0; i < 32; i++) any |= kraw[i];
        if (!any) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "the client's key gives no shared secret"); goto done; }
    }
    // K as an mpint (X25519's output bytes are read as a big-endian number)
    wr_t kw = { kmp, 0, sizeof kmp, false };
    wr_mpint(&kw, kraw, 32);

    // The exchange hash
    mbedtls_sha256_context s;
    mbedtls_sha256_init(&s);
    mbedtls_sha256_starts(&s, 0);
    hash_str(&s, Ck->v_c, Ck->v_len);
    hash_str(&s, SERVER_VERSION, sizeof SERVER_VERSION - 1);
    hash_str(&s, Ck->i_c, Ck->i_c_len);
    hash_str(&s, Ck->i_s, Ck->i_s_len);
    hash_str(&s, H.host_blob, H.host_blob_len);
    hash_str(&s, qc, qc_len);
    hash_str(&s, qs, qs_len);
    mbedtls_sha256_update(&s, kmp, kw.n);
    mbedtls_sha256_finish(&s, h);
    if (!Ck->kexed) memcpy(Ck->session_id, h, 32);

    // Signed with the host key: ECDSA over SHA-256(H)
    mbedtls_sha256_starts(&s, 0);
    mbedtls_sha256_update(&s, h, 32);
    mbedtls_sha256_finish(&s, dig);
    mbedtls_sha256_free(&s);
    mbedtls_mpi sr, ss;
    mbedtls_mpi_init(&sr); mbedtls_mpi_init(&ss);
    uint8_t rb[32], sb[32], sig[100];
    e = mbedtls_ecdsa_sign(&H.host.grp, &sr, &ss, &H.host.d, dig, 32, tls_random, NULL);
    if (!e) e = mbedtls_mpi_write_binary(&sr, rb, 32);
    if (!e) e = mbedtls_mpi_write_binary(&ss, sb, 32);
    mbedtls_mpi_free(&sr); mbedtls_mpi_free(&ss);
    if (e) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "signing with the host key failed"); goto done; }
    wr_t sw = { sig, 0, sizeof sig, false };
    wr_mpint(&sw, rb, 32);
    wr_mpint(&sw, sb, 32);

    wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
    wr_u8(&w, MSG_KEX_ECDH_REPLY);
    wr_str(&w, H.host_blob, H.host_blob_len);
    wr_str(&w, qs, qs_len);
    wr_u32(&w, (uint32_t)(4 + strlen(HOSTKEY) + 4 + sw.n));
    wr_cstr(&w, HOSTKEY);
    wr_str(&w, sig, sw.n);
    send_payload(Ck->pay, w.n);

    // The new keys: ours start now, after NEWKEYS; the client's with its NEWKEYS
    make_dir(&Ck->next_tx, Ck->s2c, kmp, kw.n, h, 'B', 'D');
    make_dir(&Ck->next_rx, Ck->c2s, kmp, kw.n, h, 'A', 'C');
    uint8_t nk = MSG_NEWKEYS;
    send_payload(&nk, 1);
    dir_free(&Ck->tx);
    Ck->tx = Ck->next_tx;
    memset(&Ck->next_tx, 0, sizeof Ck->next_tx);
    if (!start_dir(&Ck->tx)) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "setting up the cipher failed"); goto done; }
    if (Ck->strict) Ck->seq_tx = 0;
    Ck->newkeys_ready = true;
    Ck->kexinit_sent = false;                 // ours is done: channel data may go again
    goto done;

bad_key:
    c1_fail(DIS_KEY_EXCHANGE_FAILED, "the client's key exchange value is invalid");
done:
    mbedtls_platform_zeroize(kraw, sizeof kraw);
    mbedtls_platform_zeroize(kmp, sizeof kmp);
    mbedtls_ecp_group_free(&g); mbedtls_mpi_free(&d); mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&q); mbedtls_ecp_point_free(&qpeer);
}

static void on_newkeys(void) {
    if (!Ck->newkeys_ready) { c1_fail(DIS_PROTOCOL_ERROR, "new keys before the key exchange"); return; }
    dir_free(&Ck->rx);
    Ck->rx = Ck->next_rx;
    memset(&Ck->next_rx, 0, sizeof Ck->next_rx);
    if (!start_dir(&Ck->rx)) { c1_fail(DIS_KEY_EXCHANGE_FAILED, "setting up the cipher failed"); return; }
    if (Ck->strict) Ck->seq_rx = 0;
    Ck->newkeys_ready = false;
    Ck->kexinit_recv = false;
    Ck->kexed = true;
}

// ---------------------------------------------------------------------------
// Core 1: signing in, and the session channel
// ---------------------------------------------------------------------------

static void send_auth_failure(void) {
    wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
    wr_u8(&w, MSG_USERAUTH_FAILURE);
    wr_cstr(&w, "password");
    wr_u8(&w, 0);
    send_payload(Ck->pay, w.n);
}

static void on_userauth(const uint8_t *pay, size_t n) {
    if (Ck->authed) return;                       // ignored once signed in
    rd_t r = { pay + 1, n - 1, false };
    size_t ul, sl, ml;
    const uint8_t *u = rd_str(&r, &ul), *svc = rd_str(&r, &sl), *m = rd_str(&r, &ml);
    if (r.bad) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged sign-in request"); return; }
    if (!str_is(svc, sl, "ssh-connection")) { c1_fail(DIS_SERVICE_NOT_AVAILABLE, "unknown service"); return; }
    if (!str_is(m, ml, "password")) { send_auth_failure(); return; }   // "none", "publickey", ...: say what works
    bool change = rd_u8(&r) != 0;
    size_t pl;
    const uint8_t *pw = rd_str(&r, &pl);
    if (r.bad || change) { send_auth_failure(); return; }
    size_t uc = ul < sizeof Lk->user - 1 ? ul : sizeof Lk->user - 1;
    for (size_t i = 0; i < uc; i++) Lk->user[i] = (u[i] >= 0x20 && u[i] < 0x7F) ? (char)u[i] : '?';
    Lk->user[uc] = '\0';
    Lk->pass_too_long = pl > PWSTORE_PASSWORD_MAX;
    size_t pc = Lk->pass_too_long ? 0 : pl;
    memcpy(Lk->pass, pw, pc);
    Lk->pass[pc] = '\0';
    Ck->auth_wait = true;
    BARRIER();
    Lk->auth_seq++;                               // core 0 checks it
}

static void auth_answered(void) {
    Ck->auth_wait = false;
    mbedtls_platform_zeroize(Lk->pass, sizeof Lk->pass);
    if (Lk->auth_ok) {
        uint8_t m = MSG_USERAUTH_SUCCESS;
        send_payload(&m, 1);
        Ck->authed = true;
        BARRIER();
        Lk->state = L_AUTHED;
    } else if (++Ck->fails >= SSH_LOGIN_TRIES) {
        c1_fail(DIS_NO_MORE_AUTH, "too many wrong passwords");
    } else {
        send_auth_failure();
    }
}

static void chan_reply(bool ok) {
    uint8_t m[5] = { ok ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE };
    put_u32(m + 1, Ck->peer_chan);
    send_payload(m, 5);
}

static void on_channel_open(const uint8_t *pay, size_t n) {
    rd_t r = { pay + 1, n - 1, false };
    size_t tl;
    const uint8_t *type = rd_str(&r, &tl);
    uint32_t sender = rd_u32(&r), window = rd_u32(&r), maxp = rd_u32(&r);
    if (r.bad) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged channel request"); return; }
    wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
    if (!str_is(type, tl, "session") || Ck->chan_open || Ck->chan_closed) {
        wr_u8(&w, MSG_CHANNEL_OPEN_FAILURE);
        wr_u32(&w, sender);
        wr_u32(&w, str_is(type, tl, "session") ? 4 : 1);    // resource shortage / administratively prohibited
        wr_cstr(&w, str_is(type, tl, "session") ? "one session at a time" : "only a console session is offered");
        wr_cstr(&w, "");
        send_payload(Ck->pay, w.n);
        return;
    }
    Ck->chan_open = true;
    Ck->peer_chan = sender;
    Ck->remote_window = window;
    Ck->remote_max = maxp;
    Ck->local_window = P_IN_BYTES;
    wr_u8(&w, MSG_CHANNEL_OPEN_CONFIRMATION);
    wr_u32(&w, sender);
    wr_u32(&w, 0);                              // our number for it
    wr_u32(&w, Ck->local_window);
    wr_u32(&w, CHAN_MAX_PACKET);                // the most data in one packet
    send_payload(Ck->pay, w.n);
}

static void on_channel_request(const uint8_t *pay, size_t n) {
    rd_t r = { pay + 1, n - 1, false };
    rd_u32(&r);
    size_t tl;
    const uint8_t *type = rd_str(&r, &tl);
    bool want = rd_u8(&r) != 0;
    if (r.bad || !Ck->chan_open) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged channel request"); return; }
    if (str_is(type, tl, "pty-req")) { if (want) chan_reply(true); return; }   // the console is the terminal
    if (str_is(type, tl, "shell") && Lk->mode == MODE_NONE) {
        if (want) chan_reply(true);
        BARRIER();
        Lk->mode = MODE_SHELL;                    // core 0 opens the console
        return;
    }
    if (str_is(type, tl, "subsystem") && Lk->mode == MODE_NONE) {
        size_t nl;
        const uint8_t *name = rd_str(&r, &nl);
        bool sftp = !r.bad && str_is(name, nl, "sftp");
        if (want) chan_reply(sftp);
        if (sftp) { BARRIER(); Lk->mode = MODE_SFTP; }  // core 0 starts the file server
        return;
    }
    // window-change, env, signal, exec, other subsystems, a second shell: not offered
    if (want) chan_reply(false);
}

static void on_channel_data(const uint8_t *pay, size_t n) {
    rd_t r = { pay + 1, n - 1, false };
    rd_u32(&r);
    size_t dl;
    const uint8_t *data = rd_str(&r, &dl);
    if (r.bad || !Ck->chan_open) { c1_fail(DIS_PROTOCOL_ERROR, "a damaged data packet"); return; }
    if (dl > Ck->local_window || dl > ring_free(&Lk->p_in)) { c1_fail(DIS_PROTOCOL_ERROR, "the client sent more than its window"); return; }
    Ck->local_window -= (uint32_t)dl;
    if (Lk->mode) ring_put(&Lk->p_in, data, (uint32_t)dl);     // before the shell starts, keys are dropped
}

static void send_chan_close(void) {
    if (!Ck->chan_open || Ck->close_sent) return;
    if (Ck->closing) {                        // ending from our side: say the "program" ended normally
        wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
        wr_u8(&w, MSG_CHANNEL_REQUEST);
        wr_u32(&w, Ck->peer_chan);
        wr_cstr(&w, "exit-status");
        wr_u8(&w, 0);
        wr_u32(&w, 0);
        send_payload(Ck->pay, w.n);
    }
    uint8_t m[5] = { MSG_CHANNEL_EOF };
    put_u32(m + 1, Ck->peer_chan);
    send_payload(m, 5);
    m[0] = MSG_CHANNEL_CLOSE;
    send_payload(m, 5);
    Ck->close_sent = true;
}

// One whole payload
static void handle(const uint8_t *pay, size_t n) {
    if (n == 0) { c1_fail(DIS_PROTOCOL_ERROR, "an empty packet"); return; }
    uint8_t m = pay[0];
    // Strict key exchange: nothing but key exchange messages until the first one ends
    bool kex_msg = m == MSG_KEXINIT || m == MSG_NEWKEYS || m == MSG_KEX_ECDH_INIT;
    if (!Ck->kexed && !kex_msg) {
        if (m == MSG_DISCONNECT) { c1_close("the client disconnected during the key exchange"); return; }
        if (Ck->strict || (m != MSG_IGNORE && m != MSG_DEBUG && m != MSG_UNIMPLEMENTED)) {
            c1_fail(DIS_PROTOCOL_ERROR, "unexpected message during the key exchange");
            return;
        }
    }
    switch (m) {
        case MSG_KEXINIT:       on_kexinit(pay, n); return;
        case MSG_KEX_ECDH_INIT: on_ecdh_init(pay, n); return;
        case MSG_NEWKEYS:       on_newkeys(); return;
        case MSG_IGNORE: case MSG_DEBUG: case MSG_UNIMPLEMENTED: return;
        case MSG_DISCONNECT: {
            rd_t r = { pay + 1, n - 1, false };
            rd_u32(&r);
            size_t dl;
            const uint8_t *d = rd_str(&r, &dl);
            char why[80];
            snprintf(why, sizeof why, "the client disconnected%s%.*s", dl ? ": " : "", (int)(dl < 60 ? dl : 60), d);
            c1_close(why);
            return;
        }
        case MSG_SERVICE_REQUEST: {
            rd_t r = { pay + 1, n - 1, false };
            size_t sl;
            const uint8_t *s = rd_str(&r, &sl);
            if (r.bad || !str_is(s, sl, "ssh-userauth")) { c1_fail(DIS_SERVICE_NOT_AVAILABLE, "unknown service"); return; }
            wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
            wr_u8(&w, MSG_SERVICE_ACCEPT);
            wr_cstr(&w, "ssh-userauth");
            send_payload(Ck->pay, w.n);
            Ck->service_ok = true;
            return;
        }
        case MSG_USERAUTH_REQUEST:
            if (!Ck->service_ok) { c1_fail(DIS_PROTOCOL_ERROR, "sign-in before asking for it"); return; }
            on_userauth(pay, n);
            return;
        default: break;
    }
    if (m >= 80 && m <= 127 && !Ck->authed) { c1_fail(DIS_PROTOCOL_ERROR, "a session request before signing in"); return; }
    switch (m) {
        case MSG_GLOBAL_REQUEST: {              // keep-alives and the like: "no"
            rd_t r = { pay + 1, n - 1, false };
            size_t nl;
            rd_str(&r, &nl);
            if (rd_u8(&r)) { uint8_t f = MSG_REQUEST_FAILURE; send_payload(&f, 1); }
            return;
        }
        case MSG_CHANNEL_OPEN:      on_channel_open(pay, n); return;
        case MSG_CHANNEL_REQUEST:   on_channel_request(pay, n); return;
        case MSG_CHANNEL_DATA:      on_channel_data(pay, n); return;
        case MSG_CHANNEL_EXTENDED_DATA: return;
        case MSG_CHANNEL_WINDOW_ADJUST: {
            rd_t r = { pay + 1, n - 1, false };
            rd_u32(&r);
            uint32_t add = rd_u32(&r);
            if (!r.bad) Ck->remote_window = (Ck->remote_window + add < Ck->remote_window) ? 0xFFFFFFFFu : Ck->remote_window + add;
            return;
        }
        case MSG_CHANNEL_EOF: Lk->eof = 1; return;     // (a console carries on until 'exit')
        case MSG_CHANNEL_CLOSE:
            send_chan_close();
            Ck->chan_closed = true;
            c1_close(Ck->closing ? Lk->close_msg : "the client closed the session");
            return;
        default: {
            uint8_t u[5] = { MSG_UNIMPLEMENTED };
            put_u32(u + 1, Ck->in_seq);
            send_payload(u, 5);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Core 1: each turn
// ---------------------------------------------------------------------------

static bool c1_live(void) { return Lk->state == L_HANDSHAKE || Lk->state == L_AUTHED; }

// Console output can go out: signed in, the shell running, no key exchange in the way
static bool can_send_data(void) {
    return Ck->authed && Ck->chan_open && !Ck->close_sent && Lk->mode && !Ck->kexinit_sent && !Ck->newkeys_ready && Ck->remote_window > 0;
}

static uint32_t window_owed(void) {
    uint32_t used = ring_used(&Lk->p_in);
    uint32_t room = P_IN_BYTES - used;
    return room > Ck->local_window ? room - Ck->local_window : 0;
}

static bool one_has_work(void) {
    if (Lk->ready_gen != Lk->gen) return true;
    if (!c1_live()) return false;
    if (Lk->want == WANT_CLOSE && !Ck->closing) return true;
    if (Ck->auth_wait) return Lk->auth_done == Lk->auth_seq;
    if (ring_used(&Lk->c_in)) return true;
    if (can_send_data() && ring_used(&Lk->p_out)) return true;
    if (Ck->chan_open && window_owed() >= P_IN_BYTES / 2) return true;
    return false;
}

static void read_version(void) {
    uint8_t c;
    while (!Ck->got_version && ring_get(&Lk->c_in, &c, 1)) {
        if (c == '\n') {
            if (Ck->v_len && Ck->v_c[Ck->v_len - 1] == '\r') Ck->v_len--;
            Ck->v_c[Ck->v_len] = '\0';
            if (strncmp(Ck->v_c, "SSH-", 4) != 0) { c1_fail(0, "not an SSH client"); return; }  // a client speaks first with its version
            if (strncmp(Ck->v_c, "SSH-2.0-", 8) != 0 && strncmp(Ck->v_c, "SSH-1.99-", 9) != 0) {
                c1_fail(DIS_PROTOCOL_ERROR, "the client doesn't speak SSH 2");
                return;
            }
            Ck->got_version = true;
            snprintf(Lk->client, sizeof Lk->client, "%s", Ck->v_c + (Ck->v_c[4] == '2' ? 8 : 9));
            return;
        }
        if (Ck->v_len >= sizeof Ck->v_c - 1 || (Ck->v_len < 4 && c != "SSH-"[Ck->v_len])) { c1_fail(0, "not an SSH client"); return; }
        Ck->v_c[Ck->v_len++] = (char)c;
    }
}

static void one_step(void) {
    uint32_t g = Lk->gen;
    BARRIER();
    if (Lk->ready_gen != g) {                 // a new connection, or the old one dropped
        conn_reset();
        Lk->c_in.head = Lk->c_in.tail = Lk->c_out.head = Lk->c_out.tail = 0;
        Lk->p_in.head = Lk->p_in.tail = Lk->p_out.head = Lk->p_out.tail = 0;
        Lk->mode = 0;
        Lk->eof = 0;
        Lk->client[0] = Lk->algs[0] = Lk->why[0] = '\0';
        Lk->auth_seq = Lk->auth_done;
        Lk->state = L_IDLE;
        if (Lk->want == WANT_RUN && H.host_ok) {
            static const char v[] = SERVER_VERSION "\r\n";
            ring_put(&Lk->c_out, (const uint8_t *)v, sizeof v - 1);
            send_kexinit();
            Lk->state = L_HANDSHAKE;
        }
        BARRIER();
        Lk->ready_gen = g;
        return;
    }
    if (!c1_live()) return;

    if (Ck->auth_wait) {
        if (Lk->auth_done != Lk->auth_seq) return;
        BARRIER();
        if (ring_free(&Lk->c_out) < REPLY_ROOM) return;
        auth_answered();
        if (!c1_live()) return;
    }

    absolute_time_t slice = make_timeout_time_us(SLICE_US);
    if (!Ck->got_version) {
        read_version();
        if (!Ck->got_version) return;
    }
    // In: whole packets, while there's room for whatever they need sent back
    while (c1_live() && !Ck->auth_wait && ring_free(&Lk->c_out) >= REPLY_ROOM && !time_reached(slice)) {
        const uint8_t *pay;
        size_t n;
        int got = recv_packet(&pay, &n);
        if (got <= 0) break;
        handle(pay, n);
    }
    if (!c1_live()) return;

    // The client may send more once the console has taken its keys
    uint32_t owed = window_owed();
    if (Ck->chan_open && !Ck->close_sent && owed >= P_IN_BYTES / 2 && !Ck->kexinit_sent && !Ck->newkeys_ready) {
        uint8_t m[9] = { MSG_CHANNEL_WINDOW_ADJUST };
        put_u32(m + 1, Ck->peer_chan);
        put_u32(m + 5, owed);
        if (send_payload(m, 9)) Ck->local_window += owed;
    }

    // Out: the console's output, as far as the client's window allows
    while (can_send_data() && ring_used(&Lk->p_out) && ring_free(&Lk->c_out) >= DATA_CHUNK + 64 && !time_reached(slice)) {
        uint32_t k = ring_used(&Lk->p_out);
        if (k > Ck->remote_window) k = Ck->remote_window;
        if (Ck->remote_max > 64 && k > Ck->remote_max - 32) k = Ck->remote_max - 32;
        if (k > DATA_CHUNK - 16) k = DATA_CHUNK - 16;
        wr_t w = { Ck->pay, 0, sizeof Ck->pay, false };
        wr_u8(&w, MSG_CHANNEL_DATA);
        wr_u32(&w, Ck->peer_chan);
        wr_u32(&w, k);
        ring_peek(&Lk->p_out, dbuf, k);
        wr_bytes(&w, dbuf, k);
        if (!send_payload(Ck->pay, w.n)) break;
        ring_skip(&Lk->p_out, k);
        Ck->remote_window -= k;
    }
    // Core 0 is ending it: once the last output has gone (and no key exchange
    // is under way), close the channel and let the client close the
    // connection when it has shown everything. (A DISCONNECT straight away
    // would make OpenSSH drop output it hasn't printed yet.)
    if (Lk->want == WANT_CLOSE && !Ck->closing && c1_live() && ring_free(&Lk->c_out) >= REPLY_ROOM) {
        bool mid_kex = Ck->kexinit_sent || Ck->newkeys_ready || Ck->kexinit_recv;
        bool channel = Ck->authed && Ck->chan_open && !Ck->close_sent;
        if (channel && Lk->mode && (ring_used(&Lk->p_out) || mid_kex)) return;    // not yet (core 0 has a time limit)
        if (!Ck->kexed || mid_kex) { c1_close(Lk->close_msg); return; }
        if (channel) {
            Ck->closing = true;
            send_chan_close();
        } else {
            send_disconnect(DIS_BY_APPLICATION, Lk->close_msg);
            c1_close(Lk->close_msg);
        }
    }
}

static bool c1_has_work(void) {
    for (int i = 0; i < SSH_CONNS; i++) {
        Lk = &links[i];
        Ck = &conns[i];
        if (one_has_work()) return true;
    }
    return false;
}

static void c1_step(void) {
    for (int i = 0; i < SSH_CONNS; i++) {
        Lk = &links[i];
        Ck = &conns[i];
        one_step();
    }
}

// ---------------------------------------------------------------------------
// Core 1 jobs: the host key
// ---------------------------------------------------------------------------

static int job_key(void) {
    int r = tls_core1_setup();
    if (r) { snprintf(K.msg, sizeof K.msg, "core 1's set-up failed (-0x%04X)", (unsigned)-r); return r; }
    K.made = false;
    if (H.host_ok) { mbedtls_ecp_keypair_free(&H.host); H.host_ok = false; }
    mbedtls_ecp_keypair_init(&H.host);
    if (K.have) {
        r = mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, &H.host, K.d, 32);
        if (!r) r = mbedtls_ecp_keypair_calc_public(&H.host, tls_random, NULL);
    } else {
        size_t n = 0;
        r = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, &H.host, tls_random, NULL);
        if (!r) r = mbedtls_ecp_write_key_ext(&H.host, &n, K.d, 32);
        if (!r && n != 32) r = MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
        K.made = r == 0;
    }
    uint8_t q[65];
    size_t ql = 0;
    if (!r) r = mbedtls_ecp_point_write_binary(&H.host.grp, &H.host.Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &ql, q, sizeof q);
    if (r) {
        snprintf(K.msg, sizeof K.msg, "%s the host key failed (-0x%04X)", K.have ? "reading" : "making", (unsigned)-r);
        mbedtls_ecp_keypair_free(&H.host);
        return r;
    }
    wr_t w = { H.host_blob, 0, sizeof H.host_blob, false };
    wr_cstr(&w, HOSTKEY);
    wr_cstr(&w, "nistp256");
    wr_str(&w, q, ql);
    H.host_blob_len = w.n;
    H.host_ok = true;
    // The fingerprint, as OpenSSH shows it: SHA256:base64 without the padding
    uint8_t h[32];
    mbedtls_sha256(H.host_blob, H.host_blob_len, h, 0);
    char b64[48];
    size_t bl = 0;
    mbedtls_base64_encode((unsigned char *)b64, sizeof b64, &bl, h, 32);
    while (bl && b64[bl - 1] == '=') bl--;
    b64[bl] = '\0';
    snprintf(K.fp, sizeof K.fp, "SHA256:%s", b64);
    return 0;
}

static int job_forget(void) {
    if (H.host_ok) { mbedtls_ecp_keypair_free(&H.host); H.host_ok = false; }
    for (int i = 0; i < SSH_CONNS; i++) { Ck = &conns[i]; conn_reset(); }
    return 0;
}

// ---------------------------------------------------------------------------
// Core 0: the host key record ("SK", version 1, curve 1 = P-256, 32 bytes, check)
// ---------------------------------------------------------------------------

#define KEY_REC_LEN 37

static uint8_t rec_check(const uint8_t *r) {
    uint8_t c = 0x5A;
    for (int i = 0; i < KEY_REC_LEN - 1; i++) c ^= r[i];
    return c;
}

static bool key_read(uint8_t d[32]) {
    uint8_t r[KEY_REC_LEN];
    bool ok = eeprom_present() && eeprom_read(SSH_KEY_ADDR, r, sizeof r) &&
              r[0] == 'S' && r[1] == 'K' && r[2] == 1 && r[3] == 1 && r[KEY_REC_LEN - 1] == rec_check(r);
    if (ok) memcpy(d, r + 4, 32);
    memset(r, 0, sizeof r);
    return ok;
}

static bool key_write(const uint8_t d[32]) {
    uint8_t r[KEY_REC_LEN] = { 'S', 'K', 1, 1 }, back[KEY_REC_LEN];
    memcpy(r + 4, d, 32);
    r[KEY_REC_LEN - 1] = rec_check(r);
    bool ok = eeprom_present() && eeprom_write(SSH_KEY_ADDR, r, sizeof r) &&
              eeprom_read(SSH_KEY_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
    memset(r, 0, sizeof r);
    memset(back, 0, sizeof back);
    return ok;
}

// ---------------------------------------------------------------------------
// Core 0: the connections
// ---------------------------------------------------------------------------

typedef enum { ST_LISTEN, ST_CONNECTED, ST_OPEN, ST_CLOSING } cstate_t;

typedef struct {
    int      sock;
    link_t  *l;
    cstate_t st;
    uint8_t  peer_ip[4];
    absolute_time_t last_input, connected_at, stall_since, closing_since;
    bool     stalled, logged_in, logout_wanted;
    bool     after_cr;                      // Enter as CR LF: the LF is dropped
    bool     sftp;                          // the file server is running on it
    int      wrong;                         // wrong passwords on this connection
    char     close_why[96];
    char     summary[80];                   // what SFTP did, for the goodbye message
} sess_t;

static const int ssh_socks[SSH_CONNS] = SSH_SOCKET_LIST;
static sess_t   S[SSH_CONNS];
static bool     server_on;
static int      console_owner = -1;         // the connection whose shell is the console
static absolute_time_t next_poll;
static critical_section_t out_lock;
static bool     lock_ready;
static char     fingerprint[64];
static pwstore_t pw = { .name = "SSH", .tag = { 'S', 'P' }, .addr = SSH_EEPROM_ADDR };

static int idx(const sess_t *s) { return (int)(s - S); }

static const char *peer_text(const sess_t *s) {
    static char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", s->peer_ip[0], s->peer_ip[1], s->peer_ip[2], s->peer_ip[3]);
    return text;
}

static const char *who(const sess_t *s) {
    static char text[56];
    if (s->l->user[0]) snprintf(text, sizeof text, "%s@%s", s->l->user, peer_text(s));
    else snprintf(text, sizeof text, "%s", peer_text(s));
    return text;
}

static bool can_use_bus(void) {
    return get_core_num() == 0 && __get_current_exception() == 0 && !spibus_busy();
}

static bool ours(const sess_t *s) { return rings_made && s->l->ready_gen == s->l->gen; }

// Encrypted bytes between the socket and core 1
static void pump(sess_t *s) {
    if (!ours(s)) return;
    link_t *l = s->l;
    for (int k = 0; k < 4; k++) {
        size_t avail = w5500_tcp_available(s->sock);
        uint32_t room;
        uint8_t *p = ring_write_span(&l->c_in, &room);
        if (!avail || !room) break;
        size_t got = w5500_tcp_recv(s->sock, p, avail < room ? avail : room);
        if (!got) break;
        ring_wrote(&l->c_in, (uint32_t)got);
        s->last_input = get_absolute_time();
    }
    for (int k = 0; k < 4; k++) {
        uint32_t n;
        uint8_t *p = ring_read_span(&l->c_out, &n);
        if (!n) break;
        size_t took = w5500_tcp_send(s->sock, p, n);
        if (!took) break;
        ring_skip(&l->c_out, (uint32_t)took);
    }
}

// stdio driver: everything printed for the SSH console session
static void ssh_out_chars(const char *buf, int len) {
    int o = console_owner;
    if (o < 0 || S[o].st != ST_OPEN || S[o].sftp || !lock_ready) return;
    sess_t *s = &S[o];
    critical_section_enter_blocking(&out_lock);
    uint32_t took = ring_put(&s->l->p_out, (const uint8_t *)buf, (uint32_t)len);
    critical_section_exit(&out_lock);
    if (took < (uint32_t)len && can_use_bus()) {
        // Full: let core 1 and the network catch up for a moment, so long
        // listings aren't cut (if the client has stopped reading, text is lost
        // rather than hanging the console)
        absolute_time_t limit = make_timeout_time_ms(400);
        while (took < (uint32_t)len && !time_reached(limit)) {
            if (w5500_socket_status(s->sock) != W5500_SOCK_ESTABLISHED) break;
            pump(s);
            critical_section_enter_blocking(&out_lock);
            took += ring_put(&s->l->p_out, (const uint8_t *)buf + took, (uint32_t)len - took);
            critical_section_exit(&out_lock);
        }
    } else if (memchr(buf, '\n', (size_t)len) && can_use_bus()) {
        pump(s);
    }
}

// Text straight to a client's terminal (not through the console)
static void say(sess_t *s, const char *text) {
    if (!lock_ready || !ours(s) || s->sftp || s->l->mode != MODE_SHELL) return;
    critical_section_enter_blocking(&out_lock);
    ring_put(&s->l->p_out, (const uint8_t *)text, (uint32_t)strlen(text));
    critical_section_exit(&out_lock);
}

static stdio_driver_t ssh_driver = {
    .out_chars = ssh_out_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = true,                   // the client's terminal wants CR LF
#endif
};

// The SFTP server's view of a connection's plain-side rings
static uint32_t io_avail(void *c) { return ring_used(&((link_t *)c)->p_in); }
static uint32_t io_peek(void *c, uint8_t *d, uint32_t n) { return ring_peek(&((link_t *)c)->p_in, d, n); }
static void     io_skip(void *c, uint32_t n) { ring_skip(&((link_t *)c)->p_in, n); }
static uint32_t io_room(void *c) { return ring_free(&((link_t *)c)->p_out); }
static void     io_put(void *c, const uint8_t *d, uint32_t n) { ring_put(&((link_t *)c)->p_out, d, n); }

static void start_listening(sess_t *s) {
    if (w5500_present() && w5500_tcp_listen(s->sock, SSH_PORT)) s->st = ST_LISTEN;
}

static void on_connect(sess_t *s) {
    w5500_tcp_peer(s->sock, s->peer_ip, NULL);
    s->l->user[0] = '\0';
    s->wrong = 0;
    s->stalled = s->logged_in = s->logout_wanted = s->after_cr = s->sftp = false;
    s->close_why[0] = s->summary[0] = '\0';
    s->connected_at = s->last_input = get_absolute_time();
    s->l->want = WANT_RUN;
    BARRIER();
    s->l->gen++;                            // core 1 sets it up and says hello
    s->st = ST_CONNECTED;
    console_notify("SSH: %s connecting\n", peer_text(s));
}

// The console or the file server stops (the connection may still be closing)
static void finish_use(sess_t *s) {
    if (console_owner == idx(s)) {
        console_owner = -1;
        console_session_close(CONSOLE_TELNET);
    }
    if (s->sftp) {
        sftp_end(idx(s), s->summary, sizeof s->summary);
        s->sftp = false;
    }
}

static void drop_client(sess_t *s, const char *why) {
    finish_use(s);
    s->st = ST_LISTEN;
    s->l->want = WANT_IDLE;
    BARRIER();
    s->l->gen++;                            // core 1 forgets it
    w5500_tcp_disconnect(s->sock);
    bool has_why = why && *why;
    console_notify("SSH: %s disconnected%s%s%s%s%s\n", who(s), has_why ? ": " : "", has_why ? why : "",
                   s->summary[0] ? " (SFTP: " : "", s->summary, s->summary[0] ? ")" : "");
    start_listening(s);
}

// End it politely: core 1 sends what's left and a goodbye, then the socket closes
static void close_client(sess_t *s, const char *why) {
    if (s->st != ST_CONNECTED && s->st != ST_OPEN) return;
    snprintf(s->l->close_msg, sizeof s->l->close_msg, "%s", why);
    snprintf(s->close_why, sizeof s->close_why, "%s", why);
    BARRIER();
    s->l->want = WANT_CLOSE;
    s->closing_since = get_absolute_time();
    finish_use(s);
    s->st = ST_CLOSING;
}

static void check_password(sess_t *s) {
    link_t *l = s->l;
    uint32_t seq = l->auth_seq;
    BARRIER();
    bool ok = !l->pass_too_long && pwstore_check(&pw, l->pass);
    memset(l->pass, 0, sizeof l->pass);
    if (ok) {
        s->logged_in = true;
        console_notify("SSH: %s logged in (%s; %s)\n", who(s), l->client, l->algs);
        seclog(SEC_SIGNIN, "SSH: %s logged in (%s; %s)", who(s), l->client, l->algs);
    } else {
        s->wrong++;
        console_notify(ANSI_YELLOW "SSH: %s gave a wrong password (attempt %d of %d)" ANSI_RESET "\n", who(s), s->wrong, SSH_LOGIN_TRIES);
        seclog(SEC_FAIL, "SSH: %s gave a wrong password (attempt %d of %d)", who(s), s->wrong, SSH_LOGIN_TRIES);
    }
    l->auth_ok = ok;
    BARRIER();
    l->auth_done = seq;
}

// The client asked for a console or the file server
static void start_use(sess_t *s) {
    link_t *l = s->l;
    if (l->mode == MODE_SHELL) {
        if (console_owner >= 0 || console_session_closing(CONSOLE_TELNET)) {
            char m[140];
            snprintf(m, sizeof m, "\r\nThe console is in use by another SSH connection%s%s.\r\n"
                                  "Sign out there first (or 'ssh kick' on the board).\r\n",
                     console_owner >= 0 ? " from " : "", console_owner >= 0 ? who(&S[console_owner]) : "");
            if (lock_ready) {
                critical_section_enter_blocking(&out_lock);
                ring_put(&l->p_out, (const uint8_t *)m, (uint32_t)strlen(m));
                critical_section_exit(&out_lock);
            }
            close_client(s, "the console is in use by another connection");
            return;
        }
        s->st = ST_OPEN;
        console_owner = idx(s);
        console_session_open(CONSOLE_TELNET, &ssh_driver);
    } else {
        s->st = ST_OPEN;
        s->sftp = true;
        sftp_begin(idx(s), who(s));
        console_notify("SSH: %s started file transfer (SFTP)\n", who(s));
    }
}

// One connection's turn. True if it has more to do right away.
static bool task_one(sess_t *s) {
    uint8_t st = w5500_socket_status(s->sock);
    if (s->st == ST_LISTEN) {
        if (st == W5500_SOCK_ESTABLISHED) on_connect(s);
        else if (st != W5500_SOCK_LISTEN) start_listening(s);
        return false;
    }
    if (st != W5500_SOCK_ESTABLISHED && st != W5500_SOCK_CLOSE_WAIT) {
        drop_client(s, s->st == ST_CLOSING ? s->close_why : "connection lost");
        return false;
    }
    pump(s);
    if (!ours(s)) return false;             // core 1 hasn't set it up yet
    link_t *l = s->l;
    uint8_t ls = l->state;
    BARRIER();
    absolute_time_t now = get_absolute_time();

    if (s->st == ST_CLOSING) {
        int64_t waited = absolute_time_diff_us(s->closing_since, now);
        if (ls == L_CLOSED || ls == L_FAILED) {
            if (ring_used(&l->c_out) == 0 || waited > CLOSE_WAIT_MS * 1000LL) drop_client(s, s->close_why);
        } else if (waited > 3 * CLOSE_WAIT_MS * 1000LL) {
            drop_client(s, s->close_why);
        }
        return false;
    }
    if (ls == L_CLOSED || ls == L_FAILED) {
        // Core 1 has ended it (the client left, or something failed): let its
        // last words go out, then close
        snprintf(s->close_why, sizeof s->close_why, "%s", l->why);
        if (ls == L_FAILED && !s->logged_in && strstr(l->why, "password") == NULL && strcmp(l->why, "not an SSH client") != 0)
            seclog(SEC_FAIL, "SSH: %s failed before signing in: %s", who(s), l->why);
        finish_use(s);
        s->closing_since = now;
        s->st = ST_CLOSING;
        return false;
    }
    if (st == W5500_SOCK_CLOSE_WAIT && ring_used(&l->c_in) == 0) { drop_client(s, NULL); return false; }

    if (l->auth_seq != l->auth_done) check_password(s);
    if (s->st == ST_CONNECTED && ls == L_AUTHED && l->mode != MODE_NONE) start_use(s);

    bool more = false;
    if (s->st == ST_OPEN && !s->sftp) {     // the console: keys in
        uint8_t k[64];
        int room = console_session_input_room(CONSOLE_TELNET);
        while (room > 0) {
            uint32_t n = ring_get(&l->p_in, k, room < (int)sizeof k ? (uint32_t)room : sizeof k);
            if (!n) break;
            for (uint32_t i = 0; i < n; i++) {
                // Enter: CR from a terminal, LF from a pipe or a paste, or CR LF: one CR
                uint8_t c = k[i];
                bool was_cr = s->after_cr;
                s->after_cr = c == '\r';
                if (c == '\n') { if (was_cr) continue; c = '\r'; }
                console_session_input(CONSOLE_TELNET, c);
            }
            room -= (int)n;
        }
        if (s->logout_wanted) { close_client(s, "signed out"); return false; }
    } else if (s->st == ST_OPEN && s->sftp) {   // the file server: a few pieces, then let others have a turn
        sftp_io_t io = { l, io_avail, io_peek, io_skip, io_room, io_put };
        absolute_time_t budget = make_timeout_time_us(SFTP_SLICE_US);
        bool fatal = false;
        while (sftp_step(idx(s), &io, &fatal)) {
            more = true;
            pump(s);
            if (time_reached(budget)) break;
        }
        if (fatal) { close_client(s, "a damaged file transfer request"); return false; }
        if (more) s->last_input = get_absolute_time();  // a long transfer isn't idle
        else if (l->eof && ring_used(&l->p_in) == 0) { close_client(s, "file transfer finished"); return false; }
    }

    if (!s->logged_in && absolute_time_diff_us(s->connected_at, now) > SSH_LOGIN_SECONDS * 1000000LL) {
        close_client(s, "didn't sign in in time");
        return false;
    }
    if (ring_used(&l->c_out)) {
        if (!s->stalled) { s->stalled = true; s->stall_since = now; }
        else if (absolute_time_diff_us(s->stall_since, now) > STALL_MS * 1000LL) { drop_client(s, "not responding"); return false; }
    } else s->stalled = false;
    if (absolute_time_diff_us(s->last_input, now) > SSH_IDLE_MINUTES * 60LL * 1000000LL) {
        say(s, "\r\nIdle too long: disconnecting.\r\n");
        close_client(s, "idle");
    }
    return more;
}

void sshd_task(void) {
    static bool busy = false;
    if (!server_on || busy || !can_use_bus()) return;
    if (!time_reached(next_poll)) return;
    busy = true;
    bool active = false, more = false;
    for (int i = 0; i < SSH_CONNS; i++) {
        sess_t *s = &S[i];
        if (task_one(s)) more = true;
        if (s->st != ST_LISTEN) active = true;
    }
    next_poll = more ? get_absolute_time() : active ? make_timeout_time_us(POLL_ACTIVE_US) : make_timeout_time_ms(POLL_IDLE_MS);
    busy = false;
}

// ---------------------------------------------------------------------------
// Core 0: the console
// ---------------------------------------------------------------------------

static void make_rings(void) {
    if (rings_made) return;
    for (int i = 0; i < SSH_CONNS; i++) {
        link_t *l = &links[i];
        uint8_t *m = ring_mem[i];
        l->c_in  = (ring_t){ m, C_IN_BYTES, 0, 0 };   m += C_IN_BYTES;
        l->c_out = (ring_t){ m, C_OUT_BYTES, 0, 0 };  m += C_OUT_BYTES;
        l->p_in  = (ring_t){ m, P_IN_BYTES, 0, 0 };   m += P_IN_BYTES;
        l->p_out = (ring_t){ m, P_OUT_BYTES, 0, 0 };
        l->gen = l->ready_gen = 0;
        l->want = WANT_IDLE;
        l->state = L_IDLE;
        l->mode = MODE_NONE;
        l->auth_seq = l->auth_done = 0;
        l->user[0] = '\0';
        memset(&conns[i], 0, sizeof conns[i]);
        S[i].sock = ssh_socks[i];
        S[i].l = l;
        S[i].st = ST_LISTEN;
    }
    memset(&H, 0, sizeof H);
    rings_made = true;
}

// Load the host key on core 1, making one if there's none. False (with the
// reason printed) if it can't be had.
static bool host_key_ready(bool force_new) {
    K.have = !force_new && key_read(K.d);
    bool stored_but_bad = false;
    if (!K.have && !force_new) {
        uint8_t r[2];
        stored_but_bad = eeprom_present() && eeprom_read(SSH_KEY_ADDR, r, 2) && r[0] == 'S' && r[1] == 'K';
    }
    if (!K.have) printf("Making the SSH host key (ECDSA P-256, on core 1)...\n");
    K.msg[0] = '\0';
    int r = tls_core1_job(job_key);
    if (r != 0) {
        printf(ANSI_RED "SSH: %s" ANSI_RESET "\n", K.msg[0] ? K.msg : tls_job_error());
        memset(K.d, 0, sizeof K.d);
        return false;
    }
    if (K.made && !key_write(K.d)) {
        printf(ANSI_RED "SSH: the host key couldn't be stored in the EEPROM" ANSI_RESET "\n");
        memset(K.d, 0, sizeof K.d);
        tls_core1_job(job_forget);
        return false;
    }
    memset(K.d, 0, sizeof K.d);
    snprintf(fingerprint, sizeof fingerprint, "%s", K.fp);
    if (K.made) {
        if (stored_but_bad) printf(ANSI_YELLOW "The stored host key was damaged: a new one was made" ANSI_RESET "\n");
        seclog(SEC_CHANGE, "SSH: new host key, %s", fingerprint);
    }
    return true;
}

// Close every connection politely, waiting a moment for the goodbyes
static void close_all(const char *why, const char *say_text) {
    for (int i = 0; i < SSH_CONNS; i++) {
        sess_t *s = &S[i];
        if (s->st == ST_CONNECTED || s->st == ST_OPEN) {
            if (say_text) say(s, say_text);
            close_client(s, why);
        }
    }
    absolute_time_t limit = make_timeout_time_ms(3 * CLOSE_WAIT_MS);
    for (;;) {
        bool closing = false;
        for (int i = 0; i < SSH_CONNS; i++) {
            if (S[i].st == ST_CLOSING) { closing = true; task_one(&S[i]); }
        }
        if (!closing || time_reached(limit)) break;
        sleep_ms(1);
    }
    for (int i = 0; i < SSH_CONNS; i++)
        if (S[i].st != ST_LISTEN) drop_client(&S[i], why);
}

static void turn_on(void) {
    if (!SSH_PSRAM_READY()) {
        printf(ANSI_RED "SSH not started: it keeps its buffers in PSRAM, which wasn't found" ANSI_RESET "\n");
        return;
    }
    if (server_on) {
        printf("SSH server is already on, port %d\n", SSH_PORT);
        return;
    }
    pwstore_load(&pw);
    if (!pwhash_selftest()) { printf(ANSI_RED "SSH not started: the password hashing self-test failed" ANSI_RESET "\n"); return; }
    if (!pw.set) {
        printf(ANSI_YELLOW "SSH not started: it needs a password." ANSI_RESET "\nSet one with 'ssh passwd', then 'ssh on'.\n");
        return;
    }
    if (!eeprom_present()) { printf(ANSI_RED "SSH not started: no EEPROM for the host key" ANSI_RESET "\n"); return; }
    if (!lock_ready) {
        critical_section_init(&out_lock);
        lock_ready = true;
    }
    make_rings();
    if (!host_key_ready(false)) return;
    if (telnetd_running()) {
        telnetd_stop("SSH has taken over the network console");
        printf("Telnet turned off: SSH and telnet share a network socket.\n");
    }
    tls_core1_worker(c1_has_work, c1_step);
    console_set_input_poll(sshd_task);      // keys arrive even while a command is busy printing
    server_on = true;
    console_owner = -1;
    next_poll = get_absolute_time();
    for (int i = 0; i < SSH_CONNS; i++) start_listening(&S[i]);
    seclog(SEC_CHANGE, "SSH server on");
    printf("SSH server on, port %d%s: the console and file transfer (SFTP)\n", SSH_PORT,
           w5500_present() ? "" : " (no W5500 found yet)");
    printf("Host key: ECDSA P-256, %s\n", fingerprint);
    printf("Connect with: ssh USER@ADDRESS, or sftp / scp / WinSCP / FileZilla for\n"
           "files (any user name; 'net' shows the address)\n");
}

static void turn_off(void) {
    if (!server_on) { printf("SSH server is off\n"); return; }
    close_all("server turned off", "\r\nSSH server turned off.\r\n");
    tls_core1_worker(NULL, NULL);
    for (int i = 0; i < SSH_CONNS; i++) {
        links[i].want = WANT_IDLE;
        BARRIER();
        links[i].gen++;
        w5500_socket_close(S[i].sock);
    }
    server_on = false;
    console_owner = -1;
    printf("SSH server off\n");
    seclog(SEC_CHANGE, "SSH server off");
}

static void status(void) {
    pwstore_load(&pw);
    if (!server_on) printf("SSH server   : off ('ssh on' starts it)\n");
    else printf("SSH server   : " ANSI_BGREEN "on" ANSI_RESET ", port %d%s\n", SSH_PORT, net_ready() ? "" : " (the network has no address yet)");
    for (int i = 0; server_on && i < SSH_CONNS; i++) {
        sess_t *s = &S[i];
        printf("Connection %d : socket %d, ", i + 1, s->sock);
        switch (s->st) {
            case ST_LISTEN:    printf("waiting for a client\n"); break;
            case ST_CONNECTED: printf("%s is signing in\n", who(s)); break;
            case ST_CLOSING:   printf("%s is disconnecting\n", who(s)); break;
            case ST_OPEN:
                printf("%s, %s\n", who(s), s->sftp ? "file transfer (SFTP)" : "the console");
                printf("               %s; %s\n", s->l->client, s->l->algs);
                break;
        }
    }
    if (fingerprint[0]) printf("Host key     : ECDSA P-256, %s\n", fingerprint);
    else {
        uint8_t d[32];
        bool have = key_read(d);
        memset(d, 0, sizeof d);
        printf("Host key     : %s\n", have ? "in the EEPROM ('ssh on' shows its fingerprint)" : "none yet ('ssh on' makes one)");
    }
    if (!pwhash_selftest()) printf("Password     : " ANSI_RED "hashing self-test failed" ANSI_RESET " (SSH can't be used)\n");
    else if (pw.set) printf("Password     : set (salted hash, %lu iterations)\n", (unsigned long)pw.iterations);
    else printf("Password     : " ANSI_YELLOW "none" ANSI_RESET ": SSH won't start until 'ssh passwd' sets one\n");
    printf("Clients      : two connections (one of them can be the console); %d\n"
           "               tries at the password; dropped after %d idle minutes\n", SSH_LOGIN_TRIES, SSH_IDLE_MINUTES);
    printf("Files        : SFTP reaches the whole SD card\n");
    printf("Sockets      : W5500 sockets 3 (shared with telnet: one or the other) and 2\n");
}

static bool confirm(const char *question) {
    printf("%s (y/n)? ", question);
    fflush(stdout);
    int c;
    do { c = console_raw_getc(-1); } while (c != 'y' && c != 'Y' && c != 'n' && c != 'N' && c != 3 && c != '\r' && c >= 0);
    bool yes = c == 'y' || c == 'Y';
    printf("%s\n", yes ? "y" : "n");
    return yes;
}

static void new_key(void) {
    uint8_t d[32];
    bool have = key_read(d);
    memset(d, 0, sizeof d);
    if (have && !confirm("Replace the host key? Every PC that knows the old one will refuse")) return;
    if (server_on && console_current_session() == CONSOLE_TELNET && console_owner >= 0) {
        printf("Run it from another console: this SSH session would be cut off.\n");
        return;
    }
    if (server_on) {
        close_all("the host key is being replaced", "\r\nThe board's host key is being replaced.\r\n");
        tls_core1_worker(NULL, NULL);
    }
    make_rings();
    bool ok = host_key_ready(true);
    if (server_on) tls_core1_worker(c1_has_work, c1_step);
    if (!ok) return;
    printf("New host key: ECDSA P-256, %s\n", fingerprint);
    printf("A PC that connected before will refuse until its old entry is removed:\n"
           "  ssh-keygen -R ADDRESS\n");
}

static void kick(void) {
    bool any = false;
    for (int i = 0; i < SSH_CONNS; i++) {
        sess_t *s = &S[i];
        if (s->st != ST_CONNECTED && s->st != ST_OPEN) continue;
        any = true;
        if (console_owner == i && console_current_session() == CONSOLE_TELNET) { s->logout_wanted = true; continue; }
        say(s, "\r\nDisconnected by the console.\r\n");
        close_client(s, "disconnected by the console");
    }
    if (!any) printf("No client is connected\n");
}

static void usage(void) {
    printf("Usage: ssh               status, and the host key's fingerprint\n");
    printf("       ssh on            start the server on port %d (needs a password);\n", SSH_PORT);
    printf("                         put it in \\AUTOEXEC.BAT to start it at power-on\n");
    printf("       ssh off           stop it (connected clients are disconnected)\n");
    printf("       ssh kick          disconnect the clients\n");
    printf("       ssh passwd [N]    set or remove the password, kept as a salted hash\n");
    printf("                         in the EEPROM; N = hash iterations (default %d)\n", PWSTORE_ITERATIONS);
    printf("       ssh newkey        make a new host key\n");
    printf("Two connections at a time: the console on one, file transfer (SFTP: sftp,\n");
    printf("scp, WinSCP, FileZilla) on the other, or files on both. SFTP reaches the\n");
    printf("whole SD card. In an SSH (or telnet) session, 'exit' signs out. SSH and\n");
    printf("telnet share a network socket, so only one of them can be on.\n");
}

bool sshd_running(void) { return server_on; }

uint32_t sshd_iterations(void) {
    pwstore_load(&pw);
    return pw.set ? pw.iterations : 0;
}

const char *sshd_fingerprint(void) { return fingerprint; }

const char *sshd_socket_use(int sock) {
    if (!server_on || !rings_made) return NULL;
    for (int i = 0; i < SSH_CONNS; i++) {
        if (S[i].sock != sock) continue;
        if (S[i].st == ST_OPEN) return S[i].sftp ? "SSH SFTP" : "SSH shell";
        return "SSH";
    }
    return NULL;
}

// shredx's Settings: set or ("") remove the password; no password, no SSH
int sshd_set_password(const char *text, char *msg, size_t n) {
    int r = pwstore_set(&pw, text, msg, n);
    if (r == PWSTORE_REMOVED && server_on) turn_off();
    return r;
}

bool sshd_handle(const char *line) {
    if (strcmp(line, "exit") == 0 || strcmp(line, "logout") == 0) {
        if (console_current_session() != CONSOLE_TELNET) {
            printf("'%s' signs out of an SSH or telnet session; 'lock' locks this console.\n", line);
        } else if (server_on && console_owner >= 0) {
            printf("Goodbye.\n");
            S[console_owner].logout_wanted = true;
        } else {
            printf("Goodbye.\n");
            telnetd_logout();
        }
        return true;
    }
    if (strncmp(line, "ssh", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    const char *arg = line + 3;
    while (*arg == ' ') arg++;
    if (*arg == '\0')                   status();
    else if (strcmp(arg, "on") == 0)    turn_on();
    else if (strcmp(arg, "off") == 0) {
        if (console_owner >= 0 && console_current_session() == CONSOLE_TELNET)
            printf("Turning SSH off from inside SSH ends this session.\n");
        turn_off();
    }
    else if (strcmp(arg, "newkey") == 0) new_key();
    else if (strncmp(arg, "passwd", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *n = arg + 6;
        while (*n == ' ') n++;
        if (pwstore_command(&pw, "ssh", n) && server_on) turn_off();     // no password, no SSH
    }
    else if (strcmp(arg, "kick") == 0) kick();
    else usage();
    return true;
}
