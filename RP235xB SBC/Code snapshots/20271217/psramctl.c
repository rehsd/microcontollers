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
#include "settings.h"

static int retune_result = PICO_ERROR_GENERIC;   // result of psramctl_init()
static int speed_in_use = PSRAM_SPEED_FAST;

void psramctl_init(void) {
    if (!psram_is_available()) return;          // no chip answered at boot
    speed_in_use = settings_psram_speed_early();    // from the EEPROM (I2C0 set up just for this)
    uint32_t max_hz = speed_in_use == PSRAM_SPEED_RATED ? PSRAMCTL_RATED_MAX_HZ : PSRAMCTL_FAST_MAX_HZ;

    // Interrupts off: psram_reinitialize() briefly turns XIP off, so nothing may
    // run from flash meanwhile (core 1 is not started yet)
    uint32_t irq = save_and_disable_interrupts();
    retune_result = psram_configure_params(max_hz,
                                           PICO_DEFAULT_PSRAM_MAX_SELECT,
                                           PICO_DEFAULT_PSRAM_MIN_DESELECT);
    if (retune_result == PICO_OK) {
        retune_result = psram_reinitialize();
    }
    restore_interrupts(irq);
}

bool psramctl_ready(void) { return psram_is_available(); }
int  psramctl_speed_in_use(void) { return speed_in_use; }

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
    printf("Clock       : %.1f MHz (clk_sys %.1f / %lu), RX delay %lu; speed '%s'\n",
           psramctl_clock_hz() / 1e6f, clock_get_hz(clk_sys) / 1e6f,
           (unsigned long)m1_divisor(), (unsigned long)rxdelay,
           speed_in_use == PSRAM_SPEED_RATED ? "rated" : "fast");
    if (settings_psram_speed() != speed_in_use)
        printf("              '%s' is saved for the next restart\n",
               settings_psram_speed() == PSRAM_SPEED_RATED ? "rated" : "fast");
    printf("Writable    : %s\n", (xip_ctrl_hw->ctrl & XIP_CTRL_WRITABLE_M1_BITS) ? "yes" : "no");
    printf("Addresses   : %08lX (cached, 'psram')  %08lX (uncached, 'psram_nc')\n",
           (unsigned long)PSRAMCTL_CACHED_BASE, (unsigned long)PSRAMCTL_UNCACHED_BASE);
    printf("Test        : memtest psram [KB] [P]\n");
    printf("Speed       : psram speed fast|rated  (126 or 84 MHz, from the next restart)\n\n");
}

bool psramctl_handle(const char *line) {
    if (strcmp(line, "psram") == 0) {
        print_info();
        return true;
    }
    if (strncmp(line, "psram speed", 11) == 0 && (line[11] == '\0' || line[11] == ' ')) {
        const char *a = line + 11;
        while (*a == ' ') a++;
        int want = strcmp(a, "fast") == 0 ? PSRAM_SPEED_FAST : strcmp(a, "rated") == 0 ? PSRAM_SPEED_RATED : -1;
        if (want < 0) {
            printf("PSRAM speed: %s now (%.0f MHz)%s\n", speed_in_use == PSRAM_SPEED_RATED ? "rated" : "fast",
                   psramctl_clock_hz() / 1e6f,
                   settings_psram_speed() != speed_in_use ? "; the other is saved for the next restart" : "");
            printf("Usage: psram speed fast    126 MHz (the default; above the 109 MHz rating at 3.3 V)\n");
            printf("       psram speed rated   84 MHz (within the chip's rating)\n");
            return true;
        }
        if (!settings_set_psram_speed(want)) {
            printf(ANSI_RED "Not saved" ANSI_RESET ": the EEPROM didn't take it\n");
            return true;
        }
        printf("PSRAM speed '%s' saved: it is used from the next restart ('reboot').\n", a);
        return true;
    }
    return false;
}
