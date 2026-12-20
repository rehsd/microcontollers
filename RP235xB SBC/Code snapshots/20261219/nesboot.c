#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "pico/runtime_init.h"
#include "hardware/watchdog.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/scb.h"
#include "hardware/regs/addressmap.h"
#include "console.h"
#include "fs.h"
#include "ff.h"
#include "nesboot.h"

// The emulator's loader handshake (pico_shared/FrensHelpers.cpp in pico-infonesPlus)
#define LOADER_LAUNCH_SCRATCH   6
#define LOADER_RETURN_SCRATCH   7
#define LOADER_LAUNCH_MAGIC     0xB007ED01u     // loader -> emulator
#define LOADER_RETURN_MAGIC     0xB007BACEu     // emulator -> loader

#define RAM_START               0x20000000u
#define RAM_END                 0x20082000u     // end of SRAM incl. scratch X/Y

#define NES_ROM_DIR             "/NES"

extern char __flash_binary_end;                 // end of shred OS in flash (linker)

// The emulator's vector table: initial stack pointer and reset handler
static bool image_valid(void) {
    const uint32_t *v = (const uint32_t *)NES_IMAGE_BASE;
    uint32_t sp = v[0], pc = v[1] & ~1u;
    return sp > RAM_START && sp <= RAM_END && (sp & 3) == 0 &&
           pc >= NES_IMAGE_BASE && pc < NES_IMAGE_END;
}

bool nes_installed(void) {
    return image_valid();
}

// ---------------------------------------------------------------------------
// Early start-up hook (same approach as doomboot.c)
// ---------------------------------------------------------------------------

static void __attribute__((noreturn)) enter_image(uint32_t base) {
    const uint32_t *v = (const uint32_t *)base;
    m33_hw->syst_csr = 0;                           // SysTick off
    for (int i = 0; i < 2; i++) {
        m33_hw->nvic_icer[i] = 0xFFFFFFFFu;         // disable all IRQs
        m33_hw->nvic_icpr[i] = 0xFFFFFFFFu;         // and clear any pending
    }
    scb_hw->vtor = base;                            // the emulator's vector table
    __asm volatile (
        "msr msplim, %2\n"                          // no stack limit (crt0 expects the boot ROM's state)
        "msr psplim, %2\n"
        "msr msp, %0\n"                             // the emulator's initial stack
        "dsb\n"
        "isb\n"
        "bx %1\n"                                   // its reset handler: it starts from scratch
        : : "r"(v[0]), "r"(v[1]), "r"(0) : "memory");
    __builtin_unreachable();
}

// Runs right after .data/.bss are set up, before clocks or any other runtime
// init, so the chip is still in the state the boot ROM left it in
static void nesboot_check(void) {
    if (watchdog_hw->scratch[LOADER_LAUNCH_SCRATCH] != LOADER_LAUNCH_MAGIC) return;
    if (watchdog_hw->scratch[LOADER_RETURN_SCRATCH] == LOADER_RETURN_MAGIC || !image_valid()) {
        // "Return to boot loader" (or the image is gone): back to shred OS for good
        watchdog_hw->scratch[LOADER_LAUNCH_SCRATCH] = 0;
        watchdog_hw->scratch[LOADER_RETURN_SCRATCH] = 0;
        return;
    }
    // Started by 'nes', or the emulator restarted itself (e.g. to start a
    // game): the marker stays, so it keeps coming back here
    enter_image(NES_IMAGE_BASE);
}
PICO_RUNTIME_INIT_FUNC_HW(nesboot_check, "00011");     // after doomboot ("00010"), before the boot ROM reset ("00050")

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

// ROMs in \NES; -1 if there's no card or no folder
static int count_roms(void) {
    if (!fs_mounted()) return -1;
    DIR dir;
    FILINFO fi;
    if (f_opendir(&dir, NES_ROM_DIR) != FR_OK) return -1;
    int n = 0;
    while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        if (fi.fattrib & AM_DIR) continue;
        const char *dot = strrchr(fi.fname, '.');
        if (dot && strcasecmp(dot, ".nes") == 0) n++;
    }
    f_closedir(&dir);
    return n;
}

// What in the emulator's slot isn't erased (0xFF): its image, and anything it
// keeps there itself. Read only. In 4 KB sectors, through the uncached window
// so the scan doesn't push shred OS's own code out of the flash cache.
#define SCAN_SECTOR     4096u

