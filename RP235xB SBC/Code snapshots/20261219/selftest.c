// selftest.c - full system self-test for regression checks (shred OS)
//
// Runs a pass/fail check on the MCU and every subsystem on the RP235xB SBC:
//
//   MCU     chip/package, core voltage, clocks (hardware frequency counter),
//           temperature, core 1 response, SRAM, flash XIP, DMA
//   Power   5V0 and 3V3 rails (ADS1115)
//   I2C     all five devices answer; RTC running and keeping time, EEPROM
//           write/read/restore, OLED
//   Audio   WM8960 present and the I2S stream running at 48 kHz (PIO + DMA)
//   Video   HSTX running at 60 Hz, HDMI hot-plug state
//   SPI0    LCD ready, W5500 version register (proves SPI0 reads)
//   SD      card present, sector 0, single- vs multi-block reads match, speed
//   PSRAM   size, clock, data bus, address bus, fill patterns
//   GPIO    USB host power switch fault line
//
// Result codes: PASS, WARN (works, but something to look at), FAIL, SKIP.
// Every test is non-destructive (see selftest.h).
//
// Core 1 check: needs multicore_lockout_victim_init() at the top of core1_entry()
// in main.c; without it the test reports WARN with that hint.

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "hardware/structs/sysinfo.h"
#include "hardware/regs/addressmap.h"

#include "selftest.h"
#include "gui.h"
#include "console.h"
#include "gpioctl.h"
#include "i2cbus.h"
#include "sysmon.h"
#include "ads1115.h"
#include "rtc.h"
#include "eeprom.h"
#include "oled.h"
#include "wm8960.h"
#include "video.h"
#include "lcd.h"
#include "spibus.h"
#include "sdcard.h"
#include "psramctl.h"
#include "ppool.h"

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

#define CLOCK_TOL_PCT       0.5f    // measured clock vs expected

#define V5_PASS_LO  4.65f           // 5V0 rail
#define V5_PASS_HI  5.25f
#define V5_WARN_LO  4.40f
#define V5_WARN_HI  5.50f
#define V3_PASS_LO  3.20f           // 3V3 rail
#define V3_PASS_HI  3.40f
#define V3_WARN_LO  3.10f
#define V3_WARN_HI  3.50f

#define TEMP_WARN_C     70.0f       // MCU temperature
#define TEMP_FAIL_C     85.0f

#define AUDIO_RATE      48000
#define AUDIO_TOL_PCT   8.0f        // frames are counted 256 at a time

#define VIDEO_HZ        60.0f
#define VIDEO_TOL_HZ    1.0f
#define VIDEO_FRAMES    15          // frames timed for the rate check

#define SD_MIN_MBPS     1.5f        // multi-block read speed below this = WARN
#define EEPROM_TEST_ADDR (EEPROM_SIZE - 16)     // last 16 bytes, restored afterwards

#define W5500_VERSION   0x04
#define W5500_SPI_HZ    10000000

#define SRAM_TEST_KB_QUICK  16
#define SRAM_TEST_KB_FULL   64
#define SRAM_RESERVE_KB     8       // heap left free (USB, printf)
#define PSRAM_TEST_KB_QUICK 256     // full test covers all free PSRAM

// ---------------------------------------------------------------------------
// Result reporting
// ---------------------------------------------------------------------------

typedef enum { ST_PASS, ST_WARN, ST_FAIL, ST_SKIP } st_status_t;

static struct {
    int  count[4];
    bool quiet;
} st;

// Result line: group, name, status tag, then the detail. The detail starts in
// column 37 (RESULT_DETAIL_COL); if it doesn't fit in the 79 columns, it wraps
// at spaces and the continuation lines line up under it.
#define RESULT_DETAIL_COL   36          // "  " + 6 + " " + 20 + " " + 4 + "  "
#define RESULT_LINE_MAX     79          // the HDMI console is 80 columns

static void result(st_status_t s, const char *group, const char *name, const char *fmt, ...) {
    st.count[s]++;
    if (st.quiet && (s == ST_PASS || s == ST_SKIP)) return;

    static const char *const tag[4] = {
        ANSI_BGREEN "PASS", ANSI_BYELLOW "WARN", ANSI_BRED "FAIL", ANSI_GRAY "SKIP"
    };
    printf("  %-6s %-20s %s" ANSI_RESET "  ", group, name, tag[s]);

    char detail[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof detail, fmt, ap);
    va_end(ap);

    const int width = RESULT_LINE_MAX - RESULT_DETAIL_COL;
    const char *p = detail;
    bool first = true;
    while (*p) {
        int len = (int)strlen(p);
        int take = len;
        if (len > width) {
            take = width;
            while (take > 0 && p[take] != ' ') take--;     // last space that fits
            if (take == 0) take = width;                    // one long word: split it
        }
        if (!first) printf("\n%*s", RESULT_DETAIL_COL, "");
        printf("%.*s", take, p);
        first = false;
        p += take;
        while (*p == ' ') p++;                              // no leading space on the next line
    }
    printf("\n");
}

