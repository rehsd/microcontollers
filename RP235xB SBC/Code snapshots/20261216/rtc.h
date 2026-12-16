#ifndef RTC_H
#define RTC_H

// DS3231 real-time clock on the shared I2C bus (address 0x68).
// Console: 'date' shows the date/time, 'date set YYYY-MM-DD HH:MM[:SS]' sets it.

#include <stdint.h>
#include <stdbool.h>

#define RTC_ADDR    0x68

typedef struct {
    uint16_t year;      // 2000-2199
    uint8_t  month;     // 1-12
    uint8_t  day;       // 1-31
    uint8_t  hour;      // 0-23
    uint8_t  minute;    // 0-59
    uint8_t  second;    // 0-59
} rtc_datetime_t;

// Check the RTC is present. Call once at startup, after i2cbus_init().
bool rtc_init(void);
bool rtc_present(void);

bool rtc_get(rtc_datetime_t *t);            // read the current date/time
bool rtc_set(const rtc_datetime_t *t);      // set it (also clears the power-lost flag)

// True if the clock stopped at some point (battery flat or removed), so the
// time can't be trusted until it is set again
bool rtc_lost_power(void);

// DS3231's built-in temperature sensor (0.25 C resolution)
bool rtc_temperature(float *celsius);

// 0 = Sunday ... 6 = Saturday
int rtc_weekday(const rtc_datetime_t *t);

// If 'line' is a date command, handle it and return true
bool rtc_handle(const char *line);

#endif // RTC_H
