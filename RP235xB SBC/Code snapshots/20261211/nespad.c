#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "nespad.h"

// Timing, as an NES does it: a 12 us latch pulse, then 6 us half-periods
#define LATCH_US    12
#define HALF_US     6
// Read 16 bits: the 8 buttons, then 8 more. An NES controller's 4021 shifts
// in zeros after its 8 buttons, so a connected controller drives the line low
// there; with nothing connected, the pull-up keeps it high.
#define READ_BITS   16

static const int data_pins[NESPAD_COUNT] = { NESPAD_PIN_DATA1, NESPAD_PIN_DATA2 };
static bool ready;

static void out_pin(uint pin) {
    gpio_init(pin);
    gpio_put(pin, 0);
    gpio_set_dir(pin, GPIO_OUT);
}

void nespad_init(void) {
    out_pin(NESPAD_PIN_LATCH);
    out_pin(NESPAD_PIN_CLOCK);
    for (int i = 0; i < NESPAD_COUNT; i++) {
        if (data_pins[i] < 0) continue;
        gpio_init((uint)data_pins[i]);          // digital input (not adc_gpio_init)
        gpio_set_dir((uint)data_pins[i], GPIO_IN);
        gpio_pull_up((uint)data_pins[i]);
    }
    ready = true;
}

void nespad_read(uint8_t buttons[NESPAD_COUNT], bool connected[NESPAD_COUNT]) {
    uint32_t raw[NESPAD_COUNT] = { 0 };         // bit n = line level after n clocks
    if (!ready) nespad_init();

    gpio_put(NESPAD_PIN_LATCH, 1);
    busy_wait_us_32(LATCH_US);
    gpio_put(NESPAD_PIN_LATCH, 0);
    busy_wait_us_32(HALF_US);
    for (int b = 0; b < READ_BITS; b++) {
        for (int i = 0; i < NESPAD_COUNT; i++) {
            if (data_pins[i] >= 0 && gpio_get((uint)data_pins[i])) raw[i] |= 1u << b;
        }
        gpio_put(NESPAD_PIN_CLOCK, 1);
        busy_wait_us_32(HALF_US);
        gpio_put(NESPAD_PIN_CLOCK, 0);
        busy_wait_us_32(HALF_US);
    }

    for (int i = 0; i < NESPAD_COUNT; i++) {
        bool present = data_pins[i] >= 0 && (raw[i] & 0xFF00u) != 0xFF00u;
        buttons[i] = present ? (uint8_t)~raw[i] : 0;        // low = pressed
        if (connected) connected[i] = present;
    }
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static const char *const names[8] = { "A", "B", "SELECT", "START", "UP", "DOWN", "LEFT", "RIGHT" };

// One line per controller (fits 80 columns)
static void print_pad(int i, uint8_t b, bool present) {
    printf("  Pad %d: ", i + 1);
    if (data_pins[i] < 0) { printf("not configured\x1b[K"); return; }
    if (!present) { printf(ANSI_GRAY "not connected" ANSI_RESET "\x1b[K"); return; }
    for (int k = 0; k < 8; k++) {
        if (b & (1u << k)) printf(ANSI_BGREEN "%s" ANSI_RESET " ", names[k]);
        else               printf(ANSI_GRAY "%s" ANSI_RESET " ", names[k]);
    }
    printf("\x1b[K");
}

static void pad_status(void) {
    uint8_t b[NESPAD_COUNT];
    bool c[NESPAD_COUNT];
    nespad_read(b, c);
    printf("NES controllers: LATCH GPIO%d, CLOCK GPIO%d, DATA GPIO%d / %d\n",
           NESPAD_PIN_LATCH, NESPAD_PIN_CLOCK, NESPAD_PIN_DATA1, NESPAD_PIN_DATA2);
    for (int i = 0; i < NESPAD_COUNT; i++) {
        print_pad(i, b[i], c[i]);
        printf("\n");
    }
    printf("  'pad watch' shows them live (pressed buttons in green)\n");
}

static void pad_watch(void) {
    printf("Press buttons on the controllers; any key on the keyboard stops.\n\n\n");
    uint8_t last[NESPAD_COUNT] = { 0xFF, 0xFF };
    bool last_c[NESPAD_COUNT] = { false, false };
    bool first = true;
    while (!console_key_pressed()) {
        uint8_t b[NESPAD_COUNT];
        bool c[NESPAD_COUNT];
        nespad_read(b, c);
        bool changed = first;
        for (int i = 0; i < NESPAD_COUNT; i++) {
            if (b[i] != last[i] || c[i] != last_c[i]) changed = true;
            last[i] = b[i];
            last_c[i] = c[i];
        }
        if (changed) {
            printf("\x1b[2A\r");                // back up over the two lines
            for (int i = 0; i < NESPAD_COUNT; i++) {
                print_pad(i, b[i], c[i]);
                printf("\n");
            }
            first = false;
        }
        sleep_ms(16);                           // about 60 reads a second, as a game would
    }
}

bool nespad_handle(const char *line) {
    if (strcmp(line, "pad") == 0) {
        pad_status();
    } else if (strcmp(line, "pad watch") == 0) {
        pad_watch();
    } else if (strncmp(line, "pad ", 4) == 0) {
        printf("Usage: pad  (state of both controllers)   pad watch  (live)\n");
    } else {
        return false;
    }
    return true;
}
