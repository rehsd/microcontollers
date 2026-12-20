#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "spibus.h"
#include "mcp23s17.h"
#include "seg7.h"

#define SEG7_ADDR   0       // expander hardware address (A0-A2 to GND)

// Hex digits 0-F in segment bits (A = bit 0 ... G = bit 6); b and d lowercase
static const uint8_t font[16] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07,     // 0-7
    0x7F, 0x6F, 0x77, 0x7C, 0x39, 0x5E, 0x79, 0x71      // 8 9 A b C d E F
};

static bool    ready = false;
static seg7_hook_fn idle_hook = NULL;
static seg7_hook_fn tick_hook = NULL;
static absolute_time_t next_tick;
static uint8_t shown_left = 0, shown_right = 0;     // segments lit now

bool seg7_present(void) { return ready; }

bool seg7_init(void) {
    if (ready) return true;
    if (!mcp23s17_probe(SEG7_ADDR)) return false;
    // Latches high (segments off) before the pins become outputs, so the
    // display doesn't flash "8.8." on the way
    mcp23s17_write16(SEG7_ADDR, MCP23S17_OLATA, 0xFFFF);
    mcp23s17_write16(SEG7_ADDR, MCP23S17_IODIRA, 0x0000);
    shown_left = shown_right = 0;
    ready = true;
    return true;
}

void seg7_raw(uint8_t left, uint8_t right) {
    if (!seg7_init()) return;
    // Common anode: LOW lights a segment, so invert. Port A = left digit.
    uint16_t latch = (uint16_t)((uint8_t)~left | ((uint8_t)~right << 8));
    mcp23s17_write16(SEG7_ADDR, MCP23S17_OLATA, latch);
    shown_left = left;
    shown_right = right;
}

void seg7_show_dec(unsigned value) {
    value %= 100;
    seg7_raw(font[value / 10], font[value % 10]);
}

void seg7_show_hex(unsigned value) {
    value &= 0xFF;
    seg7_raw(font[value >> 4], font[value & 0x0F]);
}

void seg7_off(void) {
    seg7_raw(0, 0);
}

