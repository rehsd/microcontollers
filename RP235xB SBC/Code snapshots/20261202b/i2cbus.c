#include <stdio.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "console.h"
#include "i2cbus.h"

#define I2CBUS          i2c1
#define I2C_TIMEOUT_US  5000        // per transfer; stops a stuck bus from hanging

void i2cbus_init(void) {
    uint actual = i2c_init(I2CBUS, I2CBUS_BAUD_HZ);
    gpio_set_function(I2CBUS_PIN_SDA, GPIO_FUNC_I2C);
    gpio_set_function(I2CBUS_PIN_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(I2CBUS_PIN_SDA);   // weak internal pull-ups; modules usually add stronger ones
    gpio_pull_up(I2CBUS_PIN_SCL);

    printf("\x1b[38;5;244mI2C: i2c1 on GP%d (SDA) / GP%d (SCL), %u kHz\x1b[0m\n",
           I2CBUS_PIN_SDA, I2CBUS_PIN_SCL, actual / 1000);
}

bool i2cbus_write(uint8_t addr, const uint8_t *data, size_t len) {
    int n = i2c_write_timeout_us(I2CBUS, addr, data, len, false, I2C_TIMEOUT_US + 100 * len);
    return n == (int)len;
}

bool i2cbus_read(uint8_t addr, uint8_t *data, size_t len) {
    int n = i2c_read_timeout_us(I2CBUS, addr, data, len, false, I2C_TIMEOUT_US + 100 * len);
    return n == (int)len;
}

bool i2cbus_write_read(uint8_t addr, const uint8_t *wdata, size_t wlen,
                       uint8_t *rdata, size_t rlen) {
    // nostop = true: keep the bus, so the read follows with a repeated start
    int n = i2c_write_timeout_us(I2CBUS, addr, wdata, wlen, true, I2C_TIMEOUT_US + 100 * wlen);
    if (n != (int)wlen) return false;
    n = i2c_read_timeout_us(I2CBUS, addr, rdata, rlen, false, I2C_TIMEOUT_US + 100 * rlen);
    return n == (int)rlen;
}

bool i2cbus_probe(uint8_t addr) {
    uint8_t dummy;
    return i2c_read_timeout_us(I2CBUS, addr, &dummy, 1, false, I2C_TIMEOUT_US) >= 0;
}

// Addresses 0x00-0x07 and 0x78-0x7F are reserved by the I2C standard
static bool reserved_addr(uint8_t addr) {
    return (addr & 0x78) == 0 || (addr & 0x78) == 0x78;
}

void i2cbus_scan(void) {
    printf("\nI2C scan (i2c1, GP%d/GP%d):\n", I2CBUS_PIN_SDA, I2CBUS_PIN_SCL);
    printf("     0  1  2  3  4  5  6  7  8  9  A  B  C  D  E  F\n");

    int found = 0;
    for (int addr = 0; addr < 0x80; addr++) {
        if (addr % 16 == 0) printf("%02X ", addr);

        if (reserved_addr(addr)) {
            printf("   ");
        } else if (i2cbus_probe(addr)) {
            printf(" " ANSI_BGREEN "%02X" ANSI_RESET, addr);
            found++;
        } else {
            printf(" --");
        }
        if (addr % 16 == 15) printf("\n");
    }
    printf("%d device%s found\n\n", found, found == 1 ? "" : "s");
}
