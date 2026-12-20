#ifndef GPIOCTL_H
#define GPIOCTL_H

// Interactive GPIO control for the shred OS console ("gpio" command).
// Pins registered with gpioctl_reserve() can be read but never changed.
// Pins already assigned to a peripheral (SPI, UART, PWM...) are also refused.

// ---- Board pin map: shred RP2350B board (schematic "RP2350B v0.03") ----
// Keep in sync with lcd.h, sdcard.h, spibus.h, wm8960.h, audio.h and i2cbus.h
#define PIN_UART0_TX            0       // header H9 (not used by shred OS yet)
#define PIN_UART0_RX            1
#define PIN_SD_CD               2       // SD card detect
#define PIN_USB_HOST_OC         3       // USB host power switch fault (TPS2051 FAULT#)
#define PIN_SPI0_MISO           4       // shared SPI0 bus (LCD, MCP23S17, W5500, SPI headers)
#define PIN_SPI0_CS_EN          5       // 74HC138 enable: high = selected slot's CS low
#define PIN_SPI0_SCK            6
#define PIN_SPI0_MOSI           7
#define PIN_I2C0_SDA            8       // I2C0: QWIIC connectors, WM8960 header
#define PIN_I2C0_SCL            9
#define PIN_USB_HOST_DP         10      // USB host D+ (PIO-USB, usbhost.c)
#define PIN_USB_HOST_DM         11
#define PIN_VIDEO_BASE          12      // HSTX DVI/HDMI: GPIO12-19 (4 differential pairs)
#define PIN_VIDEO_COUNT         8
#define PIN_BUZZER              20      // buzzer (PWM)
#define PIN_I2S_MCLK            21      // WM8960 master clock (unused when the codec has a crystal)
#define PIN_I2S_BCK             22      // I2S bit clock from the WM8960
#define PIN_I2S_LRCK            23      // I2S word clock from the WM8960
#define PIN_I2S_DIN             24      // I2S data to the WM8960's DAC
#define PIN_I2S_DOUT            25      // I2S data from the WM8960's ADC (microphones)
#define PIN_W5500_INT           26      // W5500 Ethernet interrupt (not used: the driver polls)
#define PIN_W5500_RESET         27      // W5500 Ethernet reset
#define PIN_SD_MISO             28      // SD card on its own SPI1 bus
#define PIN_SD_CS               29
#define PIN_SD_SCK              30
#define PIN_SD_MOSI             31
#define PIN_HDMI_HPD            32      // HDMI hot-plug detect (input)
#define PIN_LCD_DC              33      // LCD data/command (also debug LED3)
#define PIN_LCD_BL              34      // LCD backlight (also debug LED2)
#define PIN_HEARTBEAT_LED       36      // debug LED4: heartbeat
#define PIN_HDMI_DDC_SDA        38      // I2C1 to the monitor's EDID (hdmi.c)
#define PIN_HDMI_DDC_SCL        39
#define PIN_SPI0_CS_A0          44      // 74HC138 address (selects SPI_CS0-CS7)
#define PIN_SPI0_CS_A1          45
#define PIN_SPI0_CS_A2          46
#define PIN_NES_LATCH           40      // NES controllers on header H2 (nespad.c)
#define PIN_NES_CLOCK           41
#define PIN_NES_DATA1           42
#define PIN_NES_DATA2           43
#define PIN_PSRAM_CS            47      // QSPI CS1 for the APS6404L PSRAM
// Free for experiments (expansion header U13, 270 ohm series resistors):
//   GPIO35 (debug LED5), GPIO37

// Register all the pins above as reserved. Call once at startup.
void reserve_gpio_pins(void);

// Mark a pin as used by the system, with a short description shown in 'gpio list'
void gpioctl_reserve(unsigned pin, const char *owner);

// Handle the text after "gpio", e.g. "write 2 1" or "list"
void gpioctl_command(const char *args);

#endif // GPIOCTL_H
