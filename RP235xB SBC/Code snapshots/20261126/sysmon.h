#ifndef SYSMON_H
#define SYSMON_H

#define REBOOT_CMD_MAGIC 0x52425421u    // marker left by the 'reboot' command (magic code 'RBT!')
#define VSYS_ADC_INPUT 3                // GPIO29 on Pico 2
#define VBUS_SENSE_PIN 24               // high when USB power is present

void sysinfo_init(void);
void print_status(void);
void capture_reset_reason(void);
float sysinfo_read_temp_c(void);
float sysinfo_read_vsys(void);

#endif // SYSMON_H