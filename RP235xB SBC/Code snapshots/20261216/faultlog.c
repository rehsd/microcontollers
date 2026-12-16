#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/structs/psm.h"
#include "console.h"
#include "faultlog.h"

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
    if (faultlog.magic != FAULTLOG_MAGIC || faultlog.kind != FAULTLOG_WATCH) {
        faultlog.what[0] = '\0';            // not inside a watched activity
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
void __attribute__((naked)) __not_in_flash_func(isr_hardfault)(void) {
    __asm volatile(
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

void faultlog_watch_stop(void) {
    if (!watching) return;
    watchdog_disable();
    watching = false;
    faultlog.magic = 0;
}

bool faultlog_watching(void) { return watching; }

// ---------------------------------------------------------------------------
// Boot report
// ---------------------------------------------------------------------------

void faultlog_report(void) {
    if (faultlog.magic != FAULTLOG_MAGIC) return;
    faultlog_t f = faultlog;
    faultlog.magic = 0;                     // report once
    f.what[sizeof f.what - 1] = '\0';

    if (f.kind == FAULTLOG_CRASH) {
        printf(ANSI_BRED "Last restart: crash (HardFault) at PC %08lX, LR %08lX" ANSI_RESET "\n",
               (unsigned long)f.pc, (unsigned long)f.lr);
        printf("  CFSR %08lX, HFSR %08lX, BFAR %08lX, xPSR %08lX\n",
               (unsigned long)f.cfsr, (unsigned long)f.hfsr,
               (unsigned long)f.bfar, (unsigned long)f.xpsr);
    } else if (f.kind == FAULTLOG_PANIC) {
        f.msg[sizeof f.msg - 1] = '\0';
        printf(ANSI_BRED "Last restart: panic in the Pico SDK, called from %08lX" ANSI_RESET "\n", (unsigned long)f.lr);
        printf("  \"%s\"\n", f.msg[0] ? f.msg : "(no message)");
        return;
    } else if (f.kind == FAULTLOG_WATCH) {
        printf(ANSI_BRED "Last restart: watchdog (the system stopped responding)" ANSI_RESET "\n");
    } else {
        return;
    }
    if (f.what[0]) {
        printf("  During '%s', stage %lu\n", f.what, (unsigned long)f.stage);
        printf("  Video interrupt: longest line %lu us, %lu late, %lu frames, line %lu\n",
               (unsigned long)f.isr_max, (unsigned long)f.isr_late,
               (unsigned long)f.frames, (unsigned long)f.line);
        // Last sign of life of each part, in ms after the test started
        // (the watchdog restarts the board about 3000 ms after the last feed)
        #define AGO(t) ((t) ? (long)((int32_t)((t) - f.t_start) / 1000) : -1L)
        printf("  Last active (ms): test %ld, video irq %ld, builder %ld (%lu runs)\n",
               AGO(f.t_thread), AGO(f.t_isr), AGO(f.t_build), (unsigned long)f.n_build);
        printf("  Audio lines taken %lu, built %lu; want %d, on %d, hdmi %d\n",
               (unsigned long)f.taken, (unsigned long)f.made,
               (int)(f.flags & 1), (int)((f.flags >> 1) & 1), (int)((f.flags >> 2) & 1));
        printf("  Frames during the test: %lu; video irq saw ICSR %08lX,\n  active IRQs %08lX %08lX\n",
               (unsigned long)(f.frames - f.frames0), (unsigned long)f.icsr,
               (unsigned long)f.iabr0, (unsigned long)f.iabr1);
        printf("  Video irq returned straight to the test %lu times\n", (unsigned long)f.base_seen);
        if (f.pkt_ns || f.smp_ns)
            printf("  Audio cost: %.1f us per packet, %.2f us per sample\n",
                   f.pkt_ns / 1000.0f, f.smp_ns / 1000.0f);
    }
}
