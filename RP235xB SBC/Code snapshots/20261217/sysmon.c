#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/watchdog.h"
#include "hardware/regs/clocks.h"
#include "hardware/structs/pll.h"
#include "hardware/structs/powman.h"
#include "hardware/structs/sysinfo.h"
#include "hardware/structs/xip_ctrl.h"
#include "console.h"
#include "gpioctl.h"
#include "ads1115.h"
#include "psramctl.h"
#include "buildinfo.h"
#include "sysmon.h"
#include "ff.h"
#include "fs.h"
#include "rtc.h"
#include "w5500.h"
#include "httpd.h"
#include "cpuload.h"

// Symbols the Pico SDK linker script defines
extern char __end__;                    // end of static data (.data + .bss), start of heap
extern char __psram_start__[], __psram_end__[];   // PSRAM variables (linker)
extern char __HeapLimit;                // end of main RAM, where the heap stops
extern char __flash_binary_end;         // end of your program in flash

// ---- ADS1115 rail module ----
// 20k/10k dividers: the ADS1115's input loading is about 0.1% at this impedance.
// To calibrate: new divider = 3.0 x (DMM voltage / reported voltage).
#define ADS_VBUS_DIVIDER    3.0f
#define ADS_VSYS_DIVIDER    3.0f

// ---- RP2350 ADC (temperature) ----
#define ADC_SAMPLES         16      // RP2350 ADC readings averaged
#define V3V3_PIN_OFFSET     0.068f  // 3V3 pin (DMM 3.308) minus the RP2350 ADC's effective reference
#define MCU_TEMP_OFFSET_C   0.0f    // set from a cold-start reading vs. ambient

static uint32_t reset_bits;
static bool reset_by_watchdog;
static bool reset_by_command;
static bool vref_ok = false;
static bool adc_ready = false;

void sysinfo_init(void) {
    if (adc_ready) return;
    adc_init();
    adc_set_temp_sensor_enabled(true);      // ADC channel 8 on the RP2350B
    adc_ready = true;
}

void capture_reset_reason(void) {
    reset_bits        = powman_hw->chip_reset;
    reset_by_watchdog = watchdog_caused_reboot();
    reset_by_command  = reset_by_watchdog && watchdog_hw->scratch[1] == REBOOT_CMD_MAGIC;
    watchdog_hw->scratch[1] = 0;
}

// True if the last reset was the 'reboot' command
bool reset_was_reboot_command(void) {
    return reset_by_command;
}

// True if the last reset came from the RUN pin (reset button), not the watchdog
bool reset_was_run_pin(void) {
    return !reset_by_watchdog && (reset_bits & POWMAN_CHIP_RESET_HAD_RUN_LOW_BITS);
}

// ---------------------------------------------------------------------------
// Voltages and temperature
// ---------------------------------------------------------------------------

// Average several raw RP2350 ADC samples to reduce noise
static float adc_raw_avg(uint input) {
    sysinfo_init();                         // the ADC hangs if read while still in reset
    adc_select_input(input);
    uint32_t sum = 0;
    for (int i = 0; i < ADC_SAMPLES; i++) {
        sum += adc_read();
    }
    return sum / (float)ADC_SAMPLES;
}

// The RP2350 ADC's effective reference voltage, used to scale its readings
// (including the temperature sensor). Falls back to 3.3 V if it can't be measured.
float sysinfo_read_3v3(void) {
    // 3V3 measured by the ADS1115, less the drop to the ADC's effective reference
    float pin = 0.0f;
    vref_ok = ads1115_read_volts(ADS_CH_3V3, ADS1115_FSR_4V096, &pin) &&
              pin > 3.0f && pin < 3.6f;
    return vref_ok ? pin - V3V3_PIN_OFFSET : 3.3f;
}

// Voltage at an RP2350 ADC input, scaled by the effective reference
static float adc_volts(uint input) {
    return adc_raw_avg(input) * sysinfo_read_3v3() / 4096.0f;
}

