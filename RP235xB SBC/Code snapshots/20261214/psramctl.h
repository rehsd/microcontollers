#ifndef PSRAMCTL_H
#define PSRAMCTL_H

// External PSRAM (APS6404L, 8 MB) on QSPI chip-select 1, GPIO47.
//
// The Pico SDK's hardware_psram does the work. At boot (before main), its
// runtime init reads the chip's ID on GPIO47 (PICO_AUTO_DETECT_PSRAM_SIZE in the
// board header) and, if a chip answers, sets up the QMI for quad reads/writes.
// That happens at the default 150 MHz clock, so psramctl_init() re-tunes the
// timing for the final clk_sys after video_clock_init().
//
// Once set up, PSRAM is plain memory:
//   0x11000000  through the XIP cache (fast for repeated access)
//   0x15000000  same memory, bypassing the cache
// Variables can be placed there with __uninitialized_psram(group) or __in_psram(group).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PSRAMCTL_CACHED_BASE    0x11000000u
#define PSRAMCTL_UNCACHED_BASE  0x15000000u

// Highest PSRAM clock to allow. The APS6404L is rated to 133 MHz; with clk_sys
// at 252 MHz that gives clk_sys / 2 = 126 MHz. If 'memtest psram' shows errors,
// try 84000000 (clk_sys / 3) to rule out signal problems on the board.
#ifndef PSRAMCTL_MAX_HZ
#define PSRAMCTL_MAX_HZ         133000000u
#endif

// Re-tune the PSRAM timing for the current clk_sys. Call right after
// video_clock_init(), before core 1 starts (it briefly turns XIP off).
void   psramctl_init(void);

bool   psramctl_ready(void);        // a chip was detected and set up
size_t psramctl_size(void);         // bytes, 0 if none
uint32_t psramctl_clock_hz(void);   // actual PSRAM clock (clk_sys / divisor)

// Console: 'psram' (info). Returns true if the line was handled.
bool   psramctl_handle(const char *line);

#endif // PSRAMCTL_H
