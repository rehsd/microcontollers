#ifndef PWSTORE_H
#define PWSTORE_H

// Stored passwords for the network services (telnet, FTP): each is a 57-byte
// record in the EEPROM holding a random salt, an iteration count and the
// PBKDF2-HMAC-SHA256 hash (pwhash.c), never the password itself.
//
//   2 bytes  tag ("TP" telnet, "FP" FTP)      1 byte   version (2)
//   1 byte   0                                 4 bytes  iterations, low byte first
//   16 bytes salt                              32 bytes hash
//   1 byte   check (XOR of the rest)
//
// A record that is missing, damaged or unreadable counts as "no password",
// and the services refuse to start without one.

#include <stdbool.h>
#include <stdint.h>
#include "pwhash.h"

#define PWSTORE_PASSWORD_MAX        32
#define PWSTORE_ITERATIONS          1000        // default: light; raise it for a slower check
#define PWSTORE_ITERATIONS_MAX      1000000

typedef struct {
    const char *name;           // "Telnet", "FTP": for messages
    char        tag[2];
    uint16_t    addr;           // where the record is in the EEPROM
    bool        text_v1;        // an old version-1 record (password as text) is converted when read
    // filled in by pwstore_load():
    bool        loaded, set;
    uint32_t    iterations;
    uint8_t     salt[PWHASH_SALT_LEN], hash[PWHASH_LEN];
} pwstore_t;

// Read the record (once; later calls do nothing). After it, p->set says
// whether there is a usable password.
void pwstore_load(pwstore_t *p);

// Does this text match the stored password? (Takes the hashing time.)
bool pwstore_check(pwstore_t *p, const char *typed);

// Console: ask for a new password twice, hidden, and store it. arg is the
// rest of the command line: empty, or an iteration count. Returns true if
// the password was removed (the caller then turns its service off).
bool pwstore_command(pwstore_t *p, const char *cmd_name, const char *arg);

#endif // PWSTORE_H