void sysinfo_read_rails(sysinfo_rails_t *r) {
    float vbus = 0.0f, vsys = 0.0f, v3v3 = 0.0f, v1v1 = 0.0f;
    r->ok = ads1115_read_volts(ADS_CH_VBUS, ADS1115_FSR_2V048, &vbus) &&
            ads1115_read_volts(ADS_CH_VSYS, ADS1115_FSR_2V048, &vsys) &&
            ads1115_read_volts(ADS_CH_3V3,  ADS1115_FSR_4V096, &v3v3) &&
            ads1115_read_volts(ADS_CH_1V1,  ADS1115_FSR_2V048, &v1v1);
    if (!r->ok) vbus = vsys = v3v3 = v1v1 = 0.0f;

    r->vbus    = vbus * ADS_VBUS_DIVIDER;
    r->vsys    = vsys * ADS_VSYS_DIVIDER;
    r->v3v3    = v3v3;
    r->v1v1    = v1v1;
    r->vref_ok = r->ok;
    r->source  = r->ok ? "ADS1115 module (I2C 0x48)" : "no ADS1115 module (optional, QWIIC)";
}

float sysinfo_read_temp_c(void) {
    return 27.0f - (adc_volts(ADC_TEMPERATURE_CHANNEL_NUM) - 0.706f) / 0.001721f
           + MCU_TEMP_OFFSET_C;
}

float sysinfo_read_vsys(void) {
    sysinfo_rails_t r;
    sysinfo_read_rails(&r);
    return r.vsys;
}

// ---------------------------------------------------------------------------
// Status report
// ---------------------------------------------------------------------------

static const char *manuf_name(uint32_t manuf) {
    switch (manuf) {
        case 0x927: return "Raspberry Pi";
        default:    return "Unknown";
    }
}

static const char *part_name(uint32_t part) {
    switch (part) {
        case 0x0002: return "RP2040";
        case 0x0004: return "RP2350/RP2354";
        default:     return "Unknown";
    }
}

// "Raspberry Pi RP2350, rev 2, QFN-80" (shredx's Hardware)
void sysinfo_chip_text(char *out, int n) {
    uint32_t chip_id = sysinfo_hw->chip_id;
    snprintf(out, (size_t)n, "%s %s, rev %lu, %s", manuf_name(chip_id & 0xFFF), part_name((chip_id >> 12) & 0xFFFF),
             (unsigned long)(chip_id >> 28), (sysinfo_hw->package_sel & 1) ? "QFN-60" : "QFN-80");
}

