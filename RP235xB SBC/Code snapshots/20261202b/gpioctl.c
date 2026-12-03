#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "gpioctl.h"
#include "sysmon.h"

static const char *reserved_owner[NUM_BANK0_GPIOS];    // NULL = not reserved
static bool        claimed[NUM_BANK0_GPIOS];           // configured by this command

static const struct { unsigned pin; const char *owner; } system_pins[] = {
    { PIN_I2C1_SDA,         "I2C1 SDA" },
    { PIN_I2C1_SCL,         "I2C1 SCL" },
    { PIN_LCD_BL,           "LCD backlight" },
    { PIN_LCD_DC,           "LCD DC" },
    { PIN_LCD_RST,          "LCD reset" },
    { PIN_LCD_CS,           "LCD CS" },
    { PIN_LCD_SCK,          "LCD SCK" },
    { PIN_LCD_MOSI,         "LCD MOSI" },
    { PIN_BUZZER,           "buzzer" },
    { PIN_BOARD_SMPS_MODE,  "board: SMPS mode" },
    { PIN_BOARD_VBUS_SENSE, "board: VBUS sense" },
    { PIN_BOARD_LED,        "onboard LED" },
    { PIN_BOARD_VSYS_SENSE, "board: VSYS sense" },
    { PIN_SD_MISO,          "SD MISO" },
    { PIN_SD_CS,            "SD CS" },
    { PIN_I2S_BCK,          "I2S BCK" },
    { PIN_I2S_LRCK,         "I2S LRCK" },
    { PIN_I2S_DIN,          "I2S DIN" },    
    #if !RAILS_USE_ADS1115      // used for voltage rail readings when not using the ADS1115
        { PIN_ADC_VBUS,         "ADC: VBUS" },
        { PIN_ADC_VREF,         "ADC: 3V3 reference" },
        { PIN_ADC_1V1,          "ADC: 1V1" },
    #endif    
};

void reserve_gpio_pins(void) {
    for (size_t i = 0; i < count_of(system_pins); i++) {
        gpioctl_reserve(system_pins[i].pin, system_pins[i].owner);
    }
    // for (unsigned i = 0; i < PIN_LED_COUNTER_COUNT; i++) {
    //     gpioctl_reserve(PIN_LED_COUNTER_BASE + i, "LED counter");
    // }
    for (unsigned i = 0; i < PIN_VIDEO_COUNT; i++) {
        gpioctl_reserve(PIN_VIDEO_BASE + i, "DVI/HDMI");
    }    
}