// Shared scratch buffer: DMA test and SD reads (8 KB = 16 sectors), from
// the heap only while those tests run (internal RAM is scarce)
#define SCRATCH_BYTES   8192
static uint8_t *scratch;

static inline float fabsf_(float x) { return x < 0 ? -x : x; }

// ---------------------------------------------------------------------------
// MCU
// ---------------------------------------------------------------------------

static void test_chip(void) {
    uint32_t id  = sysinfo_hw->chip_id;
    unsigned rev = (id & SYSINFO_CHIP_ID_REVISION_BITS) >> SYSINFO_CHIP_ID_REVISION_LSB;
    bool qfn80   = (sysinfo_hw->package_sel & SYSINFO_PACKAGE_SEL_BITS) == 0;
#ifdef __riscv
    const char *cpu = "Hazard3 RISC-V";
#else
    const char *cpu = "Cortex-M33";
#endif
    result(qfn80 ? ST_PASS : ST_FAIL, "MCU", "Chip / package",
           "RP235x rev %u, %s, %s cores", rev, qfn80 ? "QFN-80 (B)" : "QFN-60 (A) - expected B", cpu);
}

static float vreg_volts(enum vreg_voltage v) {
    return (v <= VREG_VOLTAGE_1_30) ? 0.55f + 0.05f * (float)v : 0.0f;
}

static void test_vreg(void) {
    enum vreg_voltage v = vreg_get_voltage();
#if VIDEO_SYS_CLOCK_MHZ == 252
    enum vreg_voltage want = VREG_VOLTAGE_1_20;
#else
    enum vreg_voltage want = VREG_VOLTAGE_DEFAULT;
#endif
    result(v == want ? ST_PASS : ST_FAIL, "MCU", "Core regulator",
           "set to %.2f V (expected %.2f V)", vreg_volts(v), vreg_volts(want));
}

static void test_clocks(void) {
#if VIDEO_SYS_CLOCK_MHZ == 252
    uint32_t want_sys = 252000000u, want_peri = 126000000u, want_hstx = 126000000u;
#elif VIDEO_SYS_CLOCK_MHZ == 126
    uint32_t want_sys = 126000000u, want_peri = 126000000u, want_hstx = 126000000u;
#else
    uint32_t want_sys = clock_get_hz(clk_sys), want_peri = clock_get_hz(clk_peri), want_hstx = clock_get_hz(clk_hstx);
#endif
    const struct { const char *name; uint fc_src; clock_handle_t clk; uint32_t want; } c[] = {
        { "sys",  CLOCKS_FC0_SRC_VALUE_CLK_SYS,  clk_sys,  want_sys  },
        { "peri", CLOCKS_FC0_SRC_VALUE_CLK_PERI, clk_peri, want_peri },
        { "hstx", CLOCKS_FC0_SRC_VALUE_CLK_HSTX, clk_hstx, want_hstx },
        { "usb",  CLOCKS_FC0_SRC_VALUE_CLK_USB,  clk_usb,  48000000u },
        { "adc",  CLOCKS_FC0_SRC_VALUE_CLK_ADC,  clk_adc,  48000000u },
    };

    char detail[120];
    int  n = 0;
    const char *bad = NULL;
    for (size_t i = 0; i < count_of(c); i++) {
        float meas = (float)frequency_count_khz(c[i].fc_src) / 1000.0f;     // MHz
        float want = (float)c[i].want / 1e6f;
        bool  ok   = clock_get_hz(c[i].clk) == c[i].want &&
                     fabsf_(meas - want) <= want * CLOCK_TOL_PCT / 100.0f;
        if (!ok && !bad) bad = c[i].name;
        n += snprintf(detail + n, sizeof detail - n, "%s %.1f%s ", c[i].name, meas, ok ? "" : "(!)");
    }
    if (bad) {
        result(ST_FAIL, "MCU", "Clocks (measured)", "%sMHz - %s is off", detail, bad);
    } else {
        result(ST_PASS, "MCU", "Clocks (measured)", "%sMHz", detail);
    }
}

static void test_temp(void) {
    float t = sysinfo_read_temp_c();
    st_status_t s = (t > TEMP_FAIL_C || t < -20.0f) ? ST_FAIL :
                    (t > TEMP_WARN_C) ? ST_WARN : ST_PASS;
    result(s, "MCU", "Temperature", "%.1f C", t);
}

