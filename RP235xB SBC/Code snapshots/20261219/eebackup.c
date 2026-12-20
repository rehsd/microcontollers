// EEPROM backup and restore, in a password-encrypted file.
//
// 'eeprom backup [FILE]' copies the whole chip (whatever its size) to a file
// on the SD card or a thumb drive; 'eeprom restore FILE' puts it back, on the
// same chip or a larger one (the 4 KB AT24C32 into a 32 KB 24LC256, say).
// 'eeprom size' finds out how big the chip really is.
//
// The EEPROM holds the board's secrets (the HTTPS and SSH keys, the password
// hashes), so a backup is always encrypted, with a password typed at the
// console and never stored:
//
//   key   PBKDF2-HMAC-SHA256 (pwhash.c, the SHA-256 hardware) of the password
//         and a random 16-byte salt; from it, with HMAC-SHA256, one key to
//         encrypt and another to check
//   data  AES-256 in counter mode, with a random 16-byte start
//   check HMAC-SHA256 over the whole file, header included: a wrong password,
//         a damaged file or a changed one is refused before anything is written
//
// The file (.EEB):
//   "SHREDEE" 0x01                       8 bytes
//   size, iterations (little-endian)     4 + 4
//   made (text, "2026-12-17 08:15")      16
//   firmware version (text)              8
//   salt, counter start                  16 + 16
//   the chip's bytes, encrypted          size
//   HMAC-SHA256                          32
//
// The chip's size is found by writing one byte past where a smaller chip would
// wrap around to address 0 and seeing whether address 0 changed (it's put back
// either way). shred OS itself uses the first 4 KB of any chip, so a larger
// chip works as soon as the backup is on it.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "mbedtls/aes.h"
#include "mbedtls/sha256.h"
#include "console.h"
#include "eeprom.h"
#include "eebackup.h"
#include "ff.h"
#include "pwhash.h"
#include "pwstore.h"
#include "rtc.h"
#include "seclog.h"

#define MAGIC           "SHREDEE\x01"
#define HDR_LEN         76
#define ITERATIONS      30000           // a few seconds to try one password
#define MIN_PASSWORD    8
#define CHUNK           256

// ---------------------------------------------------------------------------
// HMAC-SHA256 (software SHA-256 here: the hardware one is busy with PBKDF2's
// work only during the key step, but this keeps the two apart)
// ---------------------------------------------------------------------------

typedef struct { mbedtls_sha256_context in, out; } hmac_t;

static void hmac_start(hmac_t *h, const uint8_t key[32]) {
    uint8_t pad[64];
    mbedtls_sha256_init(&h->in);
    mbedtls_sha256_init(&h->out);
    memset(pad, 0x36, 64);
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];
    mbedtls_sha256_starts(&h->in, 0);
    mbedtls_sha256_update(&h->in, pad, 64);
    memset(pad, 0x5C, 64);
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];
    mbedtls_sha256_starts(&h->out, 0);
    mbedtls_sha256_update(&h->out, pad, 64);
    memset(pad, 0, sizeof pad);
}

static void hmac_update(hmac_t *h, const uint8_t *p, size_t n) { mbedtls_sha256_update(&h->in, p, n); }

static void hmac_finish(hmac_t *h, uint8_t out[32]) {
    uint8_t inner[32];
    mbedtls_sha256_finish(&h->in, inner);
    mbedtls_sha256_update(&h->out, inner, 32);
    mbedtls_sha256_finish(&h->out, out);
    mbedtls_sha256_free(&h->in);
    mbedtls_sha256_free(&h->out);
    memset(inner, 0, sizeof inner);
}

static void hmac(const uint8_t key[32], const char *label, uint8_t out[32]) {
    static hmac_t h;                    // (not on the stack)
    hmac_start(&h, key);
    hmac_update(&h, (const uint8_t *)label, strlen(label));
    hmac_finish(&h, out);
}

// ---------------------------------------------------------------------------
// AES-256-CTR, on the block function (this build of Mbed TLS has no CTR mode)
// ---------------------------------------------------------------------------

typedef struct {
    mbedtls_aes_context aes;
    uint8_t ctr[16], block[16];
    int used;                           // bytes of 'block' already used
} ctr_t;

