#ifndef SECURITY_H
#define SECURITY_H

// 'security': the board's security, checked in one place.
//
//   security report   two parts. From the network: each service, its password
//                     and encryption, the HTTPS certificate, the board's
//                     address, the scheduler and the clock, and what
//                     \AUTOEXEC.BAT starts. With the board in hand: the local
//                     consoles, the SD card, the EEPROM, and the RP2350's own
//                     protections (secure boot, BOOTSEL USB boot, the SWD debug
//                     port, the glitch detectors), read from its OTP. Each is
//                     marked OK, NOTE or WARN, with what to do about it.
//
// Only looks: it changes nothing. Core 0.

#include <stdbool.h>

// Console: 'security ...'. Returns true if the line was handled.
bool security_handle(const char *line);

#endif // SECURITY_H
