// Credentials for web services, encrypted in the EEPROM (credstore.h).
//
// The record (192 bytes at 0x0D40):
//     0  "CK", version 1, the secret's length
//     4  name (8 bytes, "groq")
//    12  the only site it may be sent to (48 bytes, "api.groq.com")
//    60  salt (16)        76  PBKDF2 rounds (4, low byte first)
//    80  counter start for AES-CTR (16)
//    96  the secret, encrypted (64, padded with zeros before encrypting)
//   160  HMAC-SHA256 over bytes 0-159 (32)
//
// The key that locks it comes from the console login password: PBKDF2-HMAC-
// SHA256 (pwhash.c, the SHA-256 hardware) over the password and the record's
// salt gives a master key, and two keys are made from that with HMAC: one to
// encrypt (AES-256-CTR), one to check (HMAC-SHA256, encrypt-then-MAC, the same
// scheme as an 'eeprom backup' file). Nothing that unlocks it is stored: a
// copy of the EEPROM, the card or the flash is no help without the password.
//
// Signing in at a local console (login.c) unlocks it: the master key is kept
// in RAM (not the secret) until a restart or 'ai lock'. If nobody signs in
// (login off), 'ai unlock' asks for the password. Changing the console
// password while it's unlocked locks it again with the new password.
//
// The secret is decrypted only when a request is made, straight into the
// request (webget.c), and wiped from there once it has been sent.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "mbedtls/aes.h"
#include "mbedtls/sha256.h"
#include "console.h"
#include "credstore.h"
#include "eeprom.h"
#include "login.h"
#include "pwhash.h"
#include "pwstore.h"
#include "seclog.h"

#define REC_LEN         192
#define OFF_NAME        4
#define OFF_HOST        12
#define OFF_SALT        60
#define OFF_ITER        76
#define OFF_IV          80
#define OFF_CT          96
#define OFF_MAC         160
#define SECRET_MAX      64
#define ROUNDS          20000           // a fraction of a second at each sign-in
#define GROQ_NAME       "groq"
#define GROQ_HOST       "api.groq.com"

// Everything secret or big lives here, not on core 0's 4 KB stack, and is
// wiped after use. Commands and requests happen one at a time. It is taken
// from the heap while one of them runs (work_enter / work_leave: internal RAM
// is scarce, and PSRAM is no place for a key or a password).
typedef struct {
    uint8_t rec[REC_LEN], back[REC_LEN];
    uint8_t enc[32], mac[32], tag[32];
    uint8_t plain[SECRET_MAX];
    char    pw[PWSTORE_PASSWORD_MAX + 1], secret[SECRET_MAX + 1];
    mbedtls_aes_context aes;
    mbedtls_sha256_context in, out;
    uint8_t ctr[16], block[16];
} work_t;
static work_t *Wp;                      // (NULL between uses)
static int w_depth;
#define W (*Wp)

static uint8_t master[32];              // the unlocked master key (or zeros)
static bool unlocked;

static void wipe_work(void) { if (Wp) memset(Wp, 0, sizeof *Wp); }

// Every way in takes the work area first and gives it back last (wiped). One
// inside another (the desktop asking for the key's state while a console
// command waits for a password) shares it, as they always have.
static bool work_enter(void) {
    if (!Wp) {
        Wp = calloc(1, sizeof *Wp);
        if (!Wp) return false;
        w_depth = 0;
    }
    w_depth++;
    return true;
}

static void work_leave(void) {
    if (!Wp || --w_depth > 0) return;
    volatile uint8_t *p = (volatile uint8_t *)Wp;       // (volatile: a wipe before free() must not be dropped)
    for (size_t i = 0; i < sizeof *Wp; i++) p[i] = 0;
    free(Wp);
    Wp = NULL;
}

// ---- HMAC-SHA256 and AES-256-CTR (software, on Mbed TLS's block functions) ----