// Core 1 must enter its lockout interrupt and acknowledge: proves it is
// running and taking interrupts, whatever it is doing at the time
static void test_core1(void) {
    if (!multicore_lockout_victim_is_initialized(1)) {
        result(ST_WARN, "MCU", "Core 1", "not checked: add multicore_lockout_victim_init() "
               "at the top of core1_entry()");
        return;
    }
    uint64_t t0 = time_us_64();
    if (!multicore_lockout_start_timeout_us(100000)) {
        result(ST_FAIL, "MCU", "Core 1", "no response within 100 ms");
        return;
    }
    uint32_t us = (uint32_t)(time_us_64() - t0);
    multicore_lockout_end_timeout_us(100000);
    result(ST_PASS, "MCU", "Core 1", "responded in %lu us", (unsigned long)us);
}

// Largest heap block that can be allocated now, measured before asking (so a
// large request isn't simply refused). Same method as memtest.
extern char __HeapLimit;
static uint32_t sram_free_bytes(void) {
    struct mallinfo mi = mallinfo();
    uint32_t brk = (uint32_t)sbrk(0);
    uint32_t top = (uint32_t)&__HeapLimit;
    return (top > brk ? top - brk : 0) + (uint32_t)mi.keepcost;
}

// Walking bits on one word, then address-in-address and its inverse.
// Returns the error count; *bad gets the first failing address.
static uint32_t mem_test(volatile uint32_t *p, size_t words, uint32_t *bad) {
    uint32_t errors = 0;
    *bad = 0;
#define CHECK(addr, want) do { if (*(addr) != (want)) { if (!errors++) *bad = (uint32_t)(addr); } } while (0)

    for (int b = 0; b < 32; b++) {
        p[0] = 1u << b;     CHECK(&p[0], 1u << b);
        p[0] = ~(1u << b);  CHECK(&p[0], ~(1u << b));
    }
    for (size_t off = 1; off < words; off <<= 1) p[off] = 0xAAAAAAAAu;     // address lines
    p[0] = 0x55555555u;
    for (size_t off = 1; off < words; off <<= 1) CHECK(&p[off], 0xAAAAAAAAu);

    for (size_t i = 0; i < words; i++) p[i] = (uint32_t)&p[i];
    for (size_t i = 0; i < words; i++) CHECK(&p[i], (uint32_t)&p[i]);
    for (size_t i = 0; i < words; i++) p[i] = ~(uint32_t)&p[i];
    for (size_t i = 0; i < words; i++) CHECK(&p[i], ~(uint32_t)&p[i]);
#undef CHECK
    return errors;
}

static void test_sram(bool quick) {
    uint32_t free_b = sram_free_bytes();
    uint32_t kb = quick ? SRAM_TEST_KB_QUICK : SRAM_TEST_KB_FULL;
    uint32_t max_kb = free_b / 1024 > SRAM_RESERVE_KB ? free_b / 1024 - SRAM_RESERVE_KB : 0;
    if (kb > max_kb) kb = max_kb;
    if (kb < 4) {
        result(ST_WARN, "MCU", "SRAM", "not tested: only %lu KB heap free", (unsigned long)(free_b / 1024));
        return;
    }
    // The free heap can be in pieces (after shredx, a program, the radio):
    // test the biggest piece there is, up to the size wanted
    uint32_t want = kb, *buf = NULL;
    while (kb >= 4) {
        buf = malloc(kb * 1024);
        if (buf) break;
        kb = kb > 8 ? kb - 4 : kb - 1;
    }
    if (!buf) {
        result(ST_WARN, "MCU", "SRAM", "not tested: no free piece of 4 KB (%lu KB free in all)",
               (unsigned long)(free_b / 1024));
        return;
    }
    uint32_t bad, errors = mem_test(buf, kb * 256, &bad);
    free(buf);
    if (errors) {
        result(ST_FAIL, "MCU", "SRAM", "%lu errors in %lu KB, first at %08lX",
               (unsigned long)errors, (unsigned long)kb, (unsigned long)bad);
    } else if (kb < want) {
        result(ST_PASS, "MCU", "SRAM", "%lu KB tested (the biggest free piece), %lu KB heap free",
               (unsigned long)kb, (unsigned long)(free_b / 1024));
    } else {
        result(ST_PASS, "MCU", "SRAM", "%lu KB tested, %lu KB heap free",
               (unsigned long)kb, (unsigned long)(free_b / 1024));
    }
}

