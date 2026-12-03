#ifndef SYSMON_H
#define SYSMON_H

#include <stdbool.h>

#define REBOOT_CMD_MAGIC 0x52425421u    // marker left by the 'reboot' command (magic code 'RBT!')
#define VBUS_SENSE_PIN 24               // high when USB power is present

// ---- Rail measurement source ------------------------------------------------
//   0 = RP2350's own ADC: VBUS divider on GPIO26, LM4040 on GPIO27,
//       1V1 on GPIO28, board VSYS divider on GPIO29
//   1 = ADS1115 on the I2C bus (0x48): GPIO26-28 are not used and stay free
#define RAILS_USE_ADS1115   1

// RP2350 ADC inputs (RAILS_USE_ADS1115 = 0)
#define ADC_IN_VBUS     0       // GPIO26: VBUS / 3 (200k / 100k divider)
#define ADC_IN_VREF     1       // GPIO27: LM4040 2.048 V reference (gives the real 3V3)
#define ADC_IN_1V1      2       // GPIO28: 1V1 core rail through 1k
#define VSYS_ADC_INPUT  3       // GPIO29 on Pico 2

// ADS1115 inputs (RAILS_USE_ADS1115 = 1)
#define ADS_CH_VBUS     0       // AIN0: VBUS / 3 (20k / 10k divider)
#define ADS_CH_VSYS     1       // AIN1: VSYS / 3 (20k / 10k divider)
#define ADS_CH_3V3      2       // AIN2: 3V3 through 1k
#define ADS_CH_1V1      3       // AIN3: 1V1 through 1k

typedef struct {
    float vbus;                 // USB 5 V
    float vsys;                 // system supply
    float v3v3;                 // 3.3 V rail (at the 3V3 pin)
    float v1v1;                 // core rail
    bool  vref_ok;              // RP2350 ADC: false if the LM4040 reading looks wrong (3V3 then assumed)
    bool  ok;                   // false if the readings failed (e.g. ADS1115 missing); values are then 0
    const char *source;         // where the readings came from, shown by 'status'
} sysinfo_rails_t;

void  sysinfo_read_rails(sysinfo_rails_t *r);
float sysinfo_read_3v3(void);

void sysinfo_init(void);
void print_status(void);
void capture_reset_reason(void);
float sysinfo_read_temp_c(void);
float sysinfo_read_vsys(void);
void print_clocks(void);
bool reset_was_reboot_command(void);
bool reset_was_run_pin(void);

#endif // SYSMON_H