static void hmac(const uint8_t key[32], const uint8_t *p1, size_t n1, const uint8_t *p2, size_t n2, uint8_t out[32]) {
    uint8_t pad[64], inner[32];
    mbedtls_sha256_init(&W.in);
    mbedtls_sha256_init(&W.out);
    memset(pad, 0x36, 64);
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];
    mbedtls_sha256_starts(&W.in, 0);
    mbedtls_sha256_update(&W.in, pad, 64);
    mbedtls_sha256_update(&W.in, p1, n1);
    if (p2) mbedtls_sha256_update(&W.in, p2, n2);
    mbedtls_sha256_finish(&W.in, inner);
    memset(pad, 0x5C, 64);
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];
    mbedtls_sha256_starts(&W.out, 0);
    mbedtls_sha256_update(&W.out, pad, 64);
    mbedtls_sha256_update(&W.out, inner, 32);
    mbedtls_sha256_finish(&W.out, out);
    mbedtls_sha256_free(&W.in);
    mbedtls_sha256_free(&W.out);
    memset(pad, 0, sizeof pad);
    memset(inner, 0, sizeof inner);
}

static void hmac_label(const uint8_t key[32], const char *label, uint8_t out[32]) {
    hmac(key, (const uint8_t *)label, strlen(label), NULL, 0, out);
}

static void ctr_xor(const uint8_t key[32], const uint8_t iv[16], uint8_t *p, size_t n) {
    mbedtls_aes_init(&W.aes);
    mbedtls_aes_setkey_enc(&W.aes, key, 256);
    memcpy(W.ctr, iv, 16);
    for (size_t i = 0; i < n; i++) {
        if (i % 16 == 0) {
            mbedtls_aes_crypt_ecb(&W.aes, MBEDTLS_AES_ENCRYPT, W.ctr, W.block);
            for (int k = 15; k >= 0 && ++W.ctr[k] == 0; k--) {}
        }
        p[i] ^= W.block[i % 16];
    }
    mbedtls_aes_free(&W.aes);
}

static void keys_from(const uint8_t m[32]) {
    hmac_label(m, "shred OS credential: encrypt", W.enc);
    hmac_label(m, "shred OS credential: check", W.mac);
}

static uint32_t rounds_of(const uint8_t *rec) {
    return (uint32_t)rec[OFF_ITER] | (uint32_t)rec[OFF_ITER + 1] << 8 | (uint32_t)rec[OFF_ITER + 2] << 16 |
           (uint32_t)rec[OFF_ITER + 3] << 24;
}

// ---- The record ----

static bool load_rec(void) {
    return eeprom_present() && eeprom_read(CREDSTORE_EEPROM_ADDR, W.rec, REC_LEN) &&
           W.rec[0] == 'C' && W.rec[1] == 'K' && W.rec[2] == 1 && W.rec[3] >= 1 && W.rec[3] <= SECRET_MAX;
}

static bool rec_is(const char *name) {
    char n[9];
    memcpy(n, W.rec + OFF_NAME, 8);
    n[8] = '\0';
    return !strcmp(n, name);
}

// Check and decrypt W.rec with master key m into W.plain (W.rec[3] bytes)
static bool open_rec(const uint8_t m[32]) {
    keys_from(m);
    hmac(W.mac, W.rec, OFF_MAC, NULL, 0, W.tag);
    if (!pwhash_equal(W.tag, W.rec + OFF_MAC, 32)) return false;
    memcpy(W.plain, W.rec + OFF_CT, SECRET_MAX);
    ctr_xor(W.enc, W.rec + OFF_IV, W.plain, SECRET_MAX);
    return true;
}

