#ifndef TLS_H
#define TLS_H

// TLS (HTTPS) for the web server, run on core 1, plus the board's key and
// certificate ('cert' command).
//
// The work is split between the cores:
//   core 0  moves the encrypted bytes between the W5500 sockets and core 1
//           (tls_pump), and reads and writes the plain bytes (tls_read,
//           tls_write). The W5500 and the SD card are core 0's alone.
//   core 1  does all of the cryptography: the handshake (key exchange and
//           signature), encrypting and decrypting every record, making keys,
//           signing certificates. Mbed TLS is only ever called on core 1.
// Between them each connection has four byte rings in PSRAM, each with one
// writer and one reader, so no locks are needed.
//
// The private key (ECDSA P-256) is kept in the EEPROM (TLS_EEPROM_ADDR), never
// on the SD card. The certificate is \config\BOARD.CRT. With no key, or no
// certificate, 'web on https' makes them: a self-signed certificate naming the
// board's address and "shred", valid for 825 days. 'cert install' takes a
// certificate and key made on a PC instead (and deletes the key file from the
// card); 'cert csr' writes a request for a PC's certificate authority to sign.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TLS_SESSIONS        2               // one per web server socket (httpd.h WEB_SOCKETS)
#define TLS_EEPROM_ADDR     0x0F00          // key record, 48 bytes (below the NTP zone at 0x0F38)
#define TLS_CERT_FILE       "/CONFIG/BOARD.CRT"
#define TLS_KEY_FILE        "/CONFIG/BOARD.KEY"     // only while 'cert install' reads it
#define TLS_CSR_FILE        "/CONFIG/BOARD.CSR"
#define TLS_HOST_NAME       "shred"         // the name in self-signed certificates (DHCP's host name)
#define TLS_CERT_DAYS       825             // the longest Apple's systems accept

// ---- The engine (core 0) ----

// Get the key and certificate ready (making them if there are none) and start
// the engine. False, with the reason printed, if HTTPS can't run. Needs the
// network address for a new certificate, so call it once DHCP is done.
bool tls_start(void);
void tls_stop(void);                        // every connection is dropped
bool tls_running(void);

// ---- One connection (core 0); s = 0 .. TLS_SESSIONS - 1 ----
enum { TLS_IDLE, TLS_HANDSHAKE, TLS_OPEN, TLS_CLOSED, TLS_FAILED };
void   tls_open(int s);                     // a browser has connected: start the handshake
void   tls_close(int s);                    // say goodbye properly (close_notify)
void   tls_abort(int s);                    // drop it
int    tls_state(int s);
void   tls_pump(int s, int sock);           // move encrypted bytes to and from the W5500 socket
size_t tls_available(int s);                // plain bytes waiting to be read
size_t tls_read(int s, uint8_t *data, size_t max);
size_t tls_write(int s, const uint8_t *data, size_t len);   // takes what fits (maybe 0)
bool   tls_flushed(int s);                  // all written data encrypted and handed to the socket
void   tls_scrub_sent(int s);               // zero the written data (once flushed): no secrets left in PSRAM
bool   tls_in_pending(int s);               // received bytes still being decrypted
const char *tls_info(int s);                // "TLS 1.2, TLS-ECDHE-ECDSA-WITH-CHACHA20-..." once open
const char *tls_error(int s);               // why it failed

// ---- The client (webget.c): one connection out, as session TLS_CLIENT ----
// tls_pump, tls_read, tls_write, tls_state, tls_info and tls_error work on it
// as on the web server's sessions. Its certificate is checked against the
// root certificates in TLS_CA_FILE (PEM, as many as wanted: the file is read
// again when it changes) and the board's clock; a failed check doesn't stop
// the connection: tls_client_check() says what failed, and the caller decides.
#define TLS_CLIENT          TLS_SESSIONS
#define TLS_CA_FILE         "/CONFIG/CACERTS.PEM"
bool     tls_client_begin(const char *host, char *why, size_t n);  // start the handshake (the socket is connected)
void     tls_client_end(void);                                     // drop it (and give core 1 its memory back)
uint32_t tls_client_check(char *why, size_t n);                    // once open: 0, or MBEDTLS_X509_BADCERT_* and why
int      tls_client_roots(void);                                   // root certificates loaded

// ---- Core 1 ----
// Call every turn of core 1's loop (main.c). Returns at once when there is
// nothing to do.
void tls_core1_service(void);

// ---- Lending core 1 to other cryptography (sshd.c) ----
// Core 0: while a worker is set, core 1 asks has_work() every turn and, when
// it says yes, runs step() on the lent stack. NULL, NULL removes it, returning
// once core 1 is no longer in it.
void tls_core1_worker(bool (*has_work)(void), void (*step)(void));
// Core 0: run fn on core 1 and wait. Its result, or -1 if core 1 never ran it
// (tls_job_error() says why).
int  tls_core1_job(int (*fn)(void));
const char *tls_job_error(void);
// Core 1 (in a job or a worker): Mbed TLS's heap and random numbers. Setup
// returns 0 when ready; a job must call it before anything else.
int  tls_core1_setup(void);
int  tls_random(void *unused, unsigned char *out, size_t len);

// ---- The certificate, for 'security report' (core 0) ----
typedef struct {
    bool     have_key;                      // a key record in the EEPROM
    bool     have_cert;                     // \config\BOARD.CRT readable and matching the key
    bool     self_signed;
    bool     names_address;                 // the certificate names the board's current IP address
    bool     clock_set;                     // the RTC has a trustworthy time
    int      days_left;                     // until it expires (negative: expired)
    char     fingerprint[96];               // SHA-256, "AB:CD:..."
} tls_cert_status_t;
bool tls_cert_status(tls_cert_status_t *st);    // false if it couldn't be checked

// Console: 'cert ...'. Returns true if the line was handled.
bool tls_handle(const char *line);

// While tls_start() or a 'cert' command waits for the network or for core 1
void tls_set_idle_hook(void (*fn)(void));

#endif // TLS_H