// The program image must read the same through the XIP cache and around it
extern char __flash_binary_end;
static void test_flash(void) {
    uint32_t size = (uint32_t)&__flash_binary_end - XIP_BASE;
    uint64_t t0 = time_us_64();
    int diff = memcmp((const void *)XIP_BASE, (const void *)XIP_NOCACHE_NOALLOC_BASE, size);
    uint32_t us = (uint32_t)(time_us_64() - t0);
    if (diff) {
        result(ST_FAIL, "MCU", "Flash (XIP)", "cached and uncached reads differ in the %lu KB image",
               (unsigned long)(size / 1024));
    } else {
        result(ST_PASS, "MCU", "Flash (XIP)", "%lu KB image reads the same cached/uncached (%lu us)",
               (unsigned long)(size / 1024), (unsigned long)us);
    }
}

static void test_dma(void) {
    if (!scratch) { result(ST_SKIP, "MCU", "DMA", "no memory for the test"); return; }
    int ch = dma_claim_unused_channel(false);
    if (ch < 0) {
        result(ST_FAIL, "MCU", "DMA", "no free channel");
        return;
    }
    const uint words = 1024;                          // 4 KB
    uint32_t *src = (uint32_t *)scratch, *dst = src + words;
    for (uint i = 0; i < words; i++) { src[i] = i * 0x9E3779B1u ^ 0x5A5A5A5Au; dst[i] = 0; }

    dma_channel_config c = dma_channel_get_default_config((uint)ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, true);
    uint64_t t0 = time_us_64();
    dma_channel_configure((uint)ch, &c, dst, src, words, true);
    while (dma_channel_is_busy((uint)ch) && time_us_64() - t0 < 10000) tight_loop_contents();
    uint32_t us = (uint32_t)(time_us_64() - t0);
    bool busy = dma_channel_is_busy((uint)ch);
    if (busy) dma_channel_abort((uint)ch);
    dma_channel_unclaim((uint)ch);

    if (busy) {
        result(ST_FAIL, "MCU", "DMA", "channel %d did not finish within 10 ms", ch);
    } else if (memcmp(src, dst, words * 4) != 0) {
        result(ST_FAIL, "MCU", "DMA", "channel %d: copied data does not match", ch);
    } else {
        result(ST_PASS, "MCU", "DMA", "4 KB copied on channel %d in %lu us", ch, (unsigned long)us);
    }
}

// ---------------------------------------------------------------------------
// Power
// ---------------------------------------------------------------------------

static st_status_t band(float v, float plo, float phi, float wlo, float whi) {
    if (v >= plo && v <= phi) return ST_PASS;
    if (v >= wlo && v <= whi) return ST_WARN;
    return ST_FAIL;
}

static void test_rails(void) {
    sysinfo_rails_t r;
    sysinfo_read_rails(&r);
    if (!r.ok) {
        result(ST_FAIL, "Power", "Rails", "ADS1115 read failed");
        return;
    }
    result(band(r.vsys, V5_PASS_LO, V5_PASS_HI, V5_WARN_LO, V5_WARN_HI), "Power", "5V0",
           "%.2f V (%.2f-%.2f)", r.vsys, V5_PASS_LO, V5_PASS_HI);
    result(band(r.v3v3, V3_PASS_LO, V3_PASS_HI, V3_WARN_LO, V3_WARN_HI), "Power", "3V3",
           "%.2f V (%.2f-%.2f)", r.v3v3, V3_PASS_LO, V3_PASS_HI);
}

// ---------------------------------------------------------------------------
// I2C devices
// ---------------------------------------------------------------------------

static void test_i2c_scan(void) {
    const struct { uint8_t addr; const char *name; } dev[] = {
        { WM8960_ADDR,  "WM8960"  },
        { OLED_ADDR,    "OLED"    },
        { ADS1115_ADDR, "ADS1115" },
        { EEPROM_ADDR,  "EEPROM"  },
        { RTC_ADDR,     "RTC"     },
    };
    char missing[64] = "";
    int found = 0;
    for (size_t i = 0; i < count_of(dev); i++) {
        if (i2cbus_probe(dev[i].addr)) {
            found++;
        } else {
            size_t n = strlen(missing);
            snprintf(missing + n, sizeof missing - n, " %s(0x%02X)", dev[i].name, dev[i].addr);
        }
    }
    if (found == (int)count_of(dev)) {
        result(ST_PASS, "I2C", "Bus scan", "%d/%d devices answer", found, (int)count_of(dev));
    } else {
        result(ST_FAIL, "I2C", "Bus scan", "%d/%d answer; missing:%s", found, (int)count_of(dev), missing);
    }
}

// RTC: read at the start, checked against the MCU timer at the end
static bool            rtc_start_ok;
static rtc_datetime_t  rtc_start;
static uint64_t        rtc_start_us;

