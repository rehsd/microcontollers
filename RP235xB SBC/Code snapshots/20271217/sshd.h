#ifndef SSHD_H
#define SSHD_H

// SSH server: an encrypted console and file transfer over the network (TCP
// port 22). Off until 'ssh on' (put that in \AUTOEXEC.BAT to have it on from
// start-up).
//
// Two connections at a time, on W5500 sockets 3 and 2. Each is either the
// console (one at a time: it uses telnet's console session) or the file
// server, SFTP (sftp.c: the whole SD card; sftp, scp, WinSCP, FileZilla).
// Socket 3 is telnet's too, so only one of the two servers can be on: 'ssh
// on' turns telnet off, and 'telnet on' refuses while SSH is on.
//
// Signing in is by password: a salted hash in the EEPROM (pwstore.c), as for
// telnet. There must be one: without it the server refuses to start. Three
// wrong passwords and the client is disconnected; every attempt is announced
// on the other consoles and kept in the security log.
//
// The board proves who it is with its host key (ECDSA P-256), kept in the
// EEPROM and made the first time 'ssh on' runs. The first time a PC connects
// it shows the key's fingerprint: compare it with what 'ssh' prints here.
//
// What's offered (SSH 2 only):
//   key exchange  curve25519-sha256, ecdh-sha2-nistp256, with OpenSSH's
//                 "strict" key exchange (the fix for the Terrapin attack)
//   host key      ecdsa-sha2-nistp256
//   encryption    chacha20-poly1305@openssh.com, aes256-gcm@openssh.com,
//                 aes128-gcm@openssh.com (each also authenticates)
// OpenSSH (Windows' built-in ssh too), PuTTY 0.76+ and Tera Term 5 have them.
//
// The work is split like HTTPS (tls.h): core 0 moves bytes between the W5500
// and core 1, checks passwords, runs the console and the file server (the SD
// card is core 0's); core 1 does all of the SSH protocol and its
// cryptography, on the stack and random numbers tls.c lends it.
//
// Console: ssh, ssh on, ssh off, ssh kick, ssh passwd [N], ssh newkey; and
// 'exit' (or 'logout') in an SSH or telnet session signs out.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SSH_PORT            22
#define SSH_CONNS           2               // connections at a time
#define SSH_SOCKET_LIST     { 3, 2 }        // their W5500 sockets: 3 is telnet's, 2 was the web server's
#ifndef SSH_IDLE_MINUTES
#define SSH_IDLE_MINUTES    10              // a client that sends nothing for this long is dropped
#endif
#ifndef SSH_LOGIN_SECONDS
#define SSH_LOGIN_SECONDS   60              // time allowed to sign in
#endif
#define SSH_LOGIN_TRIES     3
#define SSH_EEPROM_ADDR     0x0E78          // password record, 64 bytes (the console login's is at 0x0EB8)
#define SSH_KEY_ADDR        0x0E48          // host key record, 37 bytes

// Call regularly (main.c's background tasks)
void sshd_task(void);

// For 'security report', and telnet (which shares the socket)
bool        sshd_running(void);
uint32_t    sshd_iterations(void);          // the password's hash iterations (0: none)
const char *sshd_fingerprint(void);         // "SHA256:..." once 'ssh on' has run, else ""

// For netstat: "SSH", "SSH shell" or "SSH SFTP" for a socket SSH is using, or NULL
const char *sshd_socket_use(int sock);

// Console: 'ssh ...', and 'exit' / 'logout'. Returns true if the line was handled.
bool sshd_handle(const char *line);
// shredx's Settings: set the password, or "" to remove it (which stops the
// server). PWSTORE_SET, _REMOVED or _FAILED (pwstore.h); msg says what happened.
int sshd_set_password(const char *text, char *msg, size_t n);

#endif // SSHD_H
