#ifndef ADS1115_H
#define ADS1115_H

// TI ADS1115 16-bit, 4-channel ADC on the shared I2C bus (i2cbus.c).
// Single-shot conversions, each input measured against GND, using the
// chip's internal reference (so readings don't depend on the 3V3 rail).
// Inputs must stay between GND and VDD + 0.3 V whatever the range setting.

#include <stdint.h>
#include <stdbool.h>

#define ADS1115_ADDR    0x48        // ADDR pin to GND (VDD = 0x49, SDA = 0x4A, SCL = 0x4B)

// Full-scale range (programmable gain amplifier setting)
typedef enum {
    ADS1115_FSR_6V144 = 0,          // +/-6.144 V, 187.5 uV per count
    ADS1115_FSR_4V096 = 1,          // +/-4.096 V, 125 uV per count
    ADS1115_FSR_2V048 = 2,          // +/-2.048 V, 62.5 uV per count
    ADS1115_FSR_1V024 = 3,          // +/-1.024 V, 31.25 uV per count
    ADS1115_FSR_0V512 = 4,          // +/-0.512 V
    ADS1115_FSR_0V256 = 5,          // +/-0.256 V
} ads1115_fsr_t;

// Check the ADS1115 is present. Call once at startup, after i2cbus_init().
bool ads1115_init(void);
bool ads1115_present(void);

// One conversion of input AIN0-AIN3 against GND. Blocks for about 1.2 ms
// (860 SPS; about 8 ms at 128 SPS, see CFG_DATA_RATE in ads1115.c).
// Return false if the chip is missing or doesn't answer.
bool ads1115_read_raw(unsigned channel, ads1115_fsr_t fsr, int16_t *raw);
bool ads1115_read_volts(unsigned channel, ads1115_fsr_t fsr, float *volts);

#endif // ADS1115_H