static uint32_t rtc_secs_of_day(const rtc_datetime_t *t) {
    return (uint32_t)t->hour * 3600u + t->minute * 60u + t->second;
}

static void test_rtc_begin(void) {
    rtc_start_ok = false;
    if (!rtc_present() || !rtc_get(&rtc_start)) {
        result(ST_FAIL, "I2C", "RTC (DS3231)", "not responding");
        return;
    }
    rtc_start_us = time_us_64();
    rtc_start_ok = true;

    float tc = 0.0f;
    bool temp_ok = rtc_temperature(&tc) && tc > 0.0f && tc < 60.0f;
    if (rtc_lost_power()) {
        result(ST_WARN, "I2C", "RTC (DS3231)", "oscillator stopped since the time was set (use 'date set')");
    } else if (rtc_start.year < 2026) {
        result(ST_WARN, "I2C", "RTC (DS3231)", "date not set (%04u)", rtc_start.year);
    } else if (!temp_ok) {
        result(ST_WARN, "I2C", "RTC (DS3231)", "temperature reading %.2f C looks wrong", tc);
    } else {
        result(ST_PASS, "I2C", "RTC (DS3231)", "%04u-%02u-%02u %02u:%02u:%02u, %.2f C",
               rtc_start.year, rtc_start.month, rtc_start.day,
               rtc_start.hour, rtc_start.minute, rtc_start.second, tc);
    }
}

static void test_rtc_end(void) {
    if (!rtc_start_ok) {
        result(ST_SKIP, "I2C", "RTC timekeeping", "RTC not responding");
        return;
    }
    // Need at least ~1.5 s between readings to see the seconds move
    while (time_us_64() - rtc_start_us < 1500000) sleep_ms(10);

    rtc_datetime_t now;
    if (!rtc_get(&now)) {
        result(ST_FAIL, "I2C", "RTC timekeeping", "second read failed");
        return;
    }
    int32_t rtc_s = (int32_t)((rtc_secs_of_day(&now) + 86400u - rtc_secs_of_day(&rtc_start)) % 86400u);
    float   mcu_s = (float)(time_us_64() - rtc_start_us) / 1e6f;
    float   diff  = fabsf_((float)rtc_s - mcu_s);
    result(diff <= 1.0f ? ST_PASS : ST_FAIL, "I2C", "RTC timekeeping",
           "RTC advanced %ld s in %.1f s", (long)rtc_s, mcu_s);
}

// Write the inverse of the current bytes (every bit flips), verify, put them back
static void test_eeprom(void) {
    if (!eeprom_present()) {
        result(ST_FAIL, "I2C", "EEPROM (AT24C32)", "not responding");
        return;
    }
    uint8_t orig[16], inv[16], back[16];
    if (!eeprom_read(EEPROM_TEST_ADDR, orig, sizeof orig)) {
        result(ST_FAIL, "I2C", "EEPROM (AT24C32)", "read failed");
        return;
    }
    for (size_t i = 0; i < sizeof orig; i++) inv[i] = (uint8_t)~orig[i];

    bool wr_ok  = eeprom_write(EEPROM_TEST_ADDR, inv, sizeof inv) &&
                  eeprom_read(EEPROM_TEST_ADDR, back, sizeof back) &&
                  memcmp(back, inv, sizeof inv) == 0;
    bool restored = eeprom_write(EEPROM_TEST_ADDR, orig, sizeof orig) &&
                    eeprom_read(EEPROM_TEST_ADDR, back, sizeof back) &&
                    memcmp(back, orig, sizeof orig) == 0;

    if (!restored) {
        result(ST_FAIL, "I2C", "EEPROM (AT24C32)", "restore failed: bytes %03X-%03X may have changed",
               EEPROM_TEST_ADDR, EEPROM_TEST_ADDR + 15);
    } else if (!wr_ok) {
        result(ST_FAIL, "I2C", "EEPROM (AT24C32)", "write/read-back mismatch at %03X", EEPROM_TEST_ADDR);
    } else {
        result(ST_PASS, "I2C", "EEPROM (AT24C32)", "16 bytes at %03X written, verified, restored",
               EEPROM_TEST_ADDR);
    }
}

static void test_oled(void) {
    result(oled_present() ? ST_PASS : ST_FAIL, "I2C", "OLED (SSD1306)",
           oled_present() ? "present (result shown at the end)" : "not responding");
}

// ---------------------------------------------------------------------------
// Audio, video, LCD
// ---------------------------------------------------------------------------

