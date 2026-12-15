#ifndef I2CBUS_H
#define I2CBUS_H

// Shared I2C bus for shred OS devices (OLED now; RTC and config flash later).
// Pico 2: I2C1 on GP2 (SDA) / GP3 (SCL).

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define I2CBUS_PIN_SDA      8
#define I2CBUS_PIN_SCL      9
#define I2CBUS_BAUD_HZ      400000      // 400 kHz "fast mode"

// Set up the I2C block and pins. Call once at startup, before any device.
void i2cbus_init(void);

// Write bytes to a device. Returns true if the device acknowledged everything.
bool i2cbus_write(uint8_t addr, const uint8_t *data, size_t len);

// Read bytes from a device. Returns true on success.
bool i2cbus_read(uint8_t addr, uint8_t *data, size_t len);

// Write then read without releasing the bus in between (repeated start).
// The usual way to read a device register: write the register address, read the value.
bool i2cbus_write_read(uint8_t addr, const uint8_t *wdata, size_t wlen,
                       uint8_t *rdata, size_t rlen);

// True if a device answers at this address
bool i2cbus_probe(uint8_t addr);

// Print a table of every device that answers on the bus ('i2cscan' command)
void i2cbus_scan(void);

#endif // I2CBUS_H
