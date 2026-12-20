#ifndef SETTINGS_H
#define SETTINGS_H

// Board settings kept in the EEPROM: the W5500's SPI speed, the PSRAM's
// clock and the services started at power-on. One 8-byte record at
// SETTINGS_EEPROM_ADDR:
//   'B' 'S' version(1) w5500(MHz x 4, 0 = default) psram(mode)
//   services(SVC_* bits) web(WEB_HOW_*) check
// The other settings (volume, mouse speed, time zone, logins) keep records
// of their own in their modules. shredx's Settings app (gui_settings.c)
// changes all of them in one place.
//
// The PSRAM's clock is set before anything else uses the PSRAM, so a change
// takes effect at the next restart. The W5500's speed changes at once
// ('net spi MHZ', which checks it first) and is used again after a restart.

#include <stdbool.h>
#include <stdint.h>

#define SETTINGS_EEPROM_ADDR    0x0E38      // 8 bytes (the mouse speed is at 0x0E40)

// PSRAM clock choices. clk_sys is 252 MHz and the clock is clk_sys divided by
// a whole number, so the choices are 126 MHz (/2) and 84 MHz (/3).
enum {
    PSRAM_SPEED_FAST  = 0,      // 126 MHz: the default; faster than the APS6404L's
                                // 109 MHz rating at 3.3 V, but tested on this board
    PSRAM_SPEED_RATED = 1,      // 84 MHz: within the chip's rating at 3.3 V
};

void     settings_init(void);               // after eeprom_init(): read the record

// ---- Advanced (Settings > Advanced) ----
#define ADV_SD_N    3                       // SD card speeds: 21, 12.6, 8.4 MHz
#define ADV_HANG_N  4                       // restart if hung: off, 30, 60, 120 s
enum { ADV_TRIAL_NONE, ADV_TRIAL_NEW, ADV_TRIAL_BOOTED };       // (the record's trial byte)
enum { ADV_TRIAL_STATE_NONE, ADV_TRIAL_STATE_ASK, ADV_TRIAL_STATE_FELL_BACK };
int         settings_sd_speed(void);                // index
uint32_t    settings_sd_speed_hz(int index);
const char *settings_set_sd_speed(int index, uint32_t *actual);   // tried on the card; NULL if in use and saved
int         settings_hang(void);                    // index
int         settings_hang_seconds(int index);       // 0: off
const char *settings_set_hang(int index);           // NULL if saved (and in use)
// A new PSRAM speed, tried: saved with the old one kept; the caller then
// restarts the board. The start-up after it asks for it to be kept
const char *settings_psram_trial(int speed);
int         settings_trial_state(void);             // ADV_TRIAL_STATE_*
uint32_t    settings_trial_ms_left(void);
void        settings_trial_keep(void);
void        settings_trial_undo(bool restart);      // the old speed back (from the next start-up; restart: now)
void        settings_set_reboot_hook(void (*fn)(void));   // main.c: a tidy restart, for a trial not answered
void        settings_trial_seen(void);              // (the "it fell back" note has been shown)
void        settings_task(void);                    // the main loop: a trial not answered in time goes back
// Before the I2C bus is set up (psramctl_init, at the very start): reads the
// record straight from the EEPROM. PSRAM_SPEED_FAST if there's none.
int      settings_psram_speed_early(void);

int      settings_psram_speed(void);        // the saved choice (used after a restart)
bool     settings_set_psram_speed(int speed);   // save; false if the EEPROM didn't take it
uint32_t settings_w5500_hz(void);           // the saved SPI speed, 0 = the default (W5500_SPI_HZ)
bool     settings_set_w5500_hz(uint32_t hz);    // save (0 = back to the default)

// Network services started at power-on (end of start-up, before
// \AUTOEXEC.BAT), as if 'telnet on' and the like were typed. Each still needs
// its password. Telnet and SSH share a socket, so only one of them can be
// chosen. Console: 'autostart'; shredx's Settings has the same.
#define SVC_TELNET  0x01
#define SVC_FTP     0x02
#define SVC_WEB     0x04
#define SVC_SSH     0x08
#define SVC_ALL     0x0F
enum { WEB_HOW_HTTP = 1, WEB_HOW_HTTPS = 2, WEB_HOW_BOTH = 3 };
uint8_t     settings_services(void);                    // SVC_* bits
const char *settings_set_service(int svc_bit, bool on); // NULL if saved, else why not
int         settings_web_how(void);                     // WEB_HOW_*
bool        settings_set_web_how(int how);
const char *settings_web_command(void);                 // "web on https" and so on
void        settings_start_services(void);
bool        settings_handle(const char *line);          // 'autostart'

#endif // SETTINGS_H