// Seal 'secret' for name/host with password into W.rec, write it and read it
// back. Leaves the new master key in 'out_master'.
static bool seal(const char *name, const char *host, const uint8_t *secret, int len, const char *password,
                 uint8_t out_master[32]) {
    memset(W.rec, 0, REC_LEN);
    W.rec[0] = 'C'; W.rec[1] = 'K'; W.rec[2] = 1; W.rec[3] = (uint8_t)len;
    strncpy((char *)W.rec + OFF_NAME, name, 8);
    strncpy((char *)W.rec + OFF_HOST, host, 47);
    pwhash_random(W.rec + OFF_SALT, 16);
    W.rec[OFF_ITER] = (uint8_t)ROUNDS; W.rec[OFF_ITER + 1] = (uint8_t)(ROUNDS >> 8);
    W.rec[OFF_ITER + 2] = (uint8_t)(ROUNDS >> 16); W.rec[OFF_ITER + 3] = (uint8_t)(ROUNDS >> 24);
    pwhash_random(W.rec + OFF_IV, 16);
    pwhash_derive(password, W.rec + OFF_SALT, 16, ROUNDS, out_master);
    keys_from(out_master);
    memset(W.plain, 0, SECRET_MAX);
    memcpy(W.plain, secret, (size_t)len);
    ctr_xor(W.enc, W.rec + OFF_IV, W.plain, SECRET_MAX);
    memcpy(W.rec + OFF_CT, W.plain, SECRET_MAX);
    hmac(W.mac, W.rec, OFF_MAC, NULL, 0, W.rec + OFF_MAC);
    return eeprom_write(CREDSTORE_EEPROM_ADDR, W.rec, REC_LEN) &&
           eeprom_read(CREDSTORE_EEPROM_ADDR, W.back, REC_LEN) && !memcmp(W.rec, W.back, REC_LEN);
}

static void forget(void) {
    memset(master, 0, sizeof master);
    unlocked = false;
}

// ---- From login.c and pwstore.c ----

static void login_work(const char *password) {
    if (unlocked || !load_rec()) { wipe_work(); return; }
    uint8_t m[32];
    pwhash_derive(password, W.rec + OFF_SALT, 16, rounds_of(W.rec), m);
    if (open_rec(m)) { memcpy(master, m, 32); unlocked = true; }
    else console_notify(ANSI_YELLOW "AI key: locked with an earlier console password ('ai key set' stores it anew)" ANSI_RESET "\n");
    memset(m, 0, sizeof m);
    wipe_work();
}

static void password_changed_work(const char *password) {
    if (!load_rec()) { wipe_work(); return; }
    if (!password) {                        // removed: it stays locked with the old one
        printf("(The AI key stays locked with the old console password; 'ai unlock' takes it.)\n");
        wipe_work();
        return;
    }
    if (!unlocked || !open_rec(master)) {
        printf(ANSI_YELLOW "The AI key is locked with the old console password; 'ai key set' stores it\n"
               "again with the new one." ANSI_RESET "\n");
        wipe_work();
        return;
    }
    char name[9], host[48];
    memcpy(name, W.rec + OFF_NAME, 8); name[8] = '\0';
    memcpy(host, W.rec + OFF_HOST, 47); host[47] = '\0';
    int len = W.rec[3];
    uint8_t secret[SECRET_MAX], m[32];
    memcpy(secret, W.plain, SECRET_MAX);
    if (seal(name, host, secret, len, password, m)) {
        memcpy(master, m, 32);
        printf("The AI key is now locked with the new console password.\n");
        seclog(SEC_CHANGE, "AI key locked again with the new console password");
    } else printf(ANSI_RED "Re-locking the AI key failed (EEPROM); 'ai key set' stores it again" ANSI_RESET "\n");
    memset(secret, 0, sizeof secret);
    memset(m, 0, sizeof m);
    wipe_work();
}

// ---- For webget.c and programs ----

static int state_work(const char *name) {
    int s = CRED_NONE;
    if (load_rec() && rec_is(name)) s = unlocked ? CRED_READY : CRED_LOCKED;
    wipe_work();
    return s;
}

static int header_work(const char *name, const char *host, bool https, char *out, size_t n) {
    int r;
    if (!load_rec() || !rec_is(name)) r = -1;
    else if (!unlocked) r = -2;
    else {
        char h[48];
        memcpy(h, W.rec + OFF_HOST, 47);
        h[47] = '\0';
        if (!https || strcasecmp(h, host) != 0) r = -3;
        else if (!open_rec(master)) r = -2;
        else {
            int len = W.rec[3];
            r = snprintf(out, n, "Authorization: Bearer %.*s\r\n", len, (const char *)W.plain);
            if (r < 0 || (size_t)r >= n) { memset(out, 0, n); r = -1; }
        }
    }
    wipe_work();
    return r;
}

