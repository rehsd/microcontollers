#include <string.h>
#include "pwhash.h"

// The one piece that differs between the board and a PC test build: SHA-256
// of up to three pieces of data, one after another
#ifdef PWHASH_HOST_TEST
void pwhash_sha256(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                   const uint8_t *c, size_t clen, uint8_t out[32]);
uint64_t pwhash_host_random(void);
#else
#include "pico/rand.h"
#include "pico/sha256.h"

static void pwhash_sha256(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                          const uint8_t *c, size_t clen, uint8_t out[32]) {
    pico_sha256_state_t state;
    sha256_result_t result;
    pico_sha256_start_blocking(&state, SHA256_BIG_ENDIAN, false);     // no DMA: the data is small
    if (alen) pico_sha256_update_blocking(&state, a, alen);
    if (blen) pico_sha256_update_blocking(&state, b, blen);
    if (clen) pico_sha256_update_blocking(&state, c, clen);
    pico_sha256_finish(&state, &result);
    memcpy(out, result.bytes, 32);
}
#endif

#define BLOCK   64      // SHA-256 works on 64-byte blocks

// HMAC-SHA256 with the key already spread into its two padded blocks
typedef struct {
    uint8_t ipad[BLOCK], opad[BLOCK];
} hmac_key_t;

static void hmac_key(hmac_key_t *k, const uint8_t *key, size_t len) {
    uint8_t kb[BLOCK] = { 0 };
    if (len > BLOCK) pwhash_sha256(key, len, NULL, 0, NULL, 0, kb);   // long keys are hashed first
    else memcpy(kb, key, len);
    for (int i = 0; i < BLOCK; i++) {
        k->ipad[i] = kb[i] ^ 0x36;
        k->opad[i] = kb[i] ^ 0x5C;
    }
    memset(kb, 0, sizeof kb);
}

static void hmac(const hmac_key_t *k, const uint8_t *m1, size_t l1, const uint8_t *m2, size_t l2, uint8_t out[32]) {
    uint8_t inner[32];
    pwhash_sha256(k->ipad, BLOCK, m1, l1, m2, l2, inner);
    pwhash_sha256(k->opad, BLOCK, inner, 32, NULL, 0, out);
}

void pwhash_derive(const char *password, const uint8_t *salt, size_t salt_len,
                   uint32_t iterations, uint8_t out[PWHASH_LEN]) {
    static const uint8_t block_one[4] = { 0, 0, 0, 1 };     // the first (and only) 32-byte block of output
    hmac_key_t k;
    uint8_t u[32];
    if (iterations == 0) iterations = 1;
    hmac_key(&k, (const uint8_t *)password, strlen(password));
    hmac(&k, salt, salt_len, block_one, sizeof block_one, u);
    memcpy(out, u, 32);
    for (uint32_t i = 1; i < iterations; i++) {
        hmac(&k, u, 32, NULL, 0, u);
        for (int j = 0; j < 32; j++) out[j] ^= u[j];
    }
    memset(&k, 0, sizeof k);
    memset(u, 0, sizeof u);
}

void pwhash_random(uint8_t *buf, size_t len) {
    while (len > 0) {
#ifdef PWHASH_HOST_TEST
        uint64_t r = pwhash_host_random();
#else
        uint64_t r = get_rand_64();
#endif
        size_t n = len < 8 ? len : 8;
        memcpy(buf, &r, n);
        buf += n;
        len -= n;
    }
}

bool pwhash_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

bool pwhash_selftest(void) {
    static int result = -1;             // -1 = not run yet
    if (result >= 0) return result == 1;

    // SHA-256("abc"), from FIPS 180
    static const uint8_t abc[32] = {
        0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA, 0x41, 0x41, 0x40, 0xDE, 0x5D, 0xAE, 0x22, 0x23,
        0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17, 0x7A, 0x9C, 0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD,
    };
    // PBKDF2-HMAC-SHA256("passwd", "salt", 1 iteration), first 32 bytes, from RFC 7914
    static const uint8_t kdf1[32] = {
        0x55, 0xAC, 0x04, 0x6E, 0x56, 0xE3, 0x08, 0x9F, 0xEC, 0x16, 0x91, 0xC2, 0x25, 0x44, 0xB6, 0x05,
        0xF9, 0x41, 0x85, 0x21, 0x6D, 0xDE, 0x04, 0x65, 0xE6, 0x8B, 0x9D, 0x57, 0xC2, 0x0D, 0xAC, 0xBC,
    };
    // PBKDF2-HMAC-SHA256("password", "salt", 2 iterations): exercises the loop
    static const uint8_t kdf2[32] = {
        0xAE, 0x4D, 0x0C, 0x95, 0xAF, 0x6B, 0x46, 0xD3, 0x2D, 0x0A, 0xDF, 0xF9, 0x28, 0xF0, 0x6D, 0xD0,
        0x2A, 0x30, 0x3F, 0x8E, 0xF3, 0xC2, 0x51, 0xDF, 0xD6, 0xE2, 0xD8, 0x5A, 0x95, 0x47, 0x4C, 0x43,
    };
    uint8_t out[32];
    bool ok = true;
    pwhash_sha256((const uint8_t *)"abc", 3, NULL, 0, NULL, 0, out);
    ok = ok && memcmp(out, abc, 32) == 0;
    pwhash_derive("passwd", (const uint8_t *)"salt", 4, 1, out);
    ok = ok && memcmp(out, kdf1, 32) == 0;
    pwhash_derive("password", (const uint8_t *)"salt", 4, 2, out);
    ok = ok && memcmp(out, kdf2, 32) == 0;
    result = ok ? 1 : 0;
    return ok;
}
