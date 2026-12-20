#ifndef HTTPD_H
#define HTTPD_H

// Web server on the W5500 (HTTP, port 80, or HTTPS, port 443): a built-in page
// with a live status display, a file manager for the SD card, a view of the
// HDMI screen and a console (webcon.c), plus any files put in \wwwroot.
//
//   http://<the board's address>/     the built-in page
//   /api/status                       the status values (JSON)
//   /api/screen                       the HDMI picture as it is now (packed pixels)
//   /api/list, get, put, delete, mkdir, rename    the file manager's requests
//   anything else                     that file in \wwwroot, if it is there
//
// - Off until 'web on' (put that in \AUTOEXEC.BAT to have it at start-up).
// - Needs a password, set with 'web passwd' and stored hashed in the EEPROM
//   like telnet's and FTP's; without one the server won't start. The browser
//   asks for it once; any user name is accepted.
// - Everything needs the password, the status page included. Requests that
//   change something must also be POSTs carrying an 'X-Shred' header, which a
//   page on another site can't make a browser send.
// - The file manager reaches the whole SD card and the thumb drives (FTP is
//   kept to \ftproot).
// - Two connections at a time, on W5500 sockets 6 and 7 (the second is lent
//   to 'netscan' and the radio when they need one). A request beyond that is
//   refused and the page tries again. A connection is kept open for
//   the browser's next request (keep-alive) for up to 5 s.
// - Work is done a piece at a time in the background, like FTP.
//
// 'web on https' serves HTTPS instead (port 443): the encryption runs on core 1
// (tls.c), with the board's own key and certificate ('cert'). 'web on both'
// serves HTTPS on one of the two sockets and plain HTTP on the other. Plain HTTP
// has no encryption: the password and everything else cross the network
// readable.
//
// Console: web, web on [http|https|both], web off, web passwd [N], web log on|off
// Core 0 only.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WEB_PORT            80
#define WEB_PORT_TLS        443
#define WEB_HTTP            1               // httpd_mode(): plain HTTP is served
#define WEB_HTTPS           2               // ... HTTPS is served
#define WEB_SOCKETS         2               // W5500 sockets listening (0: DHCP; 1: ping,
#define WEB_SOCKET_LIST     { 6, 7 }        // DNS, NTP; 2: SSH; 3: telnet or SSH; 4-5: FTP)
#define WEB_ROOT            "/wwwroot"      // files served as they are
#define WEB_FILES_ROOT      "/"             // what the file manager can reach ("/" = the whole card)
#define WEB_EEPROM_ADDR     0x0F40          // password record (FTP's is at 0x0F80, telnet's at 0x0FC0)

// Lend the extra listening sockets that have no browser on them (to
// 'netscan'): they are closed and left alone until given back. Returns how
// many, with their numbers in 'socks'. The server goes on with the others.
int  httpd_lend_sockets(int *socks, int max);
void httpd_return_sockets(void);
// One socket kept until given back (the radio): -1 if none is free. With the
// server on it keeps going on the other.
int  httpd_borrow_socket(void);
void httpd_give_back(int sock);

// Call regularly (main.c's background tasks)
void httpd_task(void);

// For 'security report': WEB_HTTP / WEB_HTTPS while on (0 off), and the
// password's hash iterations (0: no password)
int      httpd_mode(void);
uint32_t httpd_iterations(void);

// Console: 'web ...'. Returns true if the line was handled.
bool httpd_handle(const char *line);
// shredx's Settings: set the password, or "" to remove it (which stops the
// server). PWSTORE_SET, _REMOVED or _FAILED (pwstore.h); msg says what happened.
int httpd_set_password(const char *text, char *msg, size_t n);

// Provided by sysmon.c: the status values as JSON text, for /api/status.
// Writes at most n bytes including the 0; returns the length.
int sysinfo_json(char *out, int n, unsigned long requests);

#endif // HTTPD_H
