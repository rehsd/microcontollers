#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/psram.h"
#include "hardware/clocks.h"
#include "hardware/sync.h"
#include "hardware/structs/qmi.h"
#include "hardware/structs/xip_ctrl.h"
#include "console.h"
#include "psramctl.h"

static int retune_result = PICO_ERROR_GENERIC;   // result of psramctl_init()

void psramctl_init(void) {
    if (!psram_is_available()) return;          // no chip answered at boot

    // Interrupts off: psram_reinitialize() briefly turns XIP off, so nothing may
    // run from flash meanwhile (core 1 is not started yet)
    uint32_t irq = save_and_disable_interrupts();
    retune_result = psram_configure_params(PSRAMCTL_MAX_HZ,
                                           PICO_DEFAULT_PSRAM_MAX_SELECT,
                                           PICO_DEFAULT_PSRAM_MIN_DESELECT);
    if (retune_result == PICO_OK) {
        retune_result = psram_reinitialize();
    }
    restore_interrupts(irq);
}

bool psramctl_ready(void) { return psram_is_available(); }

size_t psramctl_size(void) { return psram_is_available() ? psram_get_size() : 0; }

static uint32_t m1_divisor(void) {
    uint32_t d = (qmi_hw->m[1].timing & QMI_M1_TIMING_CLKDIV_BITS) >> QMI_M1_TIMING_CLKDIV_LSB;
    return d ? d : 256;                         // 0 means divide by 256
}

uint32_t psramctl_clock_hz(void) {
    return psram_is_available() ? clock_get_hz(clk_sys) / m1_divisor() : 0;
}

static void print_info(void) {
    printf("\n================= PSRAM =============================================\n");
    if (!psram_is_available()) {
        printf("Status      : " ANSI_YELLOW "not detected" ANSI_RESET
               " (no chip answered on GPIO47 at boot)\n\n");
        return;
    }
    uint32_t t = qmi_hw->m[1].timing;
    uint32_t rxdelay = (t & QMI_M1_TIMING_RXDELAY_BITS) >> QMI_M1_TIMING_RXDELAY_LSB;
    printf("Status      : " ANSI_BGREEN "ready" ANSI_RESET "%s\n",
           retune_result == PICO_OK ? "" : ANSI_YELLOW "  (timing not re-tuned for clk_sys)" ANSI_RESET);
    printf("Size        : %u KB (%u MB)\n",
           (unsigned)(psram_get_size() / 1024), (unsigned)(psram_get_size() / (1024 * 1024)));
    printf("Chip select : GPIO47 (QSPI CS1)\n");
    printf("Clock       : %.1f MHz (clk_sys %.1f MHz / %lu), RX delay %lu, limit %.0f MHz\n",
           psramctl_clock_hz() / 1e6f, clock_get_hz(clk_sys) / 1e6f,
           (unsigned long)m1_divisor(), (unsigned long)rxdelay, PSRAMCTL_MAX_HZ / 1e6f);
    printf("Writable    : %s\n", (xip_ctrl_hw->ctrl & XIP_CTRL_WRITABLE_M1_BITS) ? "yes" : "no");
    printf("Addresses   : %08lX (cached, 'psram')  %08lX (uncached, 'psram_nc')\n",
           (unsigned long)PSRAMCTL_CACHED_BASE, (unsigned long)PSRAMCTL_UNCACHED_BASE);
    printf("Test        : memtest psram [KB] [P]\n\n");
}

bool psramctl_handle(const char *line) {
    if (strcmp(line, "psram") == 0) {
        print_info();
        return true;
    }
    return false;
}