void print_status(void) {
    float temp_c = sysinfo_read_temp_c();

    char id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    pico_get_unique_board_id_string(id, sizeof(id));

    printf("\n================= System Status =====================================\n");
    printf("Temperature : %.1f C (%.1f F)\n", temp_c, temp_c * 9.0f / 5.0f + 32.0f);

    sysinfo_rails_t rails;
    sysinfo_read_rails(&rails);
    if (rails.ok) {                             // left out entirely without the ADS1115 module
        // printf("5V0 in      : %.2f V\n", rails.vbus);
        printf("5V0         : %.3f V\n", rails.vsys);
        printf("3V3         : %.3f V\n", rails.v3v3);
        // printf("1V1         : %.3f V\n", rails.v1v1);
        printf("Rail source : %s\n", rails.source);
    }

    printf("clk_sys     : %.1f MHz\n", clock_get_hz(clk_sys) / 1e6f);
    uint64_t up = time_us_64() / 1000000ULL;
    printf("Uptime      : %llud %02lluh %02llum %02llus\n",
           up / 86400, (up / 3600) % 24, (up / 60) % 60, up % 60);
    printf("Chip ID     : %s\n", id);
    printf("Firmware    : built %s %s, SDK %s\n", build_date, build_time, PICO_SDK_VERSION_STRING);

    uint32_t chip_id = sysinfo_hw->chip_id;
    uint32_t manuf   = chip_id & 0xFFF;            // bits 11:0  JEDEC manufacturer code
    uint32_t part    = (chip_id >> 12) & 0xFFFF;   // bits 27:12 part number
    uint32_t rev     = chip_id >> 28;              // bits 31:28 silicon revision
    bool     qfn60   = sysinfo_hw->package_sel & 1;

    printf("Chip        : %s %s, rev %lu (ID 0x%08lX)\n",
           manuf_name(manuf), part_name(part),
           (unsigned long)rev, (unsigned long)chip_id);
    printf("Package     : %s\n", qfn60 ? "QFN-60 (RP2350A/RP2354A)" : "QFN-80 (RP2350B/RP2354B)");
    printf("Cores       : 2x Arm Cortex-M33\n");
    printf("Running on  : core %u\n", get_core_num());
    for (int core = 0; core < CPULOAD_CORES; core++) {      // the last complete second (cpuload.h)
        uint16_t pm[CPU_JOBS];
        unsigned busy = cpuload_get(core, pm);
        printf("Core %d load : %u.%u%% busy", core, busy / 10, busy % 10);
        const char *sep = " (";
        for (int j = 0; j < CPU_JOBS; j++) {
            if (j == CPU_IDLE || pm[j] < 5) continue;       // leave out anything under half a percent
            printf("%s%s %u.%u%%", sep, cpuload_name(j), pm[j] / 10, pm[j] % 10);
            sep = ", ";
        }
        printf("%s\n", sep[0] == ',' ? ")" : "");
    }

    struct mallinfo mi = mallinfo();

    uint32_t ram_total  = (uint32_t)&__HeapLimit - SRAM_BASE;
    uint32_t static_ram = (uint32_t)&__end__ - SRAM_BASE;
    uint32_t heap_total = (uint32_t)&__HeapLimit - (uint32_t)&__end__;
    uint32_t heap_used  = mi.uordblks;
    uint32_t flash_used = (uint32_t)&__flash_binary_end - XIP_BASE;

    printf("RAM static  : %lu KB of %lu KB (%.1f%%)\n",
           (unsigned long)(static_ram / 1024), (unsigned long)(ram_total / 1024),
           100.0f * static_ram / ram_total);
    printf("Heap        : %lu bytes of %lu KB (%.2f%%)\n",
           (unsigned long)heap_used, (unsigned long)(heap_total / 1024),
           100.0f * heap_used / heap_total);
    printf("Flash       : %lu KB of %lu KB (%.1f%%)\n",
           (unsigned long)(flash_used / 1024), (unsigned long)(PICO_FLASH_SIZE_BYTES / 1024),
           100.0f * flash_used / PICO_FLASH_SIZE_BYTES);
    if (psramctl_ready()) {
        uint32_t psram_used = (uint32_t)(__psram_end__ - __psram_start__);
        uint32_t psram_total = (uint32_t)psramctl_size();
        printf("PSRAM       : %lu KB of %lu KB (%.1f%%) at %.1f MHz\n",
               (unsigned long)(psram_used / 1024), (unsigned long)(psram_total / 1024),
               100.0f * psram_used / psram_total, psramctl_clock_hz() / 1e6f);
    } else {
        printf("PSRAM       : not detected\n");
    }

    uint32_t acc = xip_ctrl_hw->ctr_acc;
    uint32_t hit = xip_ctrl_hw->ctr_hit;

    // Writing clears them, so each report covers the time since the last one
    xip_ctrl_hw->ctr_acc = 0;
    xip_ctrl_hw->ctr_hit = 0;

    uint32_t miss = acc - hit;
    bool saturated = (acc == 0xFFFFFFFFu);

    printf("XIP cache   : %.2f%% hit rate (%lu hits, %lu misses)%s\n",
           acc ? 100.0f * hit / acc : 0.0f,
           (unsigned long)hit, (unsigned long)miss,
           saturated ? " [counter saturated]" : "");

    static const struct { uint32_t mask; const char *name; } causes[] = {
        { POWMAN_CHIP_RESET_HAD_POR_BITS,           "power-on" },
        { POWMAN_CHIP_RESET_HAD_BOR_BITS,           "brownout" },
        { POWMAN_CHIP_RESET_HAD_RUN_LOW_BITS,       "RUN pin" },
        { POWMAN_CHIP_RESET_HAD_DP_RESET_REQ_BITS,  "debugger" },
        { POWMAN_CHIP_RESET_HAD_RESCUE_BITS,        "debug rescue" },
        { POWMAN_CHIP_RESET_HAD_GLITCH_DETECT_BITS, "glitch detector" },
        { POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_PSM_BITS |
          POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_SWCORE_BITS |
          POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_POWMAN_BITS |
          POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_POWMAN_ASYNC_BITS, "watchdog" },
        { POWMAN_CHIP_RESET_HAD_HZD_SYS_RESET_REQ_BITS, "RISC-V reset request" },
        { POWMAN_CHIP_RESET_HAD_SWCORE_PD_BITS,     "core power-down" },
    };

    printf("Last reset  : ");
    if (reset_by_watchdog) {
        printf("watchdog%s", reset_by_command ? " (reboot command)" : "");
    } else {
        bool any = false;
        for (size_t i = 0; i < count_of(causes); i++) {
            if (reset_bits & causes[i].mask) {
                printf("%s%s", any ? ", " : "", causes[i].name);
                any = true;
            }
        }
        if (!any) printf("unknown");
    }

    printf("\n=====================================================================\n");

    printf("\n\n");
}

