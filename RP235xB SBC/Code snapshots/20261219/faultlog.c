#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/structs/psm.h"
#include "console.h"
#include "faultlog.h"
#include "ff.h"
#include "fs.h"
#include "rtc.h"
#include "shredos.h"

#define FAULTLOG_MAGIC  0x464C4F47u         // "FLOG"

// Not cleared at start-up, so it survives a watchdog restart
faultlog_t __uninitialized_ram(faultlog);

static volatile bool watching = false;

uint32_t faultlog_now(void) { return time_us_32(); }

// ---------------------------------------------------------------------------
// HardFault: note the stacked registers and fault status, then restart.
// Runs from RAM, in case the fault involved flash.
// ---------------------------------------------------------------------------

#define SCB_CFSR    (*(volatile uint32_t *)0xE000ED28u)
#define SCB_HFSR    (*(volatile uint32_t *)0xE000ED2Cu)
#define SCB_BFAR    (*(volatile uint32_t *)0xE000ED38u)

void __attribute__((used)) __not_in_flash_func(faultlog_hardfault_c)(uint32_t *frame) {
    // A program's own code at fault (core 0, not inside an interrupt, the
    // registers stacked properly): end just the program. The return from this
    // handler resumes at app_fault_resume(), which goes back to the loader
    // as the program's exit() would. A fault in shred OS itself, or a program
    // that ran off the end of its stack, still restarts the board.
    uint32_t pc = frame[6], cfsr = SCB_CFSR;
    bool stkof = cfsr & (1u << 20);                 // UFSR.STKOF: the stack limit was hit while stacking
    if (app_fault_armed && get_core_num() == 0 && (frame[7] & 0x1FFu) == 0 && !stkof &&
        pc >= app_fault_lo && pc < app_fault_hi) {
        app_fault_pc = pc;
        app_fault_lr = frame[5];
        app_fault_cfsr = cfsr;
        app_fault_armed = false;
        SCB_CFSR = cfsr;                            // (write 1s to clear)
        SCB_HFSR = SCB_HFSR;
        frame[6] = (uint32_t)(uintptr_t)app_fault_resume & ~1u;
        frame[7] = 0x01000000u;                     // Thumb, nothing else
        return;                                     // (to app_fault_resume, in thread mode)
    }
    if (faultlog.magic != FAULTLOG_MAGIC || faultlog.kind != FAULTLOG_WATCH ||
        (faultlog.what[0] == 'h' && faultlog.what[1] == 'a' && faultlog.what[2] == 'n' && faultlog.what[3] == 'g' && !faultlog.what[4])) {
        faultlog.what[0] = '\0';            // not inside a watched activity (the hang watch is always on)
        faultlog.stage = 0;
    }
    faultlog.magic = FAULTLOG_MAGIC;
    faultlog.kind  = FAULTLOG_CRASH;
    faultlog.lr    = frame[5];
    faultlog.pc    = frame[6];
    faultlog.xpsr  = frame[7];
    faultlog.cfsr  = SCB_CFSR;
    faultlog.hfsr  = SCB_HFSR;
    faultlog.bfar  = SCB_BFAR;
    faultlog.sp    = (uint32_t)(uintptr_t)frame;
    faultlog.core  = get_core_num();
    faultlog.prog[0] = '\0';
    if (app_fault_armed)
        for (int i = 0; i < (int)sizeof faultlog.prog - 1 && (faultlog.prog[i] = app_fault_name[i]) != '\0'; i++)
            faultlog.prog[i + 1] = '\0';

    // Restart everything but the oscillators, as watchdog_reboot() does
    hw_set_bits(&psm_hw->wdsel, PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS));
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;) { }
}

// The SDK's panic() (an assertion, or hardware it couldn't claim): note the
// message and who called it, then restart the same way. (-Wl,--wrap=panic)
void __attribute__((noreturn, used)) __wrap_panic(const char *fmt, ...) {
    uint32_t caller = (uint32_t)(uintptr_t)__builtin_return_address(0);
    memset(&faultlog, 0, sizeof faultlog);
    faultlog.magic = FAULTLOG_MAGIC;
    faultlog.kind  = FAULTLOG_PANIC;
    faultlog.lr    = caller;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(faultlog.msg, sizeof faultlog.msg, fmt, ap);
        va_end(ap);
    }
    hw_set_bits(&psm_hw->wdsel, PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS));
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;) { }
}

// Replaces the SDK's default handler (which just stops): pick the stack the
// fault happened on and pass its frame to faultlog_hardfault_c()
// The stack limit (MSPLIM) is taken away first: a fault from running off the
// end of a stack would otherwise fault again as soon as this handler pushed
// anything (a lockup, with nothing noted)
void __attribute__((naked)) __not_in_flash_func(isr_hardfault)(void) {
    __asm volatile(
        "movs r0, #0     \n"
        "msr msplim, r0  \n"
        "tst lr, #4      \n"
        "ite eq          \n"
        "mrseq r0, msp   \n"
        "mrsne r0, psp   \n"
        "ldr r1, =faultlog_hardfault_c \n"
        "bx r1           \n");
}