static void test_audio(void) {
    if (!wm8960_present()) {
        result(ST_FAIL, "Audio", "WM8960 / I2S", "codec not responding");
        return;
    }
    uint32_t f0 = wm8960_frames();
    uint64_t t0 = time_us_64();
    sleep_ms(200);
    float rate = (float)(wm8960_frames() - f0) * 1e6f / (float)(time_us_64() - t0);
    bool ok = fabsf_(rate - AUDIO_RATE) <= AUDIO_RATE * AUDIO_TOL_PCT / 100.0f;
    result(ok ? ST_PASS : ST_FAIL, "Audio", "WM8960 / I2S", "stream at %.0f frames/s (expect %d)",
           rate, AUDIO_RATE);
}

static void test_video(void) {
    if (gpio_get_function(PIN_HDMI_HPD) != GPIO_FUNC_SIO) gpio_init(PIN_HDMI_HPD);   // input
    bool hpd = gpio_get(PIN_HDMI_HPD);
    const char *mon = hpd ? "monitor detected (HPD high)" : "no monitor (HPD low)";

    if (!video_running()) {
        result(ST_FAIL, "Video", "HSTX video output", "not running; %s", mon);
        return;
    }
    // Time VIDEO_FRAMES frames, starting on a frame edge (timeouts so a stall can't hang)
    uint32_t f0 = video_frames();
    uint64_t t0 = time_us_64();
    while (video_frames() == f0 && time_us_64() - t0 < 100000) tight_loop_contents();
    f0 = video_frames();
    t0 = time_us_64();
    while (video_frames() - f0 < VIDEO_FRAMES && time_us_64() - t0 < 500000) tight_loop_contents();
    uint32_t frames = video_frames() - f0;
    float hz = frames ? (float)frames * 1e6f / (float)(time_us_64() - t0) : 0.0f;

    bool ok = fabsf_(hz - VIDEO_HZ) <= VIDEO_TOL_HZ;
    result(ok ? ST_PASS : ST_FAIL, "Video", "HSTX video output", "%.2f Hz %s; %s", hz,
           video_hdmi() ? "HDMI" : "DVI", mon);
}

static void test_lcd(bool quick) {
    if (!lcd_ready()) {
        result(ST_FAIL, "SPI0", "LCD (ILI9341)", "not initialized");
        return;
    }
    if (!quick) {                                     // visual check: red, green, blue
        const uint16_t col[3] = { LCD_RED, LCD_GREEN, LCD_BLUE };
        for (int i = 0; i < 3; i++) {
            lcd_fill_screen(col[i]);
            sleep_ms(150);
        }
        lcd_fill_screen(LCD_BLACK);
    }
    result(ST_PASS, "SPI0", "LCD (ILI9341)", quick ? "ready" : "ready (red/green/blue shown)");
}

// W5500 VERSIONR (common register 0x0039) reads 0x04. The LCD can't be read
// back, so this is the SPI0 read-path test.
static void test_w5500(void) {
    if (gpio_get_function(PIN_W5500_RESET) != GPIO_FUNC_SIO) {   // release reset if nobody drives it
        gpio_init(PIN_W5500_RESET);
        gpio_set_dir(PIN_W5500_RESET, GPIO_OUT);
        gpio_put(PIN_W5500_RESET, 1);
        sleep_ms(50);                                 // PLL lock after reset
    }
    uint8_t tx[3] = { 0x00, 0x39, 0x00 };             // address 0x0039, common block, read, variable length
    uint8_t ver = 0;
    uint32_t hz = spibus_select(SPIBUS_SLOT_W5500, W5500_SPI_HZ);
    spi_write_blocking(SPIBUS_SPI, tx, sizeof tx);
    spi_read_blocking(SPIBUS_SPI, 0x00, &ver, 1);
    spibus_deselect();

    if (ver == W5500_VERSION) {
        result(ST_PASS, "SPI0", "W5500 Ethernet", "version 0x%02X (slot %d, %.1f MHz)",
               ver, SPIBUS_SLOT_W5500, hz / 1e6f);
    } else {
        result(ST_WARN, "SPI0", "W5500 Ethernet", "no response (read 0x%02X) - module fitted?", ver);
    }
}

// ---------------------------------------------------------------------------
// SD card (reads only)
// ---------------------------------------------------------------------------