// ---------------------------------------------------------------------------
// Clocks
// ---------------------------------------------------------------------------

// Measure a clock with the hardware frequency counter (MHz)
static float measure_mhz(uint fc_src) {
    return frequency_count_khz(fc_src) / 1000.0f;
}

static void print_clock_domain(const char *name, clock_handle_t clk, uint fc_src) {
    float configured = clock_get_hz(clk) / 1e6f;
    float measured   = measure_mhz(fc_src);
    printf("  %-9s %10.3f MHz  %10.3f MHz\n", name, configured, measured);
}

static void print_pll(const char *name, pll_hw_t *pll, uint fc_src, float xosc_mhz) {
    uint32_t refdiv = (pll->cs        & PLL_CS_REFDIV_BITS)      >> PLL_CS_REFDIV_LSB;
    uint32_t fbdiv  = (pll->fbdiv_int & PLL_FBDIV_INT_BITS)      >> PLL_FBDIV_INT_LSB;
    uint32_t pd1    = (pll->prim      & PLL_PRIM_POSTDIV1_BITS)  >> PLL_PRIM_POSTDIV1_LSB;
    uint32_t pd2    = (pll->prim      & PLL_PRIM_POSTDIV2_BITS)  >> PLL_PRIM_POSTDIV2_LSB;
    float out = measure_mhz(fc_src);

    if (refdiv == 0 || pd1 == 0 || pd2 == 0 || out == 0.0f) {
        printf("  %-9s %10s\n", name, "not running");
        return;
    }
    float vco = xosc_mhz / refdiv * fbdiv;
    printf("  %-9s %10.3f MHz   VCO %.0f MHz = XOSC / %lu x %lu, out = VCO / %lu / %lu\n",
           name, out, vco, (unsigned long)refdiv, (unsigned long)fbdiv,
           (unsigned long)pd1, (unsigned long)pd2);
}

static void print_oscillator(const char *name, uint fc_src, const char *note) {
    uint32_t khz = frequency_count_khz(fc_src);
    if (khz == 0)          printf("  %-9s %10s\n", name, "stopped");
    else if (khz < 1000)   printf("  %-9s %10lu kHz  %s\n", name, (unsigned long)khz, note);
    else                   printf("  %-9s %10.3f MHz  %s\n", name, khz / 1000.0f, note);
}

