#ifndef WEBCON_H
#define WEBCON_H

// The web page's Console tab: a console session (CONSOLE_WEB) whose terminal
// is a browser. It needs no socket of its own: the page asks the web server
// for new output a few times a second and sends keys as they are typed, each
// as an ordinary request on the web server's socket (httpd.c routes them here).
//
//   POST /api/console/open[?take=1]   start (or take over) the session:
//                                     {"id":"TOKEN","seq":N}
//   GET  /api/console/read?id=&since= output from byte N on; header X-Seq
//                                     gives the next N, X-Lost: 1 if some was
//                                     overwritten before the page fetched it
//   POST /api/console/keys?id=&k=     keys (URL-encoded bytes)
//   POST /api/console/close?id=       end it
//
// One browser at a time. A page that stops asking for 15 s is taken to have
// gone and the session ends. Opening, taking over and closing are announced
// on the other consoles, like telnet's log-ins.

#include <stdint.h>
#include <stdbool.h>

#define WEBCON_RING         32768           // output kept for the page (PSRAM)
#define WEBCON_TIMEOUT_MS   15000

// Results for webcon_open()
#define WEBCON_OK           0
#define WEBCON_BUSY         1               // another browser has it (busy_ip says which)
#define WEBCON_CLOSING      2               // the last session's command is still ending
#define WEBCON_NO_PSRAM     3

int  webcon_open(const uint8_t ip[4], bool take, uint32_t *token, uint32_t *seq, uint8_t busy_ip[4]);

// Copy output from 'since' on (at most 'max' bytes). Returns the number of
// bytes, or -1 if 'token' isn't the open session. *next is where the next
// read should start; *lost is set if output from 'since' was overwritten.
int  webcon_read(uint32_t token, uint32_t since, uint8_t *buf, int max, uint32_t *next, bool *lost);

// Keys for the session. Returns the number taken (the rest didn't fit the
// session's queue: the page sends them again), or -1 for a wrong token.
int  webcon_keys(uint32_t token, const uint8_t *keys, int n);

bool webcon_close(uint32_t token);
void webcon_close_all(void);              // the web server is being turned off

// From the web server's task: ends a session whose page has gone quiet
void webcon_task(void);

// For 'web' status: true and the browser's address while a session is open
bool webcon_active(uint8_t ip[4]);

#endif // WEBCON_H
