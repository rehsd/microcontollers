#ifndef HTTPD_H
#define HTTPD_H

// Web server on the W5500 (HTTP, port 80): a built-in page with a live status
// display, a file manager for the SD card and a view of the HDMI screen, plus
// any files put in \wwwroot.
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
// - The file manager reaches the whole SD card (FTP is kept to \ftproot).
// - One connection at a time: the W5500 has one socket for this, so a second
//   request made while one is being answered is refused and the page tries
//   again. Each request is answered and the connection closed.
// - Work is done a piece at a time in the background, like FTP.
//
// HTTP has no encryption: the password and everything else cross the network
// readable. Keep it to a network you trust.
//
// Console: web, web on, web off, web passwd [N], web log on|off
// Core 0 only.

#include <stdbool.h>

#define WEB_PORT            80
#define WEB_SOCKET          6               // W5500 sockets (0-2: DHCP, ping, DNS; 3: telnet; 4-5: FTP)
#define WEB_ROOT            "/wwwroot"      // files served as they are
#define WEB_FILES_ROOT      "/"             // what the file manager can reach ("/" = the whole card)
#define WEB_EEPROM_ADDR     0x0F40          // password record (FTP's is at 0x0F80, telnet's at 0x0FC0)

// Call regularly (main.c's background tasks)
void httpd_task(void);

// Console: 'web ...'. Returns true if the line was handled.
bool httpd_handle(const char *line);

// Provided by sysmon.c: the status values as JSON text, for /api/status.
// Writes at most n bytes including the 0; returns the length.
int sysinfo_json(char *out, int n, unsigned long requests);

#endif // HTTPD_H
