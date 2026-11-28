#ifndef SYSMON_H
#define SYSMON_H

#include <stdbool.h>

#define REBOOT_CMD_MAGIC 0x52425421u    // marker left by the 'reboot' command (magic code 'RBT!')
#define VSYS_ADC_INPUT 3                // GPIO29 on Pico 2
#define VBUS_SENSE_PIN 24               // high when USB power is present


void sysinfo_init(void);
void print_status(void);
void capture_reset_reason(void);
float sysinfo_read_temp_c(void);
float sysinfo_read_vsys(void);
void print_clocks(void);
bool reset_was_reboot_command(void);
bool reset_was_run_pin(void);

#endif // SYSMON_H