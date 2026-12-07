#include <stdio.h>
#include "pico/stdlib.h"
#include "i2cbus.h"
#include "ads1115.h"

// Registers
#define REG_CONVERSION      0x00
#define REG_CONFIG          0x01

// Config register fields
#define CFG_OS              0x8000                              // write 1: start; reads 1 when idle
#define CFG_MUX_SINGLE(ch)  ((uint16_t)((4u + (ch)) << 12))     // AINx against GND
#define CFG_PGA(fsr)        ((uint16_t)((unsigned)(fsr) << 9))
#define CFG_MODE_SINGLE     0x0100                              // single-shot, then power down
#define CFG_DR_128SPS       0x0080                              // 128 samples/s: 7.8 ms per conversion
#define CFG_DR_860SPS       0x00E0                              // 860 samples/s: 1.2 ms per conversion

// Conversion rate: 860 SPS reads all four rails in about 5 ms (fits inside a
// 60 Hz video frame); 128 SPS is a little quieter but takes about 32 ms
#define CFG_DATA_RATE       CFG_DR_860SPS
#define CFG_COMP_DISABLE    0x0003                              // comparator off, ALERT/RDY unused

#define CONVERSION_TIMEOUT_US   20000       // well over one conversion at either rate
#define POLL_INTERVAL_US        200

static bool present = false;

static const float fsr_volts[] = { 6.144f, 4.096f, 2.048f, 1.024f, 0.512f, 0.256f };

// ---------------------------------------------------------------------------
// Low level
// ---------------------------------------------------------------------------

static bool write_reg(uint8_t reg, uint16_t value) {
    uint8_t buf[3] = { reg, (uint8_t)(value >> 8), (uint8_t)(value & 0xFF) };
    return i2cbus_write(ADS1115_ADDR, buf, 3);
}

static bool read_reg(uint8_t reg, uint16_t *value) {
    uint8_t buf[2];
    if (!i2cbus_write_read(ADS1115_ADDR, &reg, 1, buf, 2)) return false;
    *value = (uint16_t)((buf[0] << 8) | buf[1]);    // big-endian
    return true;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

bool ads1115_init(void) {
    present = i2cbus_probe(ADS1115_ADDR);
    printf("\x1b[38;5;244mADC: %s at 0x%02X\x1b[0m\n",
           present ? "ADS1115" : "no ADS1115", ADS1115_ADDR);
    return present;
}

bool ads1115_present(void) { return present; }

bool ads1115_read_raw(unsigned channel, ads1115_fsr_t fsr, int16_t *raw) {
    if (!present || channel > 3 || (unsigned)fsr > ADS1115_FSR_0V256) return false;

    uint16_t cfg = CFG_OS | CFG_MUX_SINGLE(channel) | CFG_PGA(fsr) |
                   CFG_MODE_SINGLE | CFG_DATA_RATE | CFG_COMP_DISABLE;
    if (!write_reg(REG_CONFIG, cfg)) return false;

    // Wait for the conversion: the OS bit reads 0 while converting, 1 when done
    absolute_time_t deadline = make_timeout_time_us(CONVERSION_TIMEOUT_US);
    uint16_t status = 0;
    do {
        sleep_us(POLL_INTERVAL_US);
        if (!read_reg(REG_CONFIG, &status)) return false;
        if (time_reached(deadline)) return false;
    } while (!(status & CFG_OS));

    uint16_t value;
    if (!read_reg(REG_CONVERSION, &value)) return false;
    *raw = (int16_t)value;                          // two's complement
    return true;
}

bool ads1115_read_volts(unsigned channel, ads1115_fsr_t fsr, float *volts) {
    int16_t raw;
    if (!ads1115_read_raw(channel, fsr, &raw)) return false;
    *volts = raw * fsr_volts[fsr] / 32768.0f;
    return true;
}