void seg7_set_hooks(seg7_hook_fn idle, seg7_hook_fn tick) {
    idle_hook = idle;
    tick_hook = tick;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

// Wait up to ms milliseconds, keeping the background work and the once-a-second
// tick going; true if a key was pressed. The LCD and the expander share SPI0,
// but both run here on core 0, one transfer at a time, so they don't collide.
static bool wait_or_key(unsigned ms) {
    absolute_time_t until = make_timeout_time_ms(ms);
    do {
        if (console_key_pressed()) return true;
        if (idle_hook) idle_hook();
        if (tick_hook && time_reached(next_tick)) {
            tick_hook();
            next_tick = make_timeout_time_ms(1000);
        }
        sleep_ms(5);
    } while (!time_reached(until));
    return console_key_pressed();
}

static bool need_display(void) {
    if (seg7_init()) return true;
    printf(ANSI_RED "No MCP23S17 answered on SPI0 slot %d." ANSI_RESET "\n", SPIBUS_SLOT_EXP);
    printf("  Check: VDD 3.3 V (pin 9), VSS (10), CS from the decoder's Y6 (11),\n");
    printf("  SCK GPIO6 (12), SI GPIO7 (13), SO GPIO4 (14), A0-A2 to GND (15-17),\n");
    printf("  RESET pulled up to 3.3 V (18).\n");
    return false;
}

static void seg_status(void) {
    bool found = seg7_init();
    printf("7-segment display (MCP23S17 on SPI0 slot %d, address %d, %.1f MHz): %s\n",
           SPIBUS_SLOT_EXP, SEG7_ADDR, MCP23S17_SPI_HZ / 1e6,
           found ? ANSI_GREEN "found" ANSI_RESET : ANSI_RED "not found" ANSI_RESET);
    if (found) printf("  Segments lit: left 0x%02X, right 0x%02X (bit 0 = A ... bit 7 = DP)\n",
                      shown_left, shown_right);
}

static void seg_test(void) {
    static const char *names = "ABCDEFGP";      // P = decimal point
    next_tick = make_timeout_time_ms(1000);
    printf("All segments on...\n");
    seg7_raw(0xFF, 0xFF);
    if (wait_or_key(1500)) { seg7_off(); return; }
    printf("Each segment in turn, left digit then right (any key stops): ");
    for (int d = 0; d < 2; d++) {
        for (int s = 0; s < 8; s++) {
            uint8_t bit = (uint8_t)(1u << s);
            seg7_raw(d == 0 ? bit : 0, d == 0 ? 0 : bit);
            printf("%c", names[s]);
            if (wait_or_key(400)) { printf("\n"); seg7_off(); return; }
        }
        printf(" ");
    }
    printf("\nDone.\n");
    seg7_off();
}

static void seg_count(bool hex, unsigned ms) {
    unsigned top = hex ? 0x100 : 100;
    printf("Counting %s every %u ms, wrapping back to 00 (any key stops)\n\n",
           hex ? "00-FF in hex" : "00-99 in decimal", ms);
    unsigned n = 0;
    next_tick = make_timeout_time_ms(1000);
    for (;;) {
        if (hex) seg7_show_hex(n); else seg7_show_dec(n);
        printf(hex ? "\r  %02X " : "\r  %02u ", n);
        if (wait_or_key(ms)) break;
        n = (n + 1) % top;
    }
    printf("\nStopped (display keeps the last value; 'seg off' clears it).\n");
}

static void seg_usage(void) {
    printf("Usage: seg                  display status\n");
    printf("       seg test             all segments, then each one in turn\n");
    printf("       seg 42               show 0-99\n");
    printf("       seg x 3F             show 00-FF in hex\n");
    printf("       seg count [hex] [ms] count up and wrap (default decimal, 250 ms)\n");
    printf("       seg raw LL RR        segment bits in hex (bit 0 = A ... bit 7 = DP)\n");
    printf("       seg off              all segments off\n");
}

bool seg7_handle(const char *line) {
    if (strncmp(line, "seg", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    const char *arg = line[3] ? line + 4 : "";
    while (*arg == ' ') arg++;

    if (*arg == '\0') { seg_status(); return true; }
    if (strcmp(arg, "help") == 0) { seg_usage(); return true; }
    if (!need_display()) return true;

    char *end;
    if (strcmp(arg, "test") == 0) {
        seg_test();
    } else if (strcmp(arg, "off") == 0) {
        seg7_off();
    } else if (strncmp(arg, "count", 5) == 0 && (arg[5] == '\0' || arg[5] == ' ')) {
        bool hex = false;
        unsigned ms = 250;
        const char *p = arg + 5;
        while (*p) {
            while (*p == ' ') p++;
            if (strncmp(p, "hex", 3) == 0 && (p[3] == '\0' || p[3] == ' ')) { hex = true; p += 3; }
            else if (strncmp(p, "dec", 3) == 0 && (p[3] == '\0' || p[3] == ' ')) { hex = false; p += 3; }
            else if (*p) {
                long v = strtol(p, &end, 10);
                if (end == p || v < 10 || v > 10000) { seg_usage(); return true; }
                ms = (unsigned)v;
                p = end;
            }
        }
        seg_count(hex, ms);
    } else if (arg[0] == 'x' && arg[1] == ' ') {
        long v = strtol(arg + 2, &end, 16);
        if (end == arg + 2 || *end || v < 0 || v > 0xFF) { seg_usage(); return true; }
        seg7_show_hex((unsigned)v);
    } else if (strncmp(arg, "raw ", 4) == 0) {
        long l = strtol(arg + 4, &end, 16);
        const char *p = end;
        long r = strtol(p, &end, 16);
        if (end == p || *end || l < 0 || l > 0xFF || r < 0 || r > 0xFF) { seg_usage(); return true; }
        seg7_raw((uint8_t)l, (uint8_t)r);
    } else {
        long v = strtol(arg, &end, 10);
        if (end == arg || *end || v < 0 || v > 99) { seg_usage(); return true; }
        seg7_show_dec((unsigned)v);
    }
    return true;
}
