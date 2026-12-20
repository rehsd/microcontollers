#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "eeprom.h"
#include "pwstore.h"
#include "seclog.h"
#include "credstore.h"

#define REC_LEN     (8 + PWHASH_SALT_LEN + PWHASH_LEN + 1)

static uint8_t xor_bytes(const uint8_t *p, size_t n) {
    uint8_t x = 0;
    for (size_t i = 0; i < n; i++) x ^= p[i];
    return x;
}

// Hash a new password with a fresh salt and store it. False if the EEPROM
// write fails (the old record, if any, is then still in force).
static bool store(pwstore_t *p, const char *pw, uint32_t iterations) {
    uint8_t rec[REC_LEN] = { (uint8_t)p->tag[0], (uint8_t)p->tag[1], 2, 0,
                             (uint8_t)iterations, (uint8_t)(iterations >> 8),
                             (uint8_t)(iterations >> 16), (uint8_t)(iterations >> 24) };
    pwhash_random(rec + 8, PWHASH_SALT_LEN);
    pwhash_derive(pw, rec + 8, PWHASH_SALT_LEN, iterations, rec + 8 + PWHASH_SALT_LEN);
    rec[REC_LEN - 1] = xor_bytes(rec, REC_LEN - 1);
    uint8_t back[REC_LEN];
    bool ok = eeprom_present() && eeprom_write(p->addr, rec, REC_LEN) &&
              eeprom_read(p->addr, back, REC_LEN) && memcmp(rec, back, REC_LEN) == 0;
    if (ok) {
        p->iterations = iterations;
        memcpy(p->salt, rec + 8, PWHASH_SALT_LEN);
        memcpy(p->hash, rec + 8 + PWHASH_SALT_LEN, PWHASH_LEN);
        p->set = true;
        p->loaded = true;
        if (p->tag[0] == 'L' && p->tag[1] == 'P') credstore_password_changed(pw);   // the AI key, locked with it
    }
    memset(rec, 0, sizeof rec);
    return ok;
}

// Remove the password: the whole record is overwritten
static bool erase(pwstore_t *p) {
    uint8_t blank[REC_LEN];
    memset(blank, 0xFF, sizeof blank);
    bool ok = eeprom_present() && eeprom_write(p->addr, blank, sizeof blank);
    if (ok) {
        p->set = false;
        p->loaded = true;
        if (p->tag[0] == 'L' && p->tag[1] == 'P') credstore_password_changed(NULL);
    }
    return ok;
}

void pwstore_load(pwstore_t *p) {
    uint8_t rec[REC_LEN];
    if (p->loaded) return;
    p->loaded = true;
    p->set = false;
    if (!pwhash_selftest()) return;             // can't check a password: stays unset
    if (!eeprom_present() || !eeprom_read(p->addr, rec, sizeof rec)) return;
    if (rec[0] != (uint8_t)p->tag[0] || rec[1] != (uint8_t)p->tag[1]) return;

    if (rec[2] == 1 && p->text_v1) {            // old record: the password as text
        uint8_t len = rec[3];
        if (len == 0 || len > PWSTORE_PASSWORD_MAX || xor_bytes(rec, 4 + len) != rec[4 + len]) return;
        char old[PWSTORE_PASSWORD_MAX + 1];
        memcpy(old, rec + 4, len);
        old[len] = '\0';
        if (store(p, old, PWSTORE_ITERATIONS))
            printf(ANSI_GRAY "%s: the stored password is now kept as a salted hash" ANSI_RESET "\n", p->name);
        memset(old, 0, sizeof old);
        memset(rec, 0, sizeof rec);
        return;
    }
    if (rec[2] != 2 || xor_bytes(rec, REC_LEN - 1) != rec[REC_LEN - 1]) return;
    uint32_t it = (uint32_t)rec[4] | (uint32_t)rec[5] << 8 | (uint32_t)rec[6] << 16 | (uint32_t)rec[7] << 24;
    if (it == 0 || it > PWSTORE_ITERATIONS_MAX) return;
    p->iterations = it;
    memcpy(p->salt, rec + 8, PWHASH_SALT_LEN);
    memcpy(p->hash, rec + 8 + PWHASH_SALT_LEN, PWHASH_LEN);
    p->set = true;
}

bool pwstore_check(pwstore_t *p, const char *typed) {
    uint8_t h[PWHASH_LEN];
    pwstore_load(p);
    if (!p->set) return false;
    pwhash_derive(typed, p->salt, PWHASH_SALT_LEN, p->iterations, h);
    bool ok = pwhash_equal(h, p->hash, PWHASH_LEN);
    memset(h, 0, sizeof h);
    return ok;
}

// Read a password without showing it. False if there's no terminal or Ctrl+C.
bool pwstore_read_hidden(const char *prompt, char *buf, int max) {
    printf("%s", prompt);
    fflush(stdout);
    int n = 0;
    for (;;) {
        int c = console_raw_getc(-1);
        if (c < 0 || c == 3) { printf("\n"); return false; }
        if (c == '\r' || c == '\n') break;
        if (c == '\b' || c == 0x7F) { if (n > 0) n--; }
        else if (c >= 0x20 && c < 0x7F && n < max) buf[n++] = (char)c;
    }
    buf[n] = '\0';
    printf("\n");
    return true;
}

int pwstore_read_masked(const char *prompt, char *buf, int max) {
    printf("%s", prompt);
    fflush(stdout);
    int n = 0, typed = 0;
    for (;;) {
        int c = console_raw_getc(-1);
        if (c < 0 || c == 3) { printf("\n"); memset(buf, 0, (size_t)max + 1); return -1; }
        if (c == '\r' || c == '\n') break;
        if (c == '\b' || c == 0x7F) {
            if (typed > 0) {
                if (typed <= max) n--;
                typed--;
                printf("\b \b");
                fflush(stdout);
            }
        } else if (c >= 0x20 && c < 0x7F) {
            if (n < max) buf[n++] = (char)c;
            typed++;
            putchar('*');
            fflush(stdout);
        }
    }
    buf[n] = '\0';
    printf("\n");
    return typed;
}