void print_clocks(void) {
    printf("\n================= Clocks ============================================\n");

    printf("  %-9s %14s  %14s\n", "Domain", "Configured", "Measured");
    print_clock_domain("clk_ref",  clk_ref,  CLOCKS_FC0_SRC_VALUE_CLK_REF);
    print_clock_domain("clk_sys",  clk_sys,  CLOCKS_FC0_SRC_VALUE_CLK_SYS);
    print_clock_domain("clk_peri", clk_peri, CLOCKS_FC0_SRC_VALUE_CLK_PERI);
    print_clock_domain("clk_usb",  clk_usb,  CLOCKS_FC0_SRC_VALUE_CLK_USB);
    print_clock_domain("clk_adc",  clk_adc,  CLOCKS_FC0_SRC_VALUE_CLK_ADC);
    print_clock_domain("clk_hstx", clk_hstx, CLOCKS_FC0_SRC_VALUE_CLK_HSTX);

    printf("\n  Sources (measured)\n");
    float xosc = measure_mhz(CLOCKS_FC0_SRC_VALUE_XOSC_CLKSRC);
    print_oscillator("xosc",  CLOCKS_FC0_SRC_VALUE_XOSC_CLKSRC,  "crystal");
    print_pll("pll_sys", pll_sys_hw, CLOCKS_FC0_SRC_VALUE_PLL_SYS_CLKSRC_PRIMARY, xosc);
    print_pll("pll_usb", pll_usb_hw, CLOCKS_FC0_SRC_VALUE_PLL_USB_CLKSRC_PRIMARY, xosc);
    print_oscillator("rosc",  CLOCKS_FC0_SRC_VALUE_ROSC_CLKSRC,  "ring oscillator (varies with chip/temp)");
    print_oscillator("lposc", CLOCKS_FC0_SRC_VALUE_LPOSC_CLKSRC, "low-power oscillator (approx.)");

    printf("\n  Core voltage (VREG setting): %.2f V\n", (550 + 50 * (int)vreg_get_voltage()) / 1000.0f);

    printf("=====================================================================\n\n");
}

// ---------------------------------------------------------------------------
// The status values as JSON, for the web server's /api/status (httpd.h)
// ---------------------------------------------------------------------------