// ---------------------------------------------------------------------------
// Watch
// ---------------------------------------------------------------------------

void faultlog_watch_start(const char *what, uint32_t timeout_ms) {
    memset(&faultlog, 0, sizeof faultlog);
    strncpy(faultlog.what, what, sizeof faultlog.what - 1);
    faultlog.kind  = FAULTLOG_WATCH;
    faultlog.magic = FAULTLOG_MAGIC;
    faultlog.t_start = time_us_32();
    watching = true;
    watchdog_enable(timeout_ms, true);      // paused while a debugger halts the chip
}

void faultlog_watch_feed(void) {
    if (watching) watchdog_update();
}

static void hang_arm(void);

void faultlog_watch_stop(void) {
    if (!watching) return;
    watchdog_disable();
    watching = false;
    faultlog.magic = 0;
    hang_arm();                             // (the hang watch, if it's on, goes on)
}

// ---------------------------------------------------------------------------
// Restart if the board hangs
// ---------------------------------------------------------------------------

#define HANG_WDOG_MS    16000               // (about the RP2350 watchdog's longest)
#define HANG_WHAT       "hang"
static int hang_s;                          // the setting (0: off)
static bool hang_trial;                     // a settings trial: watched whatever the setting
static volatile uint32_t last_beat;
static repeating_timer_t hang_timer;
static bool hang_timer_on;

void faultlog_beat(void) { last_beat = time_us_32(); }

static int hang_limit_s(void) { return hang_s ? hang_s : hang_trial ? 60 : 0; }

static bool hang_tick(repeating_timer_t *t) {
    (void)t;
    int lim = hang_limit_s();
    if (!lim || watching) return true;
    if (time_us_32() - last_beat < (uint32_t)lim * 1000000u) watchdog_update();
    return true;
}

static void hang_arm(void) {
    if (watching) return;                   // ('video test' has the watchdog for now)
    if (hang_limit_s()) {
        memset(&faultlog, 0, sizeof faultlog);
        strncpy(faultlog.what, HANG_WHAT, sizeof faultlog.what - 1);
        faultlog.kind = FAULTLOG_WATCH;
        faultlog.magic = FAULTLOG_MAGIC;
        faultlog.t_start = time_us_32();
        last_beat = time_us_32();
        if (!hang_timer_on) hang_timer_on = add_repeating_timer_ms(1000, hang_tick, NULL, &hang_timer);
        watchdog_enable(HANG_WDOG_MS, true);
    } else {
        if (hang_timer_on) { cancel_repeating_timer(&hang_timer); hang_timer_on = false; }
        watchdog_disable();
        if (faultlog.magic == FAULTLOG_MAGIC && faultlog.kind == FAULTLOG_WATCH && !strcmp(faultlog.what, HANG_WHAT)) faultlog.magic = 0;
    }
}

void faultlog_hang_set(int seconds) { hang_s = seconds < 0 ? 0 : seconds; hang_arm(); }
int  faultlog_hang_seconds(void) { return hang_s; }
void faultlog_hang_trial(bool on) { hang_trial = on; hang_arm(); }

bool faultlog_watching(void) { return watching; }

// ---------------------------------------------------------------------------
// Boot report
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// \Reports\crash.log
// ---------------------------------------------------------------------------

#define CRASH_DIR   "/Reports"
#define CRASH_FILE  CRASH_DIR "/crash.log"
#define CRASH_MAX   (64 * 1024)                 // past this, it starts again (the old one: crash.old)
static char pending[640];                       // the boot report, until the card is there
static int  pending_len;

static void add(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (pending_len < (int)sizeof pending - 1) {
        int n = vsnprintf(pending + pending_len, sizeof pending - (size_t)pending_len, fmt, ap);
        if (n > 0) pending_len += n;
        if (pending_len > (int)sizeof pending - 1) pending_len = (int)sizeof pending - 1;
    }
    va_end(ap);
}

