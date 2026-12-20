#ifndef LOGIN_H
#define LOGIN_H

// Login for the local consoles: the USB serial port (Tera Term) and the USB
// keyboard + HDMI screen. Telnet and the web page have passwords of their own.
//
//   login              show the setting
//   login passwd [N]   set (or remove) the console password: a salted hash in
//                      the EEPROM, like the others; N = hash iterations
//   login on | off     ask for it on the local consoles, or not
//   login idle MIN     lock a console after MIN minutes without a key (0: never)
//   lock               lock this console now
//
// The setting, the idle time and the password are kept in the EEPROM, not on
// the SD card, so a card edited on a PC can't turn the login off. With login
// on, both local consoles are locked at the end of start-up (after
// \AUTOEXEC.BAT); while one is locked nothing is shown on it but the password
// prompt, and its screen and scrollback are cleared. Five wrong passwords in a
// row pause the checks for 30 seconds, and every attempt is announced on the
// other consoles.
//
// Forgotten password: telnet or the web Console tab (with their own
// passwords) can run 'login off'. Failing that, a firmware built with
// LOGIN_RECOVERY defined starts with the consoles unlocked.
//
// Core 0.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOGIN_EEPROM_ADDR   0x0EB8          // password record, 64 bytes
#define LOGIN_SET_ADDR      0x0EF8          // settings, 8 bytes (the HTTPS key is at 0x0F00)
#define LOGIN_TRIES         5
#define LOGIN_PAUSE_MS      30000
#define LOGIN_IDLE_DEFAULT  0               // minutes

enum { LOGIN_OK, LOGIN_WRONG, LOGIN_WAIT };

// End of start-up (main.c, before the first prompt): lock the local consoles if login is on
void login_start(void);

bool     login_enabled(void);
bool     login_lockable(int session);       // CONSOLE_SERIAL and CONSOLE_LOCAL
uint32_t login_idle_ms(void);               // 0: no idle lock

// A password typed at a locked console. LOGIN_WAIT: too many wrong ones,
// *wait_s seconds to go.
int login_try(int session, const char *typed, int *wait_s);

// For 'security report'
bool     login_password_set(void);
uint32_t login_iterations(void);
int      login_idle_minutes(void);

// Console: 'login ...' and 'lock'. Returns true if the line was handled.
// Settings: set or remove (empty) the password; PWSTORE_* and a message
int login_set_password(const char *text, char *msg, size_t n);

bool login_handle(const char *line);
// The console password, checked without signing in (the AI key: credstore.c)
bool login_check_password(const char *typed);

#endif // LOGIN_H