static void ctr_start(ctr_t *c, const uint8_t key[32], const uint8_t iv[16]) {
    mbedtls_aes_init(&c->aes);
    mbedtls_aes_setkey_enc(&c->aes, key, 256);
    memcpy(c->ctr, iv, 16);
    c->used = 16;
}

static void ctr_xor(ctr_t *c, uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (c->used == 16) {
            mbedtls_aes_crypt_ecb(&c->aes, MBEDTLS_AES_ENCRYPT, c->ctr, c->block);
            for (int k = 15; k >= 0 && ++c->ctr[k] == 0; k--) {}
            c->used = 0;
        }
        p[i] ^= c->block[c->used++];
    }
}

static void ctr_end(ctr_t *c) {
    mbedtls_aes_free(&c->aes);
    memset(c, 0, sizeof *c);
}

// The two keys from the password
static void keys(const char *pw, const uint8_t salt[16], uint32_t iterations, uint8_t enc[32], uint8_t mac[32]) {
    uint8_t master[32];
    pwhash_derive(pw, salt, 16, iterations, master);
    hmac(master, "shred OS EEPROM backup: encrypt", enc);
    hmac(master, "shred OS EEPROM backup: check", mac);
    memset(master, 0, sizeof master);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static const char *kb(uint32_t n, char *b, size_t bn) {
    snprintf(b, bn, n >= 1024 && n % 1024 == 0 ? "%lu KB" : "%lu bytes", (unsigned long)(n >= 1024 && n % 1024 == 0 ? n / 1024 : n));
    return b;
}

static bool ask_yes(const char *q) {
    printf("%s (y/n) ", q);
    fflush(stdout);
    for (;;) {
        int c = console_raw_getc(-1);
        if (c == 'y' || c == 'Y') { printf("y\n"); return true; }
        if (c < 0 || c == 'n' || c == 'N' || c == 3 || c == 27 || c == '\r' || c == '\n') { printf("n\n"); return false; }
    }
}

// Everything big lives here, not on the stack (core 0's stack is 4 KB; a
// file, AES and two SHA-256 states would take half of it). Commands run one
// at a time, so one copy does. It is taken from the heap while a backup or a
// restore runs (eebackup_handle): internal RAM is scarce, and PSRAM is no
// place for a password or a key.
typedef struct {
    FIL f;
    ctr_t c;
    hmac_t h;
    uint8_t hdr[HDR_LEN], enc[32], mac[32], tag[32], want[32];
    uint8_t buf[CHUNK], back[CHUNK];
    char pw[PWSTORE_PASSWORD_MAX + 1], again[PWSTORE_PASSWORD_MAX + 1];
    char path[160], q[200];
} work_t;
static work_t *Wp;                      // (NULL between commands)
#define W (*Wp)

static void wipe_work(void) { if (Wp) memset(Wp, 0, sizeof *Wp); }

static void work_free(void) {
    if (!Wp) return;
    volatile uint8_t *p = (volatile uint8_t *)Wp;       // (volatile: a wipe before free() must not be dropped)
    for (size_t i = 0; i < sizeof *Wp; i++) p[i] = 0;
    free(Wp);
    Wp = NULL;
}

// ---------------------------------------------------------------------------
// The chip's size
// ---------------------------------------------------------------------------

static uint32_t capacity;               // found once (0 until then)

uint32_t eebackup_capacity(void) {
    if (capacity) return capacity;
    if (!eeprom_present()) return 0;
    uint8_t zero;
    if (!eeprom_read_any(0, &zero, 1)) return 0;
    uint32_t found = 65536;             // (24LC512: nothing wraps below 64 KB)
    for (uint32_t size = 4096; size <= 32768; size *= 2) {
        uint8_t far, probe = (uint8_t)(zero ^ 0xA5), z2;
        if (!eeprom_read_any(size, &far, 1)) { found = size; break; }      // no answer that high
        if (!eeprom_write_any(size, &probe, 1) || !eeprom_read_any(0, &z2, 1)) return 0;
        if (z2 == probe) {              // it wrapped: address 0 is the same byte
            eeprom_write_any(0, &zero, 1);
            found = size;
            break;
        }
        eeprom_write_any(size, &far, 1);
    }
    capacity = found;
    return capacity;
}

// ---------------------------------------------------------------------------
// backup
// ---------------------------------------------------------------------------

static bool ask_new_password(char *pw) {
    char *again = W.again;
    for (int tries = 0; tries < 3; tries++) {
        if (!pwstore_read_hidden("Password for the file: ", pw, PWSTORE_PASSWORD_MAX)) return false;
        if ((int)strlen(pw) < MIN_PASSWORD) { printf("At least %d characters: the file holds the board's keys.\n", MIN_PASSWORD); continue; }
        if (!pwstore_read_hidden("Again                 : ", again, PWSTORE_PASSWORD_MAX)) return false;
        bool same = strcmp(pw, again) == 0;
        memset(W.again, 0, sizeof W.again);
        if (same) return true;
        printf("They don't match.\n");
    }
    return false;
}

static void backup(const char *path_in) {
    char *path = W.path;
    rtc_datetime_t now;
    bool have_time = rtc_get(&now);
    if (path_in[0]) snprintf(path, sizeof W.path, "%s", path_in);
    else if (have_time) snprintf(path, sizeof W.path, "\\EEPROM-%04d%02d%02d.EEB", now.year, now.month, now.day);
    else snprintf(path, sizeof W.path, "\\EEPROM.EEB");
    uint32_t size = eebackup_capacity();
    if (!size) { printf(ANSI_RED "The EEPROM didn't answer." ANSI_RESET "\n"); return; }
    char b[24];
    static FILINFO fi;
    if (f_stat(path, &fi) == FR_OK) {
        snprintf(W.q, sizeof W.q, "%s is there already. Replace it?", path);
        if (!ask_yes(W.q)) return;
    }
    printf("The whole EEPROM (%s) goes into %s, encrypted.\n"
           "Keep the password safe: without it the file can't be restored.\n", kb(size, b, sizeof b), path);
    char *pw = W.pw;
    if (!ask_new_password(pw)) { wipe_work(); printf("Not saved.\n"); return; }

    uint8_t *hdr = W.hdr, *enc = W.enc, *mac = W.mac;
    memset(hdr, 0, HDR_LEN);
    memcpy(hdr, MAGIC, 8);
    put32(hdr + 8, size);
    put32(hdr + 12, ITERATIONS);
    if (have_time) {
        char t[32];
        snprintf(t, sizeof t, "%04d-%02d-%02d %02d:%02d", now.year, now.month, now.day, now.hour, now.minute);
        memcpy(hdr + 16, t, 16);
    }
    strncpy((char *)hdr + 32, CURRENT_BUILD_VERSION, 8);
    pwhash_random(hdr + 40, 32);                    // salt, counter start
    printf("Making the key...");
    fflush(stdout);
    uint64_t t0 = time_us_64();
    keys(pw, hdr + 40, ITERATIONS, enc, mac);
    memset(W.pw, 0, sizeof W.pw);
    printf(" %.1f s\n", (time_us_64() - t0) / 1e6);

    FIL *f = &W.f;
    if (f_open(f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { printf(ANSI_RED "Can't make %s" ANSI_RESET "\n", path); goto wipe; }
    ctr_t *c = &W.c;
    hmac_t *h = &W.h;
    ctr_start(c, enc, hdr + 56);
    hmac_start(h, mac);
    hmac_update(h, hdr, HDR_LEN);
    UINT w;
    bool ok = f_write(f, hdr, HDR_LEN, &w) == FR_OK && w == HDR_LEN;
    uint8_t *buf = W.buf;
    for (uint32_t a = 0; ok && a < size; a += CHUNK) {
        if (!eeprom_read_any(a, buf, CHUNK)) { printf(ANSI_RED "Reading the EEPROM failed at 0x%04lX" ANSI_RESET "\n", (unsigned long)a); ok = false; break; }
        ctr_xor(c, buf, CHUNK);
        hmac_update(h, buf, CHUNK);
        ok = f_write(f, buf, CHUNK, &w) == FR_OK && w == CHUNK;
    }
    uint8_t *tag = W.tag;
    hmac_finish(h, tag);
    ctr_end(c);
    if (ok) ok = f_write(f, tag, 32, &w) == FR_OK && w == 32;
    if (f_close(f) != FR_OK) ok = false;
    if (!ok) { f_unlink(path); printf(ANSI_RED "The backup failed; nothing was kept." ANSI_RESET "\n"); goto wipe; }
    printf(ANSI_GREEN "Saved: %s" ANSI_RESET " (%s of EEPROM, %lu bytes)\n", path, kb(size, b, sizeof b), (unsigned long)(HDR_LEN + size + 32));
    seclog(SEC_CHANGE, "EEPROM backed up to %s", path);
wipe:
    wipe_work();
}

// ---------------------------------------------------------------------------
// restore
// ---------------------------------------------------------------------------

static void restore(const char *path) {
    if (!path[0]) { printf("Usage: eeprom restore FILE\n"); return; }
    FIL *f = &W.f;
    uint8_t *hdr = W.hdr;
    if (f_open(f, path, FA_READ) != FR_OK) { printf(ANSI_RED "Can't open %s" ANSI_RESET "\n", path); return; }
    UINT r;
    if (f_read(f, hdr, HDR_LEN, &r) != FR_OK || r != HDR_LEN || memcmp(hdr, MAGIC, 8) != 0) {
        f_close(f);
        printf(ANSI_RED "%s isn't an EEPROM backup." ANSI_RESET "\n", path);
        wipe_work();
        return;
    }
    uint32_t size = get32(hdr + 8), iterations = get32(hdr + 12);
    if (size < 256 || size > 65536 || size % CHUNK || iterations < 1000 || iterations > 1000000 ||
        f_size(f) != (FSIZE_t)(HDR_LEN + size + 32)) {
        f_close(f);
        printf(ANSI_RED "%s is damaged (its size doesn't add up)." ANSI_RESET "\n", path);
        return;
    }
    char made[17], ver[9], b1[24], b2[24];
    memcpy(made, hdr + 16, 16); made[16] = '\0';
    memcpy(ver, hdr + 32, 8); ver[8] = '\0';
    uint32_t cap = eebackup_capacity();
    if (!cap) { f_close(f); printf(ANSI_RED "The EEPROM didn't answer." ANSI_RESET "\n"); return; }
    printf("Backup of a %s EEPROM%s%s, from shred OS %s.\n", kb(size, b1, sizeof b1), made[0] ? ", made " : "", made, ver[0] ? ver : "?");
    printf("This board's EEPROM: %s.\n", kb(cap, b2, sizeof b2));

    char *pw = W.pw;
    if (!pwstore_read_hidden("Password: ", pw, PWSTORE_PASSWORD_MAX)) { f_close(f); wipe_work(); return; }
    uint8_t *enc = W.enc, *mac = W.mac, *tag = W.tag, *want = W.want, *buf = W.buf;
    printf("Checking...");
    fflush(stdout);
    keys(pw, hdr + 40, iterations, enc, mac);
    memset(W.pw, 0, sizeof W.pw);

    // 1: the whole file checked (and, if it's bigger than this chip, what
    // wouldn't fit must be blank) before anything is written
    hmac_t *h = &W.h;
    ctr_t *c = &W.c;
    hmac_start(h, mac);
    hmac_update(h, hdr, HDR_LEN);
    ctr_start(c, enc, hdr + 56);
    bool tail_blank = true, ok = true;
    for (uint32_t a = 0; a < size; a += CHUNK) {
        if (f_read(f, buf, CHUNK, &r) != FR_OK || r != CHUNK) { ok = false; break; }
        hmac_update(h, buf, CHUNK);
        if (a + CHUNK > cap) {
            ctr_xor(c, buf, CHUNK);
            for (int i = 0; i < CHUNK; i++) if (buf[i] != 0xFF) tail_blank = false;
        } else ctr_xor(c, buf, CHUNK);     // (kept in step)
    }
    hmac_finish(h, want);
    ctr_end(c);
    if (ok) ok = f_read(f, tag, 32, &r) == FR_OK && r == 32;
    printf("\n");
    if (!ok || !pwhash_equal(tag, want, 32)) {
        f_close(f);
        printf(ANSI_RED "Wrong password, or the file has been damaged or changed. Nothing was written." ANSI_RESET "\n");
        seclog(SEC_FAIL, "EEPROM restore from %s refused (wrong password or damaged file)", path);
        goto wipe;
    }
    uint32_t n = size < cap ? size : cap;
    if (size > cap && !tail_blank) {
        f_close(f);
        printf(ANSI_RED "The backup has data past %s, and this EEPROM is only that big. Nothing was written." ANSI_RESET "\n", kb(cap, b2, sizeof b2));
        goto wipe;
    }
    if (size < cap) printf("The first %s of this EEPROM get the backup; the rest is left as it is.\n", kb(size, b1, sizeof b1));
    if (!ask_yes("Replace what's in the EEPROM with this backup?")) { f_close(f); printf("Nothing was written.\n"); goto wipe; }

    // 2: write, and read each piece back
    f_lseek(f, HDR_LEN);
    ctr_start(c, enc, hdr + 56);
    printf("Writing");
    fflush(stdout);
    uint8_t *back = W.back;
    for (uint32_t a = 0; a < n; a += CHUNK) {
        if (f_read(f, buf, CHUNK, &r) != FR_OK || r != CHUNK) { ok = false; break; }
        ctr_xor(c, buf, CHUNK);
        if (!eeprom_write_any(a, buf, CHUNK) || !eeprom_read_any(a, back, CHUNK) || memcmp(buf, back, CHUNK) != 0) {
            printf("\n" ANSI_RED "Writing failed at 0x%04lX: the EEPROM is now part old, part new. Try again." ANSI_RESET "\n", (unsigned long)a);
            ok = false;
            break;
        }
        if ((a / CHUNK) % 4 == 3) { printf("."); fflush(stdout); }
    }
    ctr_end(c);
    f_close(f);
    if (ok) {
        printf("\n" ANSI_GREEN "Restored %s and checked." ANSI_RESET " Restart to use it: 'reboot'.\n", kb(n, b1, sizeof b1));
        seclog(SEC_CHANGE, "EEPROM restored from %s", path);
    }
wipe:
    wipe_work();
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static const char *arg_after(const char *s) {
    while (*s && *s != ' ') s++;
    while (*s == ' ') s++;
    return s;
}

// The path, without quotes
static void path_arg(const char *s, char *out, size_t n) {
    size_t k = 0;
    if (*s == '"') { s++; while (*s && *s != '"' && k + 1 < n) out[k++] = *s++; }
    else { while (*s && k + 1 < n) out[k++] = *s++; while (k && out[k - 1] == ' ') k--; }
    out[k] = '\0';
}

bool eebackup_handle(const char *line) {
    if (strncmp(line, "eeprom ", 7) != 0) return false;
    const char *sub = line + 7;
    while (*sub == ' ') sub++;
    static char path[160];
    bool is_backup = strncmp(sub, "backup", 6) == 0 && (sub[6] == '\0' || sub[6] == ' ');
    bool is_restore = strncmp(sub, "restore", 7) == 0 && (sub[7] == '\0' || sub[7] == ' ');
    bool is_size = strcmp(sub, "size") == 0;
    if (!is_backup && !is_restore && !is_size) return false;
    if (!eeprom_present()) { printf(ANSI_RED "No EEPROM was found at start-up." ANSI_RESET "\n"); return true; }
    if (is_size) {
        char b[24];
        uint32_t cap = eebackup_capacity();
        if (!cap) printf(ANSI_RED "The EEPROM didn't answer." ANSI_RESET "\n");
        else printf("EEPROM: %s at 0x%02X; shred OS uses the first %d KB.\n", kb(cap, b, sizeof b), EEPROM_ADDR, EEPROM_SIZE / 1024);
        return true;
    }
    if (console_current_session() < 0) { printf("eeprom %s: type it at a console (it asks for a password)\n", is_backup ? "backup" : "restore"); return true; }
    if (!pwhash_selftest()) { printf(ANSI_RED "The password hashing self-test failed." ANSI_RESET "\n"); return true; }
    path_arg(arg_after(sub), path, sizeof path);
    Wp = calloc(1, sizeof *Wp);
    if (!Wp) { printf(ANSI_RED "eeprom %s: not enough memory just now; close a program and try again" ANSI_RESET "\n", is_backup ? "backup" : "restore"); return true; }
    if (is_backup) backup(path);
    else restore(path);
    work_free();
    return true;
}
