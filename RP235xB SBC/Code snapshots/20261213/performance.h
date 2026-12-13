#ifndef PERFORMANCE_H
#define PERFORMANCE_H

#include <stdbool.h>

// Called once per second during the test (on core 0), e.g. to refresh a display
typedef void (*stress_tick_fn)(void);

// Run a stress test on both cores for the given number of seconds (1-600).
// on_tick may be NULL. Call from core 0. Blocks until done.
void stress_run(int seconds, stress_tick_fn on_tick);

// Core 1 side: true while core 0 is asking core 1 to stress.
// Core 1 code should check this to stop what it's doing (e.g. the song).
bool stress_requested(void);

// Core 1 side: call regularly from core 1's main loop. If a stress test has
// been requested, runs the core 1 workload until core 0 ends the test.
void stress_core1_service(void);

#endif // PERFORMANCE_H