// ---- Console ----

static bool ask_yes(const char *q) {
    printf("%s (y/n) ", q);
    fflush(stdout);
    for (;;) {
        int c = console_raw_getc(-1);
        if (c == 'y' || c == 'Y') { printf("y\n"); return true; }
        if (c < 0 || c == 'n' || c == 'N' || c == 3 || c == 27 || c == '\r' || c == '\n') { printf("n\n"); return false; }
    }
}

// The console password, typed and checked (false: wrong, or none set)
static bool get_password(void) {
    if (!login_password_set()) {
        printf("There's no console password yet: the key is locked with it. Set one first\n"
               "('login passwd'); the login itself can stay off.\n");
        return false;
    }
    if (pwstore_read_masked("Console password: ", W.pw, PWSTORE_PASSWORD_MAX) < 0) return false;
    if (!login_check_password(W.pw)) {
        printf(ANSI_RED "That isn't the console password." ANSI_RESET "\n");
        seclog(SEC_FAIL, "AI key: wrong console password");
        return false;
    }
    return true;
}

static void status(void) {
    if (!eeprom_present()) { printf("AI key: there's no EEPROM.\n"); return; }
    if (!load_rec()) { printf("AI key: none stored. 'ai key set' stores your Groq API key.\n"); wipe_work(); return; }
    char name[9], host[48];
    memcpy(name, W.rec + OFF_NAME, 8); name[8] = '\0';
    memcpy(host, W.rec + OFF_HOST, 47); host[47] = '\0';
    int len = W.rec[3];
    if (unlocked && open_rec(master))
        printf("AI key: %s (%d characters, never shown), for %s only; unlocked.\n",
               name, len, host);
    else
        printf("AI key: %s, for %s only; stored encrypted and locked. Signing in\n"
               "at the console unlocks it (or 'ai unlock').\n", name, host);
    wipe_work();
}

static void key_set(void) {
    if (!eeprom_present()) { printf(ANSI_RED "There's no EEPROM." ANSI_RESET "\n"); return; }
    if (console_current_session() < 0) { printf("ai key set: type it at a console\n"); return; }
    if (!get_password()) { wipe_work(); return; }
    printf("Paste or type your Groq API key (from console.groq.com > API Keys), then\n"
           "Enter. Only *s show; it's stored encrypted with the console password.\n"
           "(In shredx's Terminal, Ctrl+V pastes shredx's clipboard.)\n");
    int typed = pwstore_read_masked("Groq API key: ", W.secret, SECRET_MAX);
    if (typed < 0) { wipe_work(); return; }
    if (typed > SECRET_MAX) {
        printf(ANSI_RED "That's %d characters: longer than a key (at most %d); nothing changed." ANSI_RESET "\n",
               typed, SECRET_MAX);
        wipe_work();
        return;
    }
    int len = (int)strlen(W.secret);
    while (len && W.secret[len - 1] == ' ') W.secret[--len] = '\0';         // (a pasted trailing space)
    bool ok = len >= 8;
    for (int i = 0; i < len; i++) if (!isgraph((unsigned char)W.secret[i])) ok = false;
    if (!ok) { printf(ANSI_RED "That doesn't look like an API key; nothing changed." ANSI_RESET "\n"); wipe_work(); return; }
    printf("Got %d characters.\n", len);
    if (strncmp(W.secret, "gsk_", 4) != 0)
        printf(ANSI_YELLOW "(Groq keys usually start with gsk_; storing it anyway.)" ANSI_RESET "\n");
    uint8_t secret[SECRET_MAX], m[32];
    char pw[PWSTORE_PASSWORD_MAX + 1];
    memcpy(secret, W.secret, (size_t)len);
    memcpy(pw, W.pw, sizeof pw);
    bool done = seal(GROQ_NAME, GROQ_HOST, secret, len, pw, m);
    memset(secret, 0, sizeof secret);
    memset(pw, 0, sizeof pw);
    if (done) {
        memcpy(master, m, 32);
        unlocked = true;
        printf("AI key stored (encrypted in the EEPROM) and unlocked.\n");
        seclog(SEC_CHANGE, "AI key (groq) stored");
    } else printf(ANSI_RED "Writing the EEPROM failed; the key isn't stored." ANSI_RESET "\n");
    memset(m, 0, sizeof m);
    wipe_work();
}