void gpioctl_reserve(unsigned pin, const char *owner) {
    if (pin < NUM_BANK0_GPIOS) reserved_owner[pin] = owner;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// GPIO function-select numbers (RP2350 datasheet: F0-F11, 0x1F = not connected)
#define FUNC_SIO    5       // software-controlled GPIO
#define FUNC_NULL   0x1F    // not connected

static const char *func_name(unsigned pin, unsigned f) {
    static const char *names[] = {
        "F0",   "SPI",  "UART", "I2C",  "PWM",  "SIO",      // 0-5
        "PIO0", "PIO1", "PIO2", "F9",   "USB",  "UART",     // 6-11
    };
    if (f == FUNC_NULL) return "-";                         // not connected
    if (f == 0 && pin >= 12 && pin <= 19) return "HSTX";    // F0 is HSTX on GPIO12-19
    if (f < count_of(names)) return names[f];
    return "other";
}

static const char *pull_name(unsigned pin) {
    if (gpio_is_pulled_up(pin))   return "up";
    if (gpio_is_pulled_down(pin)) return "down";
    return "none";
}

static bool valid_pin(int pin) {
    if (pin < 0 || pin >= NUM_BANK0_GPIOS) {
        printf(ANSI_RED "No such pin: %d" ANSI_RESET " (0-%d)\n", pin, NUM_BANK0_GPIOS - 1);
        return false;
    }
    return true;
}

// May this command reconfigure or drive the pin?
static bool pin_is_free(int pin) {
    if (!valid_pin(pin)) return false;

    if (reserved_owner[pin]) {
        printf(ANSI_RED "GPIO%d is reserved (%s)" ANSI_RESET "\n", pin, reserved_owner[pin]);
        return false;
    }
    unsigned f = gpio_get_function(pin);
    if (f != FUNC_NULL && f != FUNC_SIO) {
        printf(ANSI_RED "GPIO%d is in use as %s" ANSI_RESET "\n", pin, func_name(pin, f));
        return false;
    }
    if (f == FUNC_SIO && !claimed[pin]) {
        printf(ANSI_RED "GPIO%d is in use by other code" ANSI_RESET "\n", pin);
        return false;
    }
    return true;
}

static void print_pin(unsigned pin) {
    unsigned f = gpio_get_function(pin);
    bool sio = (f == FUNC_SIO);
    bool out = sio && gpio_get_dir(pin);

    printf("  GPIO%-2u  %-5s  %-3s  " ANSI_BGREEN "level %d" ANSI_RESET "  " ANSI_BBLUE "pull %-4s" ANSI_RESET,
        pin, func_name(pin, f), sio ? (out ? "out" : "in") : "-",
        gpio_get(pin), pull_name(pin));
    if (reserved_owner[pin]) printf("  " ANSI_YELLOW "[%s]" ANSI_RESET, reserved_owner[pin]);
    else if (claimed[pin])   printf("  " ANSI_CYAN "[gpio cmd]" ANSI_RESET);
    printf("\n");
}

static void print_usage(void) {
    printf("\n");
    printf("  gpio list               Show all pins (function, direction, level, pull)\n");
    printf("  gpio read N             Read pin N (never changes the pin)\n");
    printf("  gpio write N 0|1        Make pin N an output and drive it low/high\n");
    printf("  gpio toggle N           Invert an output set with 'gpio write'\n");
    printf("  gpio input N [up|down]  Make pin N an input, optional pull-up/down\n");
    printf("  gpio release N          Return pin N to safe state (disconnected, no pull)\n");
    printf("\n  Reserved pins (shown in " ANSI_YELLOW "yellow" ANSI_RESET " in 'gpio list') can be read but not changed.\n");
    printf("  " ANSI_BRED "Only drive pins you know are safe to drive." ANSI_RESET "\n\n");
}

// ---------------------------------------------------------------------------
// Command handler
// ---------------------------------------------------------------------------

void gpioctl_command(const char *args) {
    char sub[16] = "", opt[16] = "";
    int pin = -1;
    int n = sscanf(args, "%15s %d %15s", sub, &pin, opt);

    if (n < 1 || strcmp(sub, "help") == 0) {
        print_usage();

    } else if (strcmp(sub, "list") == 0) {
        printf("\n");
        for (unsigned p = 0; p < NUM_BANK0_GPIOS; p++) print_pin(p);
        printf("\n");

    } else if (n < 2) {
        printf(ANSI_RED "Missing pin number" ANSI_RESET " (type 'gpio help')\n");

    } else if (strcmp(sub, "read") == 0) {
        if (!valid_pin(pin)) return;
        print_pin(pin);
        if (gpio_get_function(pin) == FUNC_NULL) {
            printf("  (pin not configured; 'gpio input %d' first for a reliable reading)\n", pin);
        }

    } else if (strcmp(sub, "write") == 0) {
        if (n < 3 || (strcmp(opt, "0") != 0 && strcmp(opt, "1") != 0)) {
            printf(ANSI_RED "Usage: gpio write N 0|1" ANSI_RESET "\n");
            return;
        }
        if (!pin_is_free(pin)) return;
        if (!claimed[pin] || !gpio_get_dir(pin)) {
            gpio_init(pin);
            gpio_disable_pulls(pin);
            gpio_set_dir(pin, GPIO_OUT);
            claimed[pin] = true;
        }
        gpio_put(pin, opt[0] == '1');
        print_pin(pin);

    } else if (strcmp(sub, "toggle") == 0) {
        if (!pin_is_free(pin)) return;
        if (!claimed[pin] || !gpio_get_dir(pin)) {
            printf(ANSI_RED "GPIO%d is not an output" ANSI_RESET " (use 'gpio write' first)\n", pin);
            return;
        }
        gpio_put(pin, !gpio_get_out_level(pin));
        print_pin(pin);

    } else if (strcmp(sub, "input") == 0) {
        if (!pin_is_free(pin)) return;
        gpio_init(pin);                         // input by default
        claimed[pin] = true;
        if      (strcmp(opt, "up") == 0)   gpio_pull_up(pin);
        else if (strcmp(opt, "down") == 0) gpio_pull_down(pin);
        else if (opt[0] == '\0' || strcmp(opt, "none") == 0) gpio_disable_pulls(pin);
        else {
            printf(ANSI_RED "Unknown pull: %s" ANSI_RESET " (up, down or none)\n", opt);
            gpio_disable_pulls(pin);
        }
        sleep_us(50);                           // let a pull settle before reading
        print_pin(pin);

    } else if (strcmp(sub, "release") == 0) {
        if (!pin_is_free(pin)) return;
        gpio_set_dir(pin, GPIO_IN);             // stop driving first
        gpio_disable_pulls(pin);
        gpio_deinit(pin);                       // disconnect from SIO
        claimed[pin] = false;
        print_pin(pin);

    } else {
        printf(ANSI_RED "Unknown gpio command: %s" ANSI_RESET " (type 'gpio help')\n", sub);
    }
}
