#ifndef NTP_H
#define NTP_H

// Setting the DS3231 from a time server on the network (SNTP, RFC 4330).
//
//   ntp [SERVER]              set the clock now (default pool.ntp.org); waits
//                             up to 20 s for the network, so it works as a
//                             line in \AUTOEXEC.BAT
//   ntp zone                  show the time zone the clock is kept in
//   ntp zone HOURS [RULE]     set it: hours from UTC (-6, 5.5, ...) and the
//                             daylight saving rule: us, eu or none
//
// The DS3231 keeps local time (as 'date set' and the file times always have),
// so the zone is applied when the clock is set. The zone is saved in the
// EEPROM (4 bytes at NTP_EEPROM_ADDR). Daylight saving is worked out at the
// moment of setting: the clock moves to or from daylight time the next time
// 'ntp' runs (at the next start-up, if it is in AUTOEXEC.BAT).
//
// The query uses the DNS lookup's W5500 socket: both run only inside commands,
// one at a time.

#include <stdbool.h>
#include <stdint.h>

#define NTP_EEPROM_ADDR     0x0F38              // below the audio volume (0x0F3C)
#define NTP_DEFAULT_SERVER  "pool.ntp.org"

// Background work to run while 'ntp' waits for the network (DHCP needs it)
void ntp_set_idle_hook(void (*fn)(void));

// Read the saved zone; call once after eeprom_init()
void ntp_init(void);

bool ntp_handle(const char *line);
// The time zone: offset from UTC in quarter hours (-48..56) and the daylight
// saving rule (0 none, 1 US, 2 EU). Setting it saves it in the EEPROM (false:
// not saved); the clock follows the next time 'ntp' runs.
void ntp_get_zone(int *quarters, int *rule);
bool ntp_set_zone(int quarters, int rule);

// Local time (as the RTC and the SD card's file dates keep it, counted in
// seconds since 1970 as if it were UTC) to Unix time, and back, with the
// saved zone and its daylight rule. For SFTP, which gives file times in UTC.
int64_t ntp_local_to_utc(int64_t local);
int64_t ntp_utc_to_local(int64_t utc);

#endif // NTP_H
