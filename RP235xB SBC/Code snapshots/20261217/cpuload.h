#ifndef CPULOAD_H
#define CPULOAD_H

// How busy each processor core is, and on what.
//
// Each core's loop tells this module what it is working on (cpuload_enter /
// cpuload_leave) and does its waiting through cpuload_sleep_us(). The time
// between those calls is added up per job, and once a second the totals become
// the figures cpuload_get() returns (in thousandths of the second).
//
// Interrupts are the one thing the loop can't see: an interrupt that arrives
// while the core is asleep wakes it, runs, and lets it sleep again, all inside
// the sleep call. So now and then (about every tenth of a second) a wait is
// spent awake instead, watching the clock: any jump of 2 microseconds or more
// between two looks is time an interrupt took. The share found that way is
// applied to all of the core's waiting and reported as CPU_IRQ. It is an
// estimate, good to a few percent. Interrupts that arrive while a job is
// running count toward that job.
//
// Costs: two clock reads per job switch; no changes to any interrupt handler.
// Any core. Each core only writes its own figures.

#include <stdint.h>

typedef enum {
    CPU_IDLE,       // asleep, waiting for the next thing to do
    CPU_IRQ,        // interrupts during those waits (estimated): video and audio on core 0, the USB timer on core 1
    CPU_CONSOLE,    // reading keys and running commands
    CPU_PROGRAM,    // a program started with 'run'
    CPU_NET,        // network: link, DHCP, telnet, FTP, web; HTTPS encryption (core 1)
    CPU_VIDEO,      // HDMI console drawing, hot-plug watch
    CPU_STORAGE,    // SD card watch and mounting
    CPU_AUDIO,      // feeding the file player
    CPU_LCD,        // the TFT status screen
    CPU_USB,        // the USB keyboard (core 1)
    CPU_SOUND,      // buzzer tunes and the stress test's share (core 1), only while one runs
    CPU_OTHER,      // the loop itself, and start-up
    CPU_JOBS
} cpu_job_t;

#define CPULOAD_CORES 2

// Say what this core is working on now. Returns what it was working on, to
// hand back to cpuload_leave() when done (so these nest).
int  cpuload_enter(int job);
void cpuload_leave(int previous);

// Wait, counted as idle. Use in place of sleep_us() / sleep_ms() in a core's loop.
void cpuload_sleep_us(uint32_t us);

// The last complete second on a core: thousandths spent on each job (they add
// up to about 1000). Returns thousandths busy, i.e. everything but CPU_IDLE.
unsigned cpuload_get(int core, uint16_t permille[CPU_JOBS]);

const char *cpuload_name(int job);      // "console", "network", ...

// Each core's job right now (readable from an interrupt)
extern volatile uint8_t cpuload_now[];

#endif // CPULOAD_H