bool pwstore_command(pwstore_t *p, const char *cmd_name, const char *arg) {
    char a[PWSTORE_PASSWORD_MAX + 1], b[PWSTORE_PASSWORD_MAX + 1];
    uint32_t iterations = PWSTORE_ITERATIONS;
    bool removed = false;
    if (*arg) {
        char *end;
        unsigned long v = strtoul(arg, &end, 10);
        if (*end || v < 1 || v > PWSTORE_ITERATIONS_MAX) {
            printf("Usage: %s passwd [ITERATIONS]   (1 to %d; default %d)\n", cmd_name, PWSTORE_ITERATIONS_MAX, PWSTORE_ITERATIONS);
            return false;
        }
        iterations = (uint32_t)v;
    }
    if (console_current_session() < 0) { printf("%s passwd: type it at a console (not from a batch file at start-up)\n", cmd_name); return false; }
    if (!eeprom_present()) { printf(ANSI_RED "%s passwd: the EEPROM wasn't found" ANSI_RESET "\n", cmd_name); return false; }
    if (!pwhash_selftest()) { printf(ANSI_RED "%s passwd: the password hashing self-test failed" ANSI_RESET "\n", cmd_name); return false; }
    pwstore_load(p);
    if (strcmp(cmd_name, "login") == 0)
        printf("Up to %d characters. Only a salted hash is stored (in the EEPROM). Just\n"
               "Enter removes the password, which also turns the console login off.\n", PWSTORE_PASSWORD_MAX);
    else if (strcmp(cmd_name, "ssh") == 0)
        printf("Up to %d characters. Only a salted hash is stored (in the EEPROM), and SSH\n"
               "encrypts the password on the way. Just Enter removes the password, which\n"
               "also turns ssh off.\n", PWSTORE_PASSWORD_MAX);
    else if (strcmp(cmd_name, "web") == 0)
        printf("Up to %d characters. Only a salted hash is stored (in the EEPROM). Over\n"
               "HTTPS the password is encrypted; plain HTTP sends it readable. Just Enter\n"
               "removes the password, which also turns web off.\n", PWSTORE_PASSWORD_MAX);
    else
        printf("Up to %d characters. Only a salted hash is stored (in the EEPROM); %s\n"
               "itself still sends what you type unencrypted. Just Enter removes the\n"
               "password, which also turns %s off.\n", PWSTORE_PASSWORD_MAX, cmd_name, cmd_name);
    if (!pwstore_read_hidden("New password: ", a, PWSTORE_PASSWORD_MAX)) return false;
    if (!pwstore_read_hidden("Again       : ", b, PWSTORE_PASSWORD_MAX)) return false;
    if (strcmp(a, b) != 0) {
        printf(ANSI_RED "They don't match; nothing changed" ANSI_RESET "\n");
    } else if (a[0] == '\0') {
        if (!erase(p)) printf(ANSI_RED "Writing the EEPROM failed" ANSI_RESET "\n");
        else { printf("%s password removed\n", p->name); removed = true; seclog(SEC_CHANGE, "%s password removed", p->name); }
    } else {
        absolute_time_t t0 = get_absolute_time();
        bool ok = store(p, a, iterations);
        int64_t ms = absolute_time_diff_us(t0, get_absolute_time()) / 1000;
        if (!ok) printf(ANSI_RED "Writing the EEPROM failed; the password is unchanged" ANSI_RESET "\n");
        else {
            printf("%s password set: %lu iterations, about %lld ms to check a password\n",
                   p->name, (unsigned long)iterations, (long long)ms);
            seclog(SEC_CHANGE, "%s password changed (%lu iterations)", p->name, (unsigned long)iterations);
        }
    }
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    return removed;
}

// Set or remove a password without asking for it (shredx's Settings has its
// own dialog). Returns PWSTORE_SET, PWSTORE_REMOVED or PWSTORE_FAILED; msg
// says what happened.
int pwstore_set(pwstore_t *p, const char *pw, char *msg, size_t n) {
    if (!eeprom_present()) { snprintf(msg, n, "Not changed: the EEPROM wasn't found."); return PWSTORE_FAILED; }
    if (!pwhash_selftest()) { snprintf(msg, n, "Not changed: the password hashing self-test failed."); return PWSTORE_FAILED; }
    if (strlen(pw) > PWSTORE_PASSWORD_MAX) {
        snprintf(msg, n, "Not changed: up to %d characters.", PWSTORE_PASSWORD_MAX);
        return PWSTORE_FAILED;
    }
    pwstore_load(p);
    if (pw[0] == '\0') {
        if (!erase(p)) { snprintf(msg, n, "Writing the EEPROM failed; the password is unchanged."); return PWSTORE_FAILED; }
        seclog(SEC_CHANGE, "%s password removed (shredx Settings)", p->name);
        snprintf(msg, n, "%s password removed.", p->name);
        return PWSTORE_REMOVED;
    }
    uint32_t it = p->set && p->iterations ? p->iterations : PWSTORE_ITERATIONS;   // keep a count set by hand
    if (!store(p, pw, it)) {
        snprintf(msg, n, "Writing the EEPROM failed; the password is unchanged.");
        return PWSTORE_FAILED;
    }
    seclog(SEC_CHANGE, "%s password changed (%lu iterations, shredx Settings)", p->name, (unsigned long)it);
    snprintf(msg, n, "%s password set (stored as a salted hash).", p->name);
    return PWSTORE_SET;
}