int sysinfo_json(char *out, int n, unsigned long requests) {
    struct mallinfo mi = mallinfo();
    uint32_t ram_total  = (uint32_t)&__HeapLimit - SRAM_BASE;
    uint32_t static_ram = (uint32_t)&__end__ - SRAM_BASE;
    uint32_t heap_total = (uint32_t)&__HeapLimit - (uint32_t)&__end__;
    uint32_t psram_used = 0, psram_total = 0;
    if (psramctl_ready()) {
        psram_used = (uint32_t)(__psram_end__ - __psram_start__);
        psram_total = (uint32_t)psramctl_size();
    }
    sysinfo_rails_t rails;
    sysinfo_read_rails(&rails);

    char when[24] = "";
    rtc_datetime_t t;
    if (rtc_present() && !rtc_lost_power() && rtc_get(&t)) {
        unsigned h12 = t.hour % 12 ? t.hour % 12 : 12;
        snprintf(when, sizeof when, "%04u-%02u-%02u %u:%02u %s", t.year, t.month, t.day, h12, t.minute, t.hour < 12 ? "AM" : "PM");
    }

    uint8_t ip[4] = { 0 };
    w5500_get_ip(ip, NULL, NULL);
    const char *link = !w5500_link_up() ? "link down"
                     : (w5500_link_100m() ? (w5500_link_full_duplex() ? "100 Mbps, full duplex" : "100 Mbps, half duplex")
                                          : (w5500_link_full_duplex() ? "10 Mbps, full duplex" : "10 Mbps, half duplex"));

    // The card: sizes in bytes; the label has only characters that need no escaping kept
    unsigned long long sd_total = 0, sd_free = 0;
    char label[24] = "";
    if (fs_mounted()) {
        FATFS *fs;
        DWORD free_clusters, serial;
        if (f_getfree("", &free_clusters, &fs) == FR_OK) {
            unsigned long long cluster = (unsigned long long)fs->csize * 512u;
            sd_total = (unsigned long long)(fs->n_fatent - 2) * cluster;
            sd_free  = (unsigned long long)free_clusters * cluster;
        }
        char raw[24] = "";
        if (f_getlabel("", raw, &serial) == FR_OK) {
            int o = 0;
            for (const char *p = raw; *p && o < (int)sizeof label - 1; p++)
                if ((unsigned char)*p >= 0x20 && *p != '"' && *p != '\\' && (unsigned char)*p < 0x7F) label[o++] = *p;
            label[o] = '\0';
        }
    }

    // Whole numbers only (hundredths of a degree, millivolts...): printf's
    // floating-point path needs more stack than core 0's 2 KB can spare here
    int temp_c100 = (int)(sysinfo_read_temp_c() * 100.0f + 0.5f);
    int v5_mv = (int)(rails.vsys * 1000.0f + 0.5f), v33_tenth_mv = (int)(rails.v3v3 * 10000.0f + 0.5f);
    unsigned clk_khz = (unsigned)(clock_get_hz(clk_sys) / 1000u);
    int len = snprintf(out, (size_t)n,
        "{\"version\":\"shred OS %s\",\"build\":\"%s %s\",\"uptime_s\":%llu,\"time\":\"%s\","
        "\"temp_c\":%s%d.%02d,\"rails\":%s,\"v5\":%d.%03d,\"v3v3\":%d.%04d,\"clk_mhz\":%u.%03u,"
        "\"ram_static\":%lu,\"ram_total\":%lu,\"heap_used\":%lu,\"heap_total\":%lu,"
        "\"psram_used\":%lu,\"psram_total\":%lu,\"sd_total\":%llu,\"sd_free\":%llu,\"sd_label\":\"%s\","
        "\"ip\":\"%u.%u.%u.%u\",\"link\":\"%s\",\"requests\":%lu}",
        CURRENT_BUILD_VERSION, build_date, build_time, (unsigned long long)(time_us_64() / 1000000ULL), when,
        temp_c100 < 0 ? "-" : "", abs(temp_c100) / 100, abs(temp_c100) % 100, rails.ok ? "true" : "false",
        v5_mv / 1000, v5_mv % 1000, v33_tenth_mv / 10000, v33_tenth_mv % 10000, clk_khz / 1000, clk_khz % 1000,
        (unsigned long)static_ram, (unsigned long)ram_total, (unsigned long)mi.uordblks, (unsigned long)heap_total,
        (unsigned long)psram_used, (unsigned long)psram_total, sd_total, sd_free, label,
        ip[0], ip[1], ip[2], ip[3], link, requests);
    if (len < 0) return 0;
    if (len >= n) return n - 1;

    // Each core: thousandths of the last second it was busy, and on what
    // (jobs that took nothing are left out). Replaces the closing brace.
    len--;
    len += snprintf(out + len, (size_t)(n - len), ",\"cpu\":[");
    for (int core = 0; core < CPULOAD_CORES && len < n; core++) {
        uint16_t pm[CPU_JOBS];
        unsigned busy = cpuload_get(core, pm);
        len += snprintf(out + len, (size_t)(n - len), "%s{\"busy\":%u,\"jobs\":{", core ? "," : "", busy);
        bool first = true;
        for (int j = 0; j < CPU_JOBS && len < n; j++) {
            if (j == CPU_IDLE || pm[j] == 0) continue;
            len += snprintf(out + len, (size_t)(n - len), "%s\"%s\":%u", first ? "" : ",", cpuload_name(j), pm[j]);
            first = false;
        }
        if (len < n) len += snprintf(out + len, (size_t)(n - len), "}}");
    }
    if (len < n) len += snprintf(out + len, (size_t)(n - len), "]}");
    if (len >= n) len = n - 1;
    return len;
}