static void test_sd(bool quick) {
    bool sw = sdcard_detect_switch();
    if (!sdcard_present() && sw) sdcard_init();       // card inserted after boot
    if (!sdcard_present()) {
        if (sw) result(ST_FAIL, "SD", "Card", "card detected but it does not initialize");
        else    result(ST_WARN, "SD", "Card", "no card inserted (SD tests skipped)");
        return;
    }
    uint32_t mb = sdcard_sectors() / 2048;
    if (!sw) {
        result(ST_WARN, "SD", "Card", "%lu MB card works, but the detect switch reads empty",
               (unsigned long)mb);
    } else {
        result(ST_PASS, "SD", "Card", "%lu MB, detect switch OK", (unsigned long)mb);
    }

    // Sector 0
    if (!scratch) { result(ST_SKIP, "SD", "Reads", "no memory for the test"); return; }
    uint8_t *a = scratch, *b = scratch + 4096;
    if (!sdcard_read_sector(0, a)) {
        result(ST_FAIL, "SD", "Sector 0", "read failed");
        return;
    }
    bool sig = a[510] == 0x55 && a[511] == 0xAA;
    result(sig ? ST_PASS : ST_WARN, "SD", "Sector 0",
           sig ? "boot signature 55AA" : "no 55AA signature (card not formatted?)");

    // 8 sectors: one multi-block read vs eight single reads
    bool ok = sdcard_read_sectors(0, 8, a);
    for (uint32_t s = 0; ok && s < 8; s++) ok = sdcard_read_sector(s, b + s * SD_SECTOR_SIZE);
    result(ok && memcmp(a, b, 4096) == 0 ? ST_PASS : ST_FAIL, "SD", "Multi-block read",
           ok ? (memcmp(a, b, 4096) == 0 ? "8 sectors match single-block reads" : "data mismatch")
              : "read failed");

    // Speed: 256 KB (quick) or 1 MB in 16-sector reads
    uint32_t total = quick ? 512 : 2048;              // sectors
    uint64_t t0 = time_us_64();
    for (uint32_t s = 0; ok && s < total; s += 16) ok = sdcard_read_sectors(s, 16, scratch);
    float secs = (float)(time_us_64() - t0) / 1e6f;
    if (!ok) {
        result(ST_FAIL, "SD", "Read speed", "read failed");
    } else {
        float mbps = (float)total * SD_SECTOR_SIZE / 1048576.0f / secs;
        result(mbps >= SD_MIN_MBPS ? ST_PASS : ST_WARN, "SD", "Read speed",
               "%.2f MB/s over %lu KB", mbps, (unsigned long)(total / 2));
    }
}

// ---------------------------------------------------------------------------
// PSRAM (only the part the program doesn't use, as memtest does)
// ---------------------------------------------------------------------------

extern char __psram_start__, __psram_end__;

static void test_psram(bool quick) {
    if (!psramctl_ready()) {
        result(ST_FAIL, "PSRAM", "APS6404L", "not detected on GPIO47");
        return;
    }
    size_t size = psramctl_size();
    float  mhz  = psramctl_clock_hz() / 1e6f;
    bool known = size == 8u * 1024 * 1024 || size == 16u * 1024 * 1024;    // APS6404L, or ISSI IS66WVS16M8
    result(known ? ST_PASS : ST_WARN, "PSRAM", size == 16u * 1024 * 1024 ? "16 MB chip" : "APS6404L",
           "%u KB at %.1f MHz", (unsigned)(size / 1024), mhz);

    uint32_t used = ((uint32_t)(&__psram_end__ - &__psram_start__) + 4095u) & ~4095u;
    if (gui_running()) {                        // its window pictures are in the free PSRAM
        result(ST_SKIP, "PSRAM", "Memory test", "shredx is using it ('shredx off' first)");
        return;
    }
    if (used >= size) {
        result(ST_SKIP, "PSRAM", "Memory test", "no free PSRAM");
        return;
    }
    uint32_t bytes = (uint32_t)size - used;
    if (quick && bytes > PSRAM_TEST_KB_QUICK * 1024) bytes = PSRAM_TEST_KB_QUICK * 1024;

    volatile uint32_t *p = (volatile uint32_t *)(PSRAMCTL_UNCACHED_BASE + used);
    uint64_t t0 = time_us_64();
    uint32_t bad, errors = mem_test(p, bytes / 4, &bad);
    uint32_t ms = (uint32_t)((time_us_64() - t0) / 1000);
    if (errors) {
        result(ST_FAIL, "PSRAM", "Memory test", "%lu errors in %lu KB, first at %08lX",
               (unsigned long)errors, (unsigned long)(bytes / 1024), (unsigned long)bad);
    } else {
        result(ST_PASS, "PSRAM", "Memory test", "%lu KB tested (bus + patterns) in %lu ms",
               (unsigned long)(bytes / 1024), (unsigned long)ms);
    }
}

// ---------------------------------------------------------------------------
// GPIO
// ---------------------------------------------------------------------------

