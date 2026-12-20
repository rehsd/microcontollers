#ifndef CREDSTORE_H
#define CREDSTORE_H
// Credentials for web services (an API key), kept encrypted in the EEPROM and
// unlocked by the console login password (credstore.c). One slot: the Groq
// API key for the AI program, which only ever goes to its own site, over
// HTTPS, added to the request by shred OS itself (webget.c), so programs
// never see it and nothing ever shows it.
//
//   ai key             what's stored (only "gsk_...a1b2" of it, and only when unlocked)
//   ai key set         asks for the console password, then the key (hidden)
//   ai key clear       removes it
//   ai unlock          asks for the console password (when nobody has signed in yet)
//   ai lock            forgets the unlocked key until the next sign-in
//
// Core 0.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CREDSTORE_EEPROM_ADDR   0x0D40      // 192 bytes, to 0x0DFF

enum { CRED_NONE, CRED_LOCKED, CRED_READY };

// The console password was typed correctly (login.c): unlock with it
void credstore_login(const char *password);
// The console password changed (pwstore.c; NULL: removed): lock the key
// again with the new one, if it's unlocked now
void credstore_password_changed(const char *password);

int credstore_state(const char *name);      // CRED_*

// For webget.c: the request header ("Authorization: Bearer ...\r\n") for this
// credential, if it may go to host over HTTPS. Length, or -1 none, -2 locked,
// -3 not for that site. The caller wipes out after use.
int credstore_header(const char *name, const char *host, bool https, char *out, size_t n);

bool credstore_handle(const char *line);    // 'ai key ...', 'ai unlock', 'ai lock'

#endif // CREDSTORE_H
