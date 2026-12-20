#ifndef FAULTLOG_H
#define FAULTLOG_H

// Crash and lock-up notes that survive a restart.
//
// A crash (HardFault) records where it happened and restarts the board; so
// does a panic() in the Pico SDK (with its message; the link wraps panic). A
// "watch" arms the watchdog around something risky (e.g. 'video test 3'); if
// it stops being fed, the watchdog restarts the board. Either way the note is
// kept in RAM that isn't cleared at start-up, and faultlog_report() prints it
// on the next boot.

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint32_t magic;
    uint32_t kind;              // FAULTLOG_WATCH or FAULTLOG_CRASH
    char     what[16];          // name of the watched activity
    uint32_t stage;             // how far it got (set by the caller as it goes)
    uint32_t pc, lr, xpsr;      // crash: the stacked registers
    uint32_t cfsr, hfsr, bfar;  // crash: fault status
    uint32_t isr_max, isr_late, frames, line;   // video interrupt figures
    uint32_t pkt_ns, smp_ns;    // HDMI audio cost measured before the test (ns)
    // Timestamps (us, time_us_32) of the last sign of life from each part
    uint32_t t_start;           // watch started
    uint32_t t_thread;          // the test itself (stage changes, wait loops)
    uint32_t t_isr;             // video interrupt
    uint32_t t_build;           // HDMI audio island builder
    uint32_t n_build;           // builder runs
    uint32_t taken, made;       // HDMI audio lines taken by video / built
    uint32_t flags;             // bit 0 audio_want, 1 audio_on, 2 hdmi_on
    uint32_t frames0;           // video frame count when the watch started
    uint32_t icsr;              // what the video interrupt found underneath it:
    uint32_t iabr0, iabr1;      //   ICSR (RETTOBASE = straight back to the test) and active IRQs
    uint32_t base_seen;         // video interrupts that would return straight to the test
    char     msg[96];           // panic: the SDK's message
    uint32_t sp;                // crash: where the registers were stacked
    char     prog[48];          // crash: the program that was running, if any
    uint32_t core;              // crash: which core
} faultlog_t;

extern faultlog_t faultlog;

enum { FAULTLOG_NONE, FAULTLOG_WATCH, FAULTLOG_CRASH, FAULTLOG_PANIC };

// At boot: print the note from the last restart, if any, then clear it
void faultlog_report(void);
// Background: once the SD card is there, the last restart's report (if
// any) is added to \Reports\crash.log, so it can be read later
void faultlog_task(void);
// A note in \Reports\crash.log now (a program that crashed: app.c)
void faultlog_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// app.c: while a program runs, its name and code area. A fault in the
// program's own code ends just the program (app_fault_resume) instead of
// restarting the board.
extern volatile bool     app_fault_armed;
extern volatile uint32_t app_fault_pc, app_fault_lr, app_fault_cfsr;
extern volatile uint32_t app_fault_lo, app_fault_hi;    // the running program's code and data
extern char              app_fault_name[48];
void app_fault_resume(void);

// Arm the watchdog (timeout_ms) around 'what'; feed it while things are fine
void faultlog_watch_start(const char *what, uint32_t timeout_ms);
void faultlog_watch_feed(void);
void faultlog_watch_stop(void);
bool faultlog_watching(void);

// Restart if the board hangs (Settings > Advanced): the watchdog is fed
// every second from a timer, as long as the main loop has shown a sign of
// life (faultlog_beat) within 'seconds'; past that (or with interrupts off
// for 16 s) the board restarts, and the next start-up says so. 0: off.
// trial: on for a settings trial whatever the setting (gui_settings.c)
void faultlog_hang_set(int seconds);
int  faultlog_hang_seconds(void);
void faultlog_hang_trial(bool on);
void faultlog_beat(void);                       // the main loop (and long jobs): still going

uint32_t faultlog_now(void);
static inline void faultlog_stage(uint32_t s) {
    faultlog.stage = s;
    *(volatile uint32_t *)&faultlog.t_thread = faultlog_now();
}

#endif // FAULTLOG_H
