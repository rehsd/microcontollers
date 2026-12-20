#ifndef PWHASH_H
#define PWHASH_H

// Password hashing: PBKDF2 with HMAC-SHA-256 (RFC 8018), using the RP2350's
// SHA-256 hardware. A password is stored as a random salt, an iteration count
// and the 32-byte result, never as text; checking a password repeats the
// calculation and compares.
//
// The iteration count sets how long one check takes, which is what makes
// guessing slow for someone who has copied the stored record. 'telnet passwd'
// reports the time, so the count can be tuned.
// Core 0 only (one SHA-256 unit).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PWHASH_SALT_LEN     16
#define PWHASH_LEN          32

// Check the SHA-256 hardware and this code against published test values.
// Runs once; later calls return the first result. If it fails, nothing that
// depends on a hash should be trusted (telnet refuses to start).
bool pwhash_selftest(void);

// PBKDF2-HMAC-SHA256: out = 32 bytes derived from the password and salt
void pwhash_derive(const char *password, const uint8_t *salt, size_t salt_len,
                   uint32_t iterations, uint8_t out[PWHASH_LEN]);

// Fill a buffer with random bytes (the RP2350's hardware random number generator)
void pwhash_random(uint8_t *buf, size_t len);

// Compare without stopping at the first difference, so the time taken
// doesn't show how much matched
bool pwhash_equal(const uint8_t *a, const uint8_t *b, size_t len);

#endif // PWHASH_H
