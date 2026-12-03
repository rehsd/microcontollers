#ifndef GPIOCTL_H
#define GPIOCTL_H

// Interactive GPIO control for the shred OS console ("gpio" command).
// Pins registered with gpioctl_reserve() can be read but never changed.
// Pins already assigned to a peripheral (SPI, UART, PWM...) are also refused.

// ---- Board pin map ----
// Keep in sync with the pin defines in lcd.h, audio.h and main.c
#define PIN_I2C1_SDA            2       // I2C1 SDA (OLED, later RTC/flash)
#define PIN_I2C1_SCL            3       // I2C1 SCL
#define PIN_LCD_BL              5       // LCD backlight
#define PIN_LCD_DC              6       // LCD data/command
#define PIN_LCD_RST             7       // LCD reset
#define PIN_LCD_CS              9       // LCD chip select
#define PIN_LCD_SCK             10      // LCD SPI1 SCK
#define PIN_LCD_MOSI            11      // LCD SPI1 TX
#define PIN_VIDEO_BASE          12      // HSTX DVI/HDMI: GPIO12-19 (4 differential pairs)
#define PIN_BUZZER              28      // buzzer (PWM)
// #define PIN_LED_COUNTER_BASE    26      // LED counter: 26, 27 (2 bits)
// #define PIN_LED_COUNTER_COUNT   2
#define PIN_BOARD_SMPS_MODE     23      // Pico 2 board: power supply mode
#define PIN_BOARD_VBUS_SENSE    24      // Pico 2 board: USB power detect
#define PIN_BOARD_LED           25      // Pico 2 board: onboard LED
// #define PIN_ADC_VBUS            26      // VBUS divider (ADC0)               -- used for reading voltage on ADC GPIO (vs. I2C ADS1115 for ADC readings)
// #define PIN_ADC_VREF            27      // LM4040 reference (ADC1)           -- used for reading voltage on ADC GPIO (vs. I2C ADS1115 for ADC readings)
// #define PIN_ADC_1V1             28      // 1V1 core rail (ADC2)              -- used for reading voltage on ADC GPIO (vs. I2C ADS1115 for ADC readings)
#define PIN_BOARD_VSYS_SENSE    29      // Pico 2 board: VSYS / 3 (ADC3)
#define PIN_SD_MISO             8       // SD card MISO (SPI1 RX, LCD module's SD slot)
#define PIN_SD_CS               22      // SD card chip select

#define PIN_I2S_BCK             20      // I2S bit clock from the WM8960 HAT
#define PIN_I2S_LRCK            21      // I2S word clock from the WM8960 HAT
#define PIN_I2S_DIN             26      // I2S data to the WM8960 HAT


#define PIN_VIDEO_COUNT         8


// Register all the pins above as reserved. Call once at startup.
void reserve_gpio_pins(void);

// Mark a pin as used by the system, with a short description shown in 'gpio list'
void gpioctl_reserve(unsigned pin, const char *owner);

// Handle the text after "gpio", e.g. "write 2 1" or "list"
void gpioctl_command(const char *args);

#endif // GPIOCTL_H
