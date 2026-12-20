#ifndef FTPD_H
#define FTPD_H

// FTP server: file transfer between a PC and the SD card over the network
// (W5500: control connection on TCP port 21, socket 4; data on socket 5).
// Off until 'ftp on' (put that in \AUTOEXEC.BAT to have it on from start-up).
//
// - The client sees the SD card's \ftproot folder as "/", and can't leave it.
//   The folder is created when the server starts.
// - A password is required ('ftp passwd'); without one the server refuses to
//   start. It is kept in the EEPROM as a salted hash (pwstore.c), separately
//   from telnet's. Any user name is accepted except "anonymous".
// - One client at a time, and one transfer at a time. Passive and active mode
//   both work (Windows' command-line ftp uses active; Explorer and FileZilla
//   use passive). In FileZilla, set the site's connection limit to 1.
// - While FTP is off, the radio may use its data socket (radio.c); 'ftp on'
//   stops the radio then.
// - Transfers run in the background, a piece at a time, so the console stays
//   usable. A console command that runs for a long time pauses them.
//
// FTP has no encryption: the password and the files cross the network
// readable. Keep it to a network you trust, or use SFTP (SSH), which reaches
// the whole card encrypted.
//
// Console: ftp, ftp on, ftp off, ftp kick, ftp passwd [N], ftp log on|off
// (the log shows each command and reply, for working out a client's trouble).
// Core 0 only.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FTP_PORT            21
#define FTP_SOCKET_CONTROL  4               // W5500 sockets (0 DHCP; 1 ping, DNS; 2 SSH; 3 telnet or SSH; 6, 7 web)
#define FTP_SOCKET_DATA     5
#define FTP_ROOT            "/ftproot"      // what the client sees as "/"
#define FTP_IDLE_MINUTES    5
#define FTP_EEPROM_ADDR     0x0F80          // password record (telnet's is at 0x0FC0)
#define FTP_PASV_PORT_FIRST 50000           // passive-mode data ports: this one and the next 15

// Call regularly (main.c's background tasks): commands and transfers
void ftpd_task(void);

// For 'security report': on or off, and the password's hash iterations (0: none)
bool     ftpd_running(void);
uint32_t ftpd_iterations(void);

// Console: 'ftp ...'. Returns true if the line was handled.
bool ftpd_handle(const char *line);
// shredx's Settings: set the password, or "" to remove it (which stops the
// server). PWSTORE_SET, _REMOVED or _FAILED (pwstore.h); msg says what happened.
int ftpd_set_password(const char *text, char *msg, size_t n);

#endif // FTPD_H
