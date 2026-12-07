#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "i2cbus.h"
#include "rtc.h"

// DS3231 registers
#define REG_SECONDS     0x00    // 0x00-0x06: seconds, minutes, hours, weekday, date, month, year
#define REG_STATUS      0x0F
#define REG_TEMP_MSB    0x11
#define RTC_TEMP_OFFSET_C   (-1.9f)     // DS3231 module reads high; set from measurement

#define STATUS_OSF      0x80    // oscillator stop flag: time not valid
#define HOUR_12H        0x40    // hours register: 12-hour mode
#define HOUR_PM         0x20    // hours register (12-hour mode): PM
#define MONTH_CENTURY   0x80    // month register: century (2100+)

static bool present = false;

static const char *weekday_names[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static uint8_t bcd_to_bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
static uint8_t bin_to_bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static bool read_regs(uint8_t reg, uint8_t *buf, size_t n) {
    return i2cbus_write_read(RTC_ADDR, &reg, 1, buf, n);
}

static bool write_regs(uint8_t reg, const uint8_t *data, size_t n) {
    uint8_t buf[1 + 8];
    if (n > 8) return false;
    buf[0] = reg;
    memcpy(&buf[1], data, n);
    return i2cbus_write(RTC_ADDR, buf, n + 1);
}

static bool is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

static int days_in_month(int y, int m) {
    static const uint8_t days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return (m == 2 && is_leap(y)) ? 29 : days[m - 1];
}

static bool valid_datetime(const rtc_datetime_t *t) {
    return t->year >= 2000 && t->year <= 2199 &&
           t->month >= 1 && t->month <= 12 &&
           t->day >= 1 && t->day <= days_in_month(t->year, t->month) &&
           t->hour <= 23 && t->minute <= 59 && t->second <= 59;
}

int rtc_weekday(const rtc_datetime_t *t) {
    // Sakamoto's method: 0 = Sunday
    static const int offset[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (t->month < 1 || t->month > 12) return 0;        // unset clock: avoid a bad index
    int y = t->year - (t->month < 3);
    return (y + y / 4 - y / 100 + y / 400 + offset[t->month - 1] + t->day) % 7;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

bool rtc_init(void) {
    present = i2cbus_probe(RTC_ADDR);
    if (!present) {
        printf("\x1b[38;5;244mRTC: no DS3231 at 0x%02X\x1b[0m\n", RTC_ADDR);
        return false;
    }
    printf("\x1b[38;5;244mRTC: DS3231 at 0x%02X%s\x1b[0m\n", RTC_ADDR,
           rtc_lost_power() ? " (time not set: use 'date set')" : "");
    return true;
}

bool rtc_present(void) { return present; }

bool rtc_get(rtc_datetime_t *t) {
    uint8_t r[7];
    if (!present || !read_regs(REG_SECONDS, r, 7)) return false;

    t->second = bcd_to_bin(r[0] & 0x7F);
    t->minute = bcd_to_bin(r[1] & 0x7F);
    if (r[2] & HOUR_12H) {                              // in case other software set 12-hour mode
        uint8_t h = bcd_to_bin(r[2] & 0x1F);            // 1-12
        t->hour = (uint8_t)((h % 12) + ((r[2] & HOUR_PM) ? 12 : 0));
    } else {
        t->hour = bcd_to_bin(r[2] & 0x3F);
    }
    t->day   = bcd_to_bin(r[4] & 0x3F);
    t->month = bcd_to_bin(r[5] & 0x1F);
    t->year  = (uint16_t)(2000 + bcd_to_bin(r[6]) + ((r[5] & MONTH_CENTURY) ? 100 : 0));
    return true;
}

bool rtc_set(const rtc_datetime_t *t) {
    if (!present || !valid_datetime(t)) return false;

    uint8_t r[7] = {
        bin_to_bcd(t->second),
        bin_to_bcd(t->minute),
        bin_to_bcd(t->hour),                            // 24-hour mode
        (uint8_t)(rtc_weekday(t) + 1),                  // 1 = Sunday ... 7 = Saturday
        bin_to_bcd(t->day),
        (uint8_t)(bin_to_bcd(t->month) | (t->year >= 2100 ? MONTH_CENTURY : 0)),
        bin_to_bcd((uint8_t)(t->year % 100)),
    };
    if (!write_regs(REG_SECONDS, r, 7)) return false;

    // Clear the oscillator-stop flag now that the time is valid
    uint8_t status;
    if (!read_regs(REG_STATUS, &status, 1)) return false;
    status &= ~STATUS_OSF;
    return write_regs(REG_STATUS, &status, 1);
}

bool rtc_lost_power(void) {
    uint8_t status;
    if (!present || !read_regs(REG_STATUS, &status, 1)) return false;
    return status & STATUS_OSF;
}

bool rtc_temperature(float *celsius) {
    uint8_t r[2];
    if (!present || !read_regs(REG_TEMP_MSB, r, 2)) return false;
    *celsius = (int8_t)r[0] + (r[1] >> 6) * 0.25f + RTC_TEMP_OFFSET_C;
    return true;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void show_date(void) {
    rtc_datetime_t t;
    if (!rtc_get(&t)) {
        printf(ANSI_RED "Could not read the RTC" ANSI_RESET "\n");
        return;
    }
    printf("%04u-%02u-%02u %02u:%02u:%02u  %s\n",
           t.year, t.month, t.day, t.hour, t.minute, t.second, weekday_names[rtc_weekday(&t)]);

    if (rtc_lost_power()) {
        printf(ANSI_YELLOW "The clock lost power at some point; this time may be wrong." ANSI_RESET
               " Set it with: date set YYYY-MM-DD HH:MM:SS\n");
    }
}

static void set_date(const char *args) {
    int y, mo, d, h, mi, s = 0;
    int n = sscanf(args, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s);
    if (n < 5) {
        printf(ANSI_RED "Usage: date set YYYY-MM-DD HH:MM[:SS]" ANSI_RESET
               "  (24-hour time, e.g. date set 2026-11-28 14:30:00)\n");
        return;
    }
    rtc_datetime_t t = {
        .year = (uint16_t)y, .month = (uint8_t)mo, .day = (uint8_t)d,
        .hour = (uint8_t)h, .minute = (uint8_t)mi, .second = (uint8_t)s,
    };
    if (y < 2000 || y > 2199 || !valid_datetime(&t)) {
        printf(ANSI_RED "Invalid date or time" ANSI_RESET " (year 2000-2199, 24-hour time)\n");
        return;
    }
    if (!rtc_set(&t)) {
        printf(ANSI_RED "Could not set the RTC" ANSI_RESET "\n");
        return;
    }
    printf("Clock set: ");
    show_date();
}

bool rtc_handle(const char *line) {
    if (strncmp(line, "date", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return false;

    if (!present) {
        printf(ANSI_RED "No RTC found" ANSI_RESET " (DS3231 at 0x%02X; try 'i2cscan')\n", RTC_ADDR);
        return true;
    }

    const char *args = line + 4;
    while (*args == ' ') args++;

    if (*args == '\0') {
        show_date();
    } else if (strncmp(args, "set", 3) == 0 && (args[3] == ' ' || args[3] == '\0')) {
        set_date(args + 3);
    } else {
        printf(ANSI_RED "Usage:" ANSI_RESET " date  |  date set YYYY-MM-DD HH:MM[:SS]\n");
    }
    return true;
}