static bool sector_used(uint32_t addr) {
    const volatile uint32_t *p = (const volatile uint32_t *)(addr - XIP_BASE + XIP_NOCACHE_NOALLOC_BASE);
    for (uint32_t i = 0; i < SCAN_SECTOR / 4; i++) if (p[i] != 0xFFFFFFFFu) return true;
    return false;
}

static void print_usage(void) {
    uint32_t runs_a[8], runs_b[8];
    int nruns = 0, extra = 0;
    uint32_t used = 0, last = 0, start = 0;
    bool in = false;
    for (uint32_t a = NES_IMAGE_BASE; a < NES_IMAGE_END; a += SCAN_SECTOR) {
        bool u = sector_used(a);
        if (u) { used += SCAN_SECTOR; last = a + SCAN_SECTOR; }
        if (u && !in) { start = a; in = true; }
        if (!u && in) {
            if (nruns < 8) { runs_a[nruns] = start; runs_b[nruns] = a; nruns++; } else extra++;
            in = false;
        }
    }
    if (in) { if (nruns < 8) { runs_a[nruns] = start; runs_b[nruns] = NES_IMAGE_END; nruns++; } else extra++; }
    if (!used) { printf("Slot use     : all erased\n"); return; }
    printf("Slot use     : %lu KB in use; the last used byte is below 0x%08lX\n",
           (unsigned long)(used / 1024), (unsigned long)last);
    for (int i = 0; i < nruns; i++)
        printf("               0x%08lX-0x%08lX  (%lu KB)\n", (unsigned long)runs_a[i],
               (unsigned long)(runs_b[i] - 1), (unsigned long)((runs_b[i] - runs_a[i]) / 1024));
    if (extra) printf("               ... and %d more stretch%s\n", extra, extra == 1 ? "" : "es");
}

static void print_info(void) {
    uint32_t os_end = (uint32_t)(uintptr_t)&__flash_binary_end;
    printf("shred OS     : 0x%08lX-0x%08lX (%lu KB of %lu KB)\n", (unsigned long)OS_BASE,
           (unsigned long)os_end, (unsigned long)((os_end - OS_BASE) / 1024), (unsigned long)(OS_MAX / 1024));
    printf("NES emulator : 0x%08lX-0x%08lX  %s\n", (unsigned long)NES_IMAGE_BASE,
           (unsigned long)(NES_IMAGE_END - 1),
           image_valid() ? ANSI_BGREEN "found" ANSI_RESET : ANSI_YELLOW "not installed" ANSI_RESET);
    int n = count_roms();
    if (!fs_mounted())
        printf("ROMs         : " ANSI_YELLOW "no SD card" ANSI_RESET "\n");
    else if (n < 0)
        printf("ROMs         : " ANSI_YELLOW "no \\NES folder" ANSI_RESET " (the emulator will list the card's root)\n");
    else
        printf("ROMs         : %d .nes file%s in \\NES\n", n, n == 1 ? "" : "s");
    print_usage();
}

static void print_install_help(void) {
    printf("To install: hold BOOTSEL, reset the board, and copy piconesPlus_shred.uf2\n");
    printf("to the RP2350 drive (or: picotool load piconesPlus_shred.uf2).\n");
    printf("shred OS is not touched.\n");
}

bool nesboot_handle(const char *line) {
    if (strncmp(line, "nes", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    const char *args = line + 3;
    while (*args == ' ') args++;

    if (strcmp(args, "info") == 0) {
        print_info();
        if (!nes_installed()) print_install_help();
        return true;
    }
    if (*args != '\0') {
        printf("Usage: nes        start the NES emulator (pick a game from \\NES on the SD card)\n");
        printf("       nes info   where it is in flash, whether it's installed, ROM count, how much of its slot is used\n");
        return true;
    }

    if ((uint32_t)(uintptr_t)&__flash_binary_end > OS_END) {
        printf(ANSI_RED "shred OS has grown past its slot and overlaps the game images." ANSI_RESET "\n");
        return true;
    }
    if (!nes_installed()) {
        printf(ANSI_YELLOW "The NES emulator isn't installed." ANSI_RESET "\n");
        print_info();
        print_install_help();
        return true;
    }
    if (count_roms() == 0)
        printf(ANSI_YELLOW "Note: \\NES has no .nes files yet." ANSI_RESET "\n");

    printf("Starting the NES emulator...\n(Settings > Return to boot loader comes back to shred OS)\n");
    stdio_flush();
    sleep_ms(200);                                  // let the USB serial console send that
    watchdog_hw->scratch[LOADER_RETURN_SCRATCH] = 0;
    watchdog_hw->scratch[LOADER_LAUNCH_SCRATCH] = LOADER_LAUNCH_MAGIC;
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
}
