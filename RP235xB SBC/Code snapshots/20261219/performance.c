#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "gpioctl.h"
#include "cpuload.h"
#include "performance.h"
#include "sysmon.h"
#include "console.h"

#define STRESS_SEED      0x12345678u
#define MATH_ITERATIONS  20000          // integer + float work per chunk
#define BUF_WORDS        1024           // 4 KB RAM buffer per core (internal RAM on purpose:
                                        // this is the memory the test is meant to exercise)

static uint32_t (*buffers)[BUF_WORDS];  // separate buffer for each core: from the heap while
                                        // the stress test runs (internal RAM is scarce)

static volatile bool     stress_request = false;  // core 0 -> core 1: please stress
static volatile bool     stress_stop    = false;  // core 0 -> core 1: stop now
static volatile bool     core1_active   = false;  // core 1 -> core 0: I'm stressing
static volatile uint32_t core1_iters    = 0;
static volatile uint32_t core1_errors   = 0;
static uint32_t          reference      = 0;      // known-good chunk result

// One deterministic chunk of work: integer math, floating-point math, and a
// RAM write/read pass. Always returns the same value on healthy hardware, so
// any difference from 'reference' means a computation or memory error.
static uint32_t work_chunk(uint core) {
    uint32_t x = STRESS_SEED;
    float f = 1.0f;
    for (int i = 0; i < MATH_ITERATIONS; i++) {
        x ^= x << 13;                   // xorshift32
        x ^= x >> 17;
        x ^= x << 5;
        f = f * 0.9999f + (float)(x & 0xFFu) * 0.001f;
    }

    volatile uint32_t *b = buffers[core];   // volatile: stops the compiler skipping RAM accesses
    for (uint32_t i = 0; i < BUF_WORDS; i++) {
        b[i] = x ^ (i * 0x9E3779B9u);
    }
    uint32_t sum = 0;
    for (uint32_t i = 0; i < BUF_WORDS; i++) {
        sum += b[i] ^ i;
    }

    uint32_t fbits;
    memcpy(&fbits, &f, sizeof(fbits));
    return x ^ sum ^ fbits;
}

bool stress_requested(void) {
    return stress_request;
}

void stress_core1_service(void) {
    if (!stress_request) return;

    core1_active = true;
    while (!stress_stop) {
        if (work_chunk(1) != reference) core1_errors++;
        core1_iters++;
        cpuload_enter(CPU_SOUND);       // no change of job: lets the load figures roll over each second
    }
    core1_active = false;
}

static bool wait_for(volatile bool *flag, bool value, uint32_t timeout_ms) {
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (*flag != value) {
        if (time_reached(deadline)) return false;
        tight_loop_contents();
    }
    return true;
}

void stress_run(int seconds, stress_tick_fn on_tick, stress_tick_fn on_idle) {
    if (seconds < 1)   seconds = 1;
    if (seconds > 600) seconds = 600;

    buffers = malloc(2 * BUF_WORDS * sizeof(uint32_t));
    if (!buffers) { printf("Stress test: not enough memory\n"); return; }
    reference    = work_chunk(0);
    core1_iters  = 0;
    core1_errors = 0;
    uint32_t core0_iters = 0, core0_errors = 0;

    float temp_start = sysinfo_read_temp_c();
    float temp_max   = temp_start;
    float vsys_min   = sysinfo_read_vsys();

    // Ask core 1 to join
    stress_stop    = false;
    stress_request = true;
    if (!wait_for(&core1_active, true, 2000)) {
        printf("Warning: core 1 did not join, running on core 0 only\n");
    }

    printf("\nStress test: %d s on both cores (Core0/Core1: calculations per second)\n", seconds);
    // Captions over the progress line's fixed-width fields (75 columns in all)
    printf("  %-22s %5s %9s %7s %7s %11s %6s\n",
           "Progress", "Done", "Seconds", "Temp", "Vsys", "Core0/Core1", "Errors");

    uint64_t next_report = time_us_64() + 1000000;
    uint32_t c0_last = 0, c1_last = 0;
    int elapsed = 0;

    while (elapsed < seconds) {
        if (work_chunk(0) != reference) core0_errors++;
        core0_iters++;
        if (on_idle) on_idle();         // between chunks (every few ms): the network and the rest carry on

        if (time_us_64() >= next_report) {
            elapsed++;
            next_report += 1000000;

            float t = sysinfo_read_temp_c();
            float v = sysinfo_read_vsys();
            if (t > temp_max) temp_max = t;
            if (v < vsys_min) vsys_min = v;

            // Progress bar, redrawn in place (\r = back to line start, \x1b[K = clear to end).
            // Fixed-width fields under the captions; 75 columns, so the 80-column
            // HDMI console doesn't wrap it (a wrapped line would scroll on every redraw).
            int pct = elapsed * 100 / seconds;
            char bar[21];
            int filled = pct * 20 / 100;
            for (int i = 0; i < 20; i++) bar[i] = (i < filled) ? '#' : '.';
            bar[20] = '\0';

            uint32_t c1 = core1_iters;
            printf("\r  [%s] %4d%% %4d/%-4d %5.1f C %5.2f V %5lu/%-5lu %6lu\x1b[K",
                   bar, pct, elapsed, seconds, t, v,
                   (unsigned long)(core0_iters - c0_last),
                   (unsigned long)(c1 - c1_last),
                   (unsigned long)(core0_errors + core1_errors));
            fflush(stdout);
            c0_last = core0_iters;
            c1_last = c1;

            gpio_put(PIN_HEARTBEAT_LED, !gpio_get_out_level(PIN_HEARTBEAT_LED));   // heartbeat (xor_mask only reaches GPIO0-31)
            if (on_tick) on_tick();                       // let the caller refresh things
        }
    }

    // Stop core 1 (clear the request first so it doesn't re-enter)
    stress_request = false;
    stress_stop    = true;
    if (!wait_for(&core1_active, false, 1000)) {
        printf("Warning: core 1 did not stop\n");     // (its buffer stays: it may still be using it)
    } else {
        free(buffers);
        buffers = NULL;
    }

    uint32_t errors = core0_errors + core1_errors;
    printf("\nStress test complete: %s\n",
       errors ? ANSI_BOLD ANSI_BRED "FAIL" ANSI_RESET
              : ANSI_BOLD ANSI_BGREEN "PASS" ANSI_RESET);
    printf("  Iterations  : core0 = %lu, core1 = %lu\n",
           (unsigned long)core0_iters, (unsigned long)core1_iters);
    printf("  Errors      : core0 = %lu, core1 = %lu\n",
           (unsigned long)core0_errors, (unsigned long)core1_errors);
    float rise = temp_max - temp_start;
    printf("  Temperature : %.1f C (%.1f F) start, %.1f C (%.1f F) peak, +%.1f C (%.1f F)\n",
           temp_start, temp_start * 9.0f / 5.0f + 32.0f,
           temp_max,   temp_max   * 9.0f / 5.0f + 32.0f,
           rise,       rise * 9.0f / 5.0f);
    printf("  VSYS min    : %.2f V\n\n", vsys_min);
}