// TPS2051 FAULT# is open-drain: pull it up and read it (low = overcurrent)
static void test_usb_host_power(void) {
    if (gpio_get_function(PIN_USB_HOST_OC) != GPIO_FUNC_SIO) gpio_init(PIN_USB_HOST_OC);
    gpio_pull_up(PIN_USB_HOST_OC);
    sleep_us(100);
    bool fault = !gpio_get(PIN_USB_HOST_OC);
    result(fault ? ST_WARN : ST_PASS, "GPIO", "USB host power",
           fault ? "TPS2051 FAULT# low (overcurrent on the USB-A port?)" : "no fault");
}

// ---------------------------------------------------------------------------
// Runner
// ---------------------------------------------------------------------------

int selftest_run(bool quick, bool quiet) {
    memset(&st, 0, sizeof st);
    st.quiet = quiet;
    uint64_t t0 = time_us_64();

    if (!quiet) {
        printf("\n" ANSI_BCYAN "shred OS " CURRENT_BUILD_VERSION " self-test (%s)" ANSI_RESET "\n\n",
               quick ? "quick" : "full");
    }

    test_rtc_begin();                   // first, so the timekeeping check has time to run
    test_chip();
    test_vreg();
    test_clocks();
    test_temp();
    test_core1();
    test_sram(quick);
    test_flash();
    // (word-aligned). With shredx up, SRAM is short (its frame buffer and
    // windows): then from the PSRAM pool, which DMA and the SD card reach too
    bool scratch_psram = false;
    scratch = malloc(SCRATCH_BYTES);
    if (!scratch) { scratch = ppool_alloc(SCRATCH_BYTES, PP_SYS); scratch_psram = scratch != NULL; ppool_label(scratch, "selftest"); }
    test_dma();
    test_rails();
    test_i2c_scan();
    test_eeprom();
    test_oled();
    test_audio();
    test_video();
    test_lcd(quick);
    test_w5500();
    test_sd(quick);
    if (scratch_psram) ppool_free(scratch);
    else free(scratch);
    scratch = NULL;
    test_psram(quick);
    test_usb_host_power();
    test_rtc_end();                     // last

    int fails = st.count[ST_FAIL];
    float secs = (float)(time_us_64() - t0) / 1e6f;

    if (!quiet) {
        printf("\n  Result: %s" ANSI_RESET "  (%d pass, %d warn, %d fail, %d skip) in %.1f s\n\n",
               fails ? ANSI_BRED "FAIL" : st.count[ST_WARN] ? ANSI_BYELLOW "PASS with warnings"
                                                            : ANSI_BGREEN "PASS",
               st.count[ST_PASS], st.count[ST_WARN], fails, st.count[ST_SKIP], secs);
    }

    if (oled_present()) {
        char line2[16];
        if (fails) snprintf(line2, sizeof line2, "FAIL %d", fails);
        else       snprintf(line2, sizeof line2, st.count[ST_WARN] ? "PASS (W)" : "PASS");
        oled_splash("SELFTEST", line2);
    }
    return fails;
}

static void print_usage(void) {
    printf("\n");
    printf("  selftest            Full system test (about 5-8 s)\n");
    printf("  selftest quick      Shorter memory and SD tests, no LCD flash\n");
    printf("  selftest loop [N]   Repeat the quick test N times (default: until a key)\n");
    printf("\n");
}

bool selftest_handle(const char *line) {
    if (strncmp(line, "selftest", 8) != 0 || (line[8] != '\0' && line[8] != ' ')) return false;
    const char *arg = line[8] ? line + 9 : "";
    while (*arg == ' ') arg++;

    if (*arg == '\0') {
        selftest_run(false, false);
    } else if (strcmp(arg, "quick") == 0) {
        selftest_run(true, false);
    } else if (strncmp(arg, "loop", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ')) {
        int n = arg[4] ? atoi(arg + 5) : 0;           // 0 = until a key is pressed
        int pass = 0, failed = 0;
        console_key_pressed();                        // discard anything already typed
        printf("\nSelf-test loop (%s); press any key to stop\n\n",
               n > 0 ? "fixed count" : "until a key");
        while (n <= 0 || pass < n) {
            int f = selftest_run(true, true);
            pass++;
            if (f) failed++;
            printf("  Pass %4d: %s" ANSI_RESET "  (%d failed so far)\n",
                   pass, f ? ANSI_BRED "FAIL" : ANSI_BGREEN "PASS", failed);
            if (console_key_pressed()) break;
        }
        printf("\n  Loop result: %s" ANSI_RESET "  %d of %d passes failed\n\n",
               failed ? ANSI_BRED "FAIL" : ANSI_BGREEN "PASS", failed, pass);
    } else {
        print_usage();
    }
    return true;
}
