#ifndef SYSMON_H
#define SYSMON_H

#include <stdbool.h>

#define REBOOT_CMD_MAGIC 0x52425421u    // marker left by the 'reboot' command (magic code 'RBT!')
#define VBUS_SENSE_PIN 24               // high when USB power is present

// Rail measurements
#define ADC_IN_VBUS     0       // GPIO26: VBUS / 3 (200k / 100k divider)
#define ADC_IN_VREF     1       // GPIO27: LM4040 2.048 V reference (gives the real 3V3)
#define ADC_IN_1V1      2       // GPIO28: 1V1 core rail through 1k
#define VSYS_ADC_INPUT  3       // GPIO29 on Pico 2

typedef struct {
    float vbus;         // USB 5 V
    float vsys;         // system supply (board divider on GP29)
    float v3v3;         // 3.3 V rail, calculated from the LM4040 reading
    float v1v1;         // core rail
    bool  vref_ok;      // false if the LM4040 reading looks wrong (3V3 then assumed 3.3 V)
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