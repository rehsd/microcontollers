#ifndef TELNETD_H
#define TELNETD_H

// Telnet server: a console session over the network (W5500, TCP port 23,
// socket 3). Off until 'telnet on' (put that in \AUTOEXEC.BAT to have it on
// from start-up). One client at a time. SSH (sshd.c) is the encrypted way in
// and uses the same socket and console session, so only one of the two can
// be on.
//
// A connected client gets the same console as the USB serial port: its own
// command line and history, the editor, programs and games, after giving the
// password. There must be one: without a password set ('telnet passwd'), or
// if the stored record is damaged, the server refuses to start.
//
// The password is kept in the EEPROM as a salted hash (PBKDF2-HMAC-SHA256,
// pwstore.c), never as text. The iteration count is stored with it, so it can
// differ from one password to the next: 'telnet passwd 5000'.
//
// Connections are announced on the other consoles (HDMI and USB serial): a
// client connecting, each wrong password, a successful log-in, and leaving.
//
// Telnet has no encryption: the password and everything typed cross the
// network readable. Keep it to a network you trust, or use SSH.
//
// Console: telnet, telnet on, telnet off, telnet kick, telnet passwd [N].
// Core 0 only.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TELNET_PORT             23
#define TELNET_SOCKET           3               // W5500 socket (0 DHCP; 1 ping, DNS; 2 SSH; 6, 7 web), shared with SSH
#define TELNET_IDLE_MINUTES     10              // a client that sends nothing for this long is dropped
#define TELNET_EEPROM_ADDR      0x0FC0          // password record: the EEPROM's last 64 bytes
#define TELNET_PASSWORD_MAX     32              // (PWSTORE_PASSWORD_MAX; default iterations: pwstore.h)

// Call regularly (main.c's background tasks): accepts a client, moves its
// keys in and the console's output out
void telnetd_task(void);

// For 'security report': on or off, and the password's hash iterations (0: none)
bool     telnetd_running(void);
uint32_t telnetd_iterations(void);

// SSH shares telnet's socket: 'ssh on' stops telnet (saying why to a
// connected client), and 'exit' in a telnet session signs out
void telnetd_stop(const char *why);
void telnetd_logout(void);

// Console: 'telnet ...'. Returns true if the line was handled.
bool telnetd_handle(const char *line);
// shredx's Settings: set the password, or "" to remove it (which stops the
// server). PWSTORE_SET, _REMOVED or _FAILED (pwstore.h); msg says what happened.
int telnetd_set_password(const char *text, char *msg, size_t n);

#endif // TELNETD_H