static void write_log(const char *text) {
    if (!fs_mounted()) return;
    f_mkdir(CRASH_DIR);
    FILINFO fi;
    if (f_stat(CRASH_FILE, &fi) == FR_OK && fi.fsize > CRASH_MAX) {
        f_unlink(CRASH_DIR "/crash.old");
        f_rename(CRASH_FILE, CRASH_DIR "/crash.old");
    }
    FIL f;
    if (f_open(&f, CRASH_FILE, FA_OPEN_APPEND | FA_WRITE) != FR_OK) return;
    char stamp[48] = "(clock not set)";
    rtc_datetime_t t;
    if (rtc_present() && !rtc_lost_power() && rtc_get(&t))
        snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d", t.year, t.month, t.day, t.hour, t.minute, t.second);
    UINT put;
    f_write(&f, stamp, (UINT)strlen(stamp), &put);
    f_write(&f, " ", 1, &put);
    for (const char *p = text; *p; p++) {           // plain text: no colors, CR LF
        if (*p == '\x1b') { while (*p && *p != 'm') p++; if (!*p) break; continue; }
        if (*p == '\n') f_write(&f, "\r", 1, &put);
        f_write(&f, p, 1, &put);
    }
    f_close(&f);
}

void faultlog_task(void) {
    if (!pending_len || !fs_mounted()) return;
    pending[pending_len] = '\0';
    write_log(pending);
    pending_len = 0;
}

void faultlog_note(const char *fmt, ...) {
    char text[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    write_log(text);
}

// Printed, and kept for the log
#define say(...) do { printf(__VA_ARGS__); add(__VA_ARGS__); } while (0)

void faultlog_report(void) {
    if (faultlog.magic != FAULTLOG_MAGIC) return;
    faultlog_t f = faultlog;
    faultlog.magic = 0;                     // report once
    f.what[sizeof f.what - 1] = '\0';
    f.prog[sizeof f.prog - 1] = '\0';

    if (f.kind == FAULTLOG_CRASH) {
        say(ANSI_BRED "Last restart: crash (HardFault) on core %lu at PC %08lX, LR %08lX" ANSI_RESET "\n",
            (unsigned long)f.core, (unsigned long)f.pc, (unsigned long)f.lr);
        if (f.cfsr & (1u << 20)) say("  Core %lu ran out of stack\n", (unsigned long)f.core);
        say("  CFSR %08lX, HFSR %08lX, BFAR %08lX, xPSR %08lX, SP %08lX\n",
            (unsigned long)f.cfsr, (unsigned long)f.hfsr,
            (unsigned long)f.bfar, (unsigned long)f.xpsr, (unsigned long)f.sp);
        if (f.prog[0]) say("  While %s was running\n", f.prog);
    } else if (f.kind == FAULTLOG_PANIC) {
        f.msg[sizeof f.msg - 1] = '\0';
        say(ANSI_BRED "Last restart: panic in the Pico SDK, called from %08lX" ANSI_RESET "\n", (unsigned long)f.lr);
        say("  \"%s\"\n", f.msg[0] ? f.msg : "(no message)");
        return;
    } else if (f.kind == FAULTLOG_WATCH && !strcmp(f.what, "hang")) {
        if (!watchdog_enable_caused_reboot()) return;   // (an ordinary restart while the hang watch was on)
        say(ANSI_BRED "Last restart: the board stopped responding, and the watchdog restarted it" ANSI_RESET "\n");
        say("  (Settings > Advanced: Restart if the board hangs)\n");
        return;
    } else if (f.kind == FAULTLOG_WATCH) {
        say(ANSI_BRED "Last restart: watchdog (the system stopped responding)" ANSI_RESET "\n");
    } else {
        return;
    }
    if (f.what[0]) {
        say("  During '%s', stage %lu\n", f.what, (unsigned long)f.stage);
        say("  Video interrupt: longest line %lu us, %lu late, %lu frames, line %lu\n",
               (unsigned long)f.isr_max, (unsigned long)f.isr_late,
               (unsigned long)f.frames, (unsigned long)f.line);
        // Last sign of life of each part, in ms after the test started
        // (the watchdog restarts the board about 3000 ms after the last feed)
        #define AGO(t) ((t) ? (long)((int32_t)((t) - f.t_start) / 1000) : -1L)
        say("  Last active (ms): test %ld, video irq %ld, builder %ld (%lu runs)\n",
               AGO(f.t_thread), AGO(f.t_isr), AGO(f.t_build), (unsigned long)f.n_build);
        say("  Audio lines taken %lu, built %lu; want %d, on %d, hdmi %d\n",
               (unsigned long)f.taken, (unsigned long)f.made,
               (int)(f.flags & 1), (int)((f.flags >> 1) & 1), (int)((f.flags >> 2) & 1));
        say("  Frames during the test: %lu; video irq saw ICSR %08lX,\n  active IRQs %08lX %08lX\n",
               (unsigned long)(f.frames - f.frames0), (unsigned long)f.icsr,
               (unsigned long)f.iabr0, (unsigned long)f.iabr1);
        say("  Video irq returned straight to the test %lu times\n", (unsigned long)f.base_seen);
        if (f.pkt_ns || f.smp_ns)
            say("  Audio cost: %.1f us per packet, %.2f us per sample\n",
                   f.pkt_ns / 1000.0f, f.smp_ns / 1000.0f);
    }
}
