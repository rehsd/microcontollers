#ifndef EEPROM_H
#define EEPROM_H

// AT24C32 serial EEPROM (4 KB) on the shared I2C bus.
// Console: 'eeread ADDR [LEN]', 'eewrite ADDR BYTES...', 'eeprom' (help/info).

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define EEPROM_ADDR         0x57        // DS3231 module default (A0-A2 pads open)
#define EEPROM_SIZE         4096        // AT24C32 = 32 Kbit
#define EEPROM_PAGE_SIZE    32          // a single write must stay within one page

// Check the EEPROM is present. Call once at startup, after i2cbus_init().
bool eeprom_init(void);
bool eeprom_present(void);

// Read/write any number of bytes. Writes are split into page-sized pieces
// and wait for each to finish (up to ~5 ms per page). Return false on error
// or if the range goes past the end of the EEPROM.
bool eeprom_read(uint16_t addr, uint8_t *data, size_t len);
bool eeprom_write(uint16_t addr, const uint8_t *data, size_t len);

// Anywhere in a chip of up to 64 KB (no 4 KB limit): eebackup.c
bool eeprom_read_any(uint32_t addr, uint8_t *data, size_t len);
bool eeprom_write_any(uint32_t addr, const uint8_t *data, size_t len);

// If 'line' is an EEPROM command, handle it and return true
bool eeprom_handle(const char *line);

#endif // EEPROM_H
