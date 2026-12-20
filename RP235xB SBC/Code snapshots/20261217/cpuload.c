#include <string.h>
#include "pico/stdlib.h"
#include "cpuload.h"

#define WINDOW_US       1000000u        // figures are for one second at a time
#define PROBE_EVERY_US  100000u         // how often a wait is spent watching for interrupts
#define PROBE_MIN_US    1000u           // only waits this long are used for it ...
#define PROBE_MAX_US    2000u           // ... and no more than this much of one
#define GAP_US          2u              // a jump this big between two looks at the clock is an interrupt

typedef struct {
    int      job;                       // what the core is doing now
    uint32_t since;                     // ... since when (microseconds, wraps every 71 minutes)
    uint32_t window_start;
    uint32_t us[CPU_JOBS];              // this second so far
    uint32_t last_probe;
    uint32_t irq_share;                 // of waiting time taken by interrupts, 0-65536 (smoothed)
    bool     started;
    volatile uint16_t permille[CPU_JOBS];   // the last complete second (read by the other core)
} core_t;

static core_t cores[CPULOAD_CORES];
volatile uint8_t cpuload_now[CPULOAD_CORES];        // each core's job right now (video.c's interrupt notes it)

static const char *const names[CPU_JOBS] = {
    "idle", "interrupts", "console", "program", "network", "video", "storage", "audio", "LCD",
    "USB keyboard", "tune/stress", "other",
};

const char *cpuload_name(int job) { return (job >= 0 && job < CPU_JOBS) ? names[job] : "?"; }

int cpuload_enter(int job) {
    core_t *c = &cores[get_core_num()];
    uint32_t now = time_us_32();
    if (!c->started) {
        c->started = true;
        c->job = CPU_OTHER;
        c->since = c->window_start = c->last_probe = now;
    }
    c->us[c->job] += now - c->since;
    c->since = now;
    int previous = c->job;
    if (job >= 0 && job < CPU_JOBS) { c->job = job; cpuload_now[get_core_num()] = (uint8_t)job; }

    uint32_t window = now - c->window_start;
    if (window >= WINDOW_US) {                      // a second is complete: publish it and start the next
        uint32_t irq = (uint32_t)(((uint64_t)c->us[CPU_IDLE] * c->irq_share) >> 16);
        c->us[CPU_IDLE] -= irq;
        c->us[CPU_IRQ]  += irq;
        for (int j = 0; j < CPU_JOBS; j++) {
            c->permille[j] = (uint16_t)(((uint64_t)c->us[j] * 1000u + window / 2) / window);
            c->us[j] = 0;
        }
        c->window_start = now;
    }
    return previous;
}

void cpuload_leave(int previous) { cpuload_enter(previous); }

// Stay awake for 'us', looking at the clock over and over. Two looks are well
// under a microsecond apart, so a bigger jump is time an interrupt took.
static void probe(core_t *c, uint32_t us) {
    uint32_t start = time_us_32(), prev = start, stolen = 0, t;
    while ((t = time_us_32()) - start < us) {
        uint32_t dt = t - prev;
        if (dt >= GAP_US) stolen += dt;
        prev = t;
    }
    uint32_t took = prev - start;
    if (took == 0) return;
    if (stolen > took) stolen = took;
    uint32_t share = (uint32_t)(((uint64_t)stolen << 16) / took);
    c->irq_share = (c->irq_share * 7 + share) / 8;  // smooth over about eight probes
}

void cpuload_sleep_us(uint32_t us) {
    int previous = cpuload_enter(CPU_IDLE);
    core_t *c = &cores[get_core_num()];
    uint32_t now = time_us_32();
    if (us >= PROBE_MIN_US && now - c->last_probe >= PROBE_EVERY_US) {
        c->last_probe = now;
        uint32_t watch = us > PROBE_MAX_US ? PROBE_MAX_US : us;
        probe(c, watch);
        us -= watch;
    }
    if (us > 0) sleep_us(us);
    cpuload_leave(previous);
}

unsigned cpuload_get(int core, uint16_t permille[CPU_JOBS]) {
    unsigned busy = 0;
    for (int j = 0; j < CPU_JOBS; j++) {
        uint16_t v = (core >= 0 && core < CPULOAD_CORES) ? cores[core].permille[j] : 0;
        if (permille) permille[j] = v;
        if (j != CPU_IDLE) busy += v;
    }
    return busy > 1000 ? 1000 : busy;
}