static void key_clear(void) {
    if (!load_rec()) { printf("There's no AI key stored.\n"); wipe_work(); return; }
    wipe_work();
    if (!ask_yes("Remove the AI key from the EEPROM?")) return;
    uint8_t blank[REC_LEN];
    memset(blank, 0xFF, sizeof blank);
    if (eeprom_write(CREDSTORE_EEPROM_ADDR, blank, REC_LEN)) {
        forget();
        printf("AI key removed.\n");
        seclog(SEC_CHANGE, "AI key removed");
    } else printf(ANSI_RED "Writing the EEPROM failed." ANSI_RESET "\n");
}

static void unlock(void) {
    if (!load_rec()) { printf("There's no AI key stored ('ai key set').\n"); wipe_work(); return; }
    if (unlocked) { printf("The AI key is already unlocked.\n"); wipe_work(); return; }
    if (pwstore_read_masked("Console password: ", W.pw, PWSTORE_PASSWORD_MAX) < 0) { wipe_work(); return; }
    uint8_t m[32];
    load_rec();
    pwhash_derive(W.pw, W.rec + OFF_SALT, 16, rounds_of(W.rec), m);
    if (open_rec(m)) {
        memcpy(master, m, 32);
        unlocked = true;
        printf("AI key unlocked (until a restart or 'ai lock').\n");
        seclog(SEC_SIGNIN, "AI key unlocked");
    } else {
        printf(ANSI_RED "That password doesn't unlock it." ANSI_RESET "\n");
        seclog(SEC_FAIL, "AI key: wrong password to unlock it");
    }
    memset(m, 0, sizeof m);
    wipe_work();
}

static bool handle_work(const char *line) {
    if (strncmp(line, "ai ", 3) != 0) return false;
    const char *a = line + 3;
    while (*a == ' ') a++;
    if (!strcmp(a, "key")) { status(); return true; }
    if (!strcmp(a, "key set")) { key_set(); return true; }
    if (!strcmp(a, "key clear")) { key_clear(); return true; }
    if (!strcmp(a, "unlock")) { unlock(); return true; }
    if (!strcmp(a, "lock")) {
        forget();
        printf("AI key locked: signing in at the console (or 'ai unlock') unlocks it.\n");
        return true;
    }
    return false;                           // 'ai QUESTION': gui_ai.c
}

// ---- The ways in (each with the work area: see work_enter) ----

void credstore_login(const char *password) {
    if (!work_enter()) return;
    login_work(password);
    work_leave();
}

void credstore_password_changed(const char *password) {
    if (!work_enter()) { printf(ANSI_RED "AI key: not enough memory to lock it again; 'ai key set' stores it anew" ANSI_RESET "\n"); return; }
    password_changed_work(password);
    work_leave();
}

int credstore_state(const char *name) {
    if (!work_enter()) return CRED_NONE;
    int s = state_work(name);
    work_leave();
    return s;
}

int credstore_header(const char *name, const char *host, bool https, char *out, size_t n) {
    if (!work_enter()) return -1;
    int r = header_work(name, host, https, out, n);
    work_leave();
    return r;
}

bool credstore_handle(const char *line) {
    if (strncmp(line, "ai ", 3) != 0) return false;
    if (!work_enter()) {
        const char *a = line + 3;
        while (*a == ' ') a++;
        if (strncmp(a, "key", 3) != 0 && strcmp(a, "unlock") != 0 && strcmp(a, "lock") != 0) return false;   // ('ai QUESTION')
        printf(ANSI_RED "ai: not enough memory just now; close a program and try again" ANSI_RESET "\n");
        return true;
    }
    bool handled = handle_work(line);
    work_leave();
    return handled;
}
