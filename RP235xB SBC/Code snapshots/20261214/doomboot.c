#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/runtime_init.h"
#include "hardware/watchdog.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/scb.h"
#include "console.h"
#include "doomboot.h"

// Watchdog scratch[2]/[3] carry the "start Doom" marker across the restart.
// (scratch[1] is the 'reboot' marker; scratch[4]-[7] belong to the SDK/boot ROM.)
#define DOOM_MAGIC          0x444F4F4Du     // "DOOM"

#define RAM_START           0x20000000u
#define RAM_END             0x20082000u     // end of SRAM incl. scratch X/Y

extern char __flash_binary_end;             // end of shred OS in flash (linker)

// The Doom image's vector table: initial stack pointer and reset handler
static bool image_valid(void) {
    const uint32_t *v = (const uint32_t *)DOOM_IMAGE_BASE;
    uint32_t sp = v[0], pc = v[1] & ~1u;
    return sp > RAM_START && sp <= RAM_END && (sp & 3) == 0 &&
           pc >= DOOM_IMAGE_BASE && pc < DOOM_WAD_BASE;
}

// The WAD starts with "IWHX" (Doom's compressed WAD format)
static bool wad_valid(void) {
    return memcmp((const void *)DOOM_WAD_BASE, "IWHX", 4) == 0;
}

bool doom_installed(void) {
    return image_valid() && wad_valid();
}

// ---------------------------------------------------------------------------
// Early start-up hook
// ---------------------------------------------------------------------------

static void __attribute__((noreturn)) enter_image(uint32_t base) {
    const uint32_t *v = (const uint32_t *)base;
    // Nothing should be running yet, but make sure no interrupt arrives before
    // Doom has installed its own handlers
    m33_hw->syst_csr = 0;                           // SysTick off
    for (int i = 0; i < 2; i++) {
        m33_hw->nvic_icer[i] = 0xFFFFFFFFu;         // disable all IRQs
        m33_hw->nvic_icpr[i] = 0xFFFFFFFFu;         // and clear any pending
    }
    scb_hw->vtor = base;                            // Doom's vector table
    __asm volatile (
        "msr msplim, %2\n"                          // no stack limit (Doom's crt0 expects the boot ROM's state)
        "msr psplim, %2\n"
        "msr msp, %0\n"                             // Doom's initial stack
        "dsb\n"
        "isb\n"
        "bx %1\n"                                   // Doom's reset handler: it starts from scratch
        : : "r"(v[0]), "r"(v[1]), "r"(0) : "memory");
    __builtin_unreachable();
}

// Runs right after .data/.bss are set up, before clocks or any other runtime
// init, so the chip is still in the state the boot ROM left it in
static void doomboot_check(void) {
    if (watchdog_hw->scratch[2] != DOOM_MAGIC || watchdog_hw->scratch[3] != ~DOOM_MAGIC) return;
    watchdog_hw->scratch[2] = 0;                    // one-shot: the next restart is shred OS again
    watchdog_hw->scratch[3] = 0;
    if (image_valid()) enter_image(DOOM_IMAGE_BASE);
}
PICO_RUNTIME_INIT_FUNC_HW(doomboot_check, "00010");    // before PICO_RUNTIME_INIT_BOOTROM_RESET ("00050")

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_info(void) {
    uint32_t os_end = (uint32_t)(uintptr_t)&__flash_binary_end;
    printf("shred OS    : 0x10000000-0x%08lX (%lu KB of 2048 KB)\n",
           (unsigned long)os_end, (unsigned long)((os_end - 0x10000000u) / 1024));
    printf("Doom image  : 0x%08lX  %s\n", (unsigned long)DOOM_IMAGE_BASE,
           image_valid() ? ANSI_BGREEN "found" ANSI_RESET : ANSI_YELLOW "not installed" ANSI_RESET);
    printf("Doom WAD    : 0x%08lX  %s\n", (unsigned long)DOOM_WAD_BASE,
           wad_valid() ? ANSI_BGREEN "found" ANSI_RESET : ANSI_YELLOW "not installed" ANSI_RESET);
}

static void print_install_help(void) {
    printf("To install: hold BOOTSEL, reset the board, and copy doom_shred.uf2 to the\n");
    printf("RP2350 drive (or: picotool load doom_shred.uf2). shred OS is not touched.\n");
}

bool doomboot_handle(const char *line) {
    if (strncmp(line, "doom", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return false;
    const char *args = line + 4;
    while (*args == ' ') args++;

    if (strcmp(args, "info") == 0) {
        print_info();
        if (!doom_installed()) print_install_help();
        return true;
    }
    if (*args != '\0') {
        printf("Usage: doom        start Doom (quit Doom to come back)\n");
        printf("       doom info   where Doom lives in flash, and whether it's installed\n");
        return true;
    }

    if ((uint32_t)(uintptr_t)&__flash_binary_end > DOOM_IMAGE_BASE) {
        printf(ANSI_RED "shred OS has grown past 0x%08lX and overlaps Doom's space." ANSI_RESET "\n",
               (unsigned long)DOOM_IMAGE_BASE);
        return true;
    }
    if (!doom_installed()) {
        printf(ANSI_YELLOW "Doom isn't installed." ANSI_RESET "\n");
        print_info();
        print_install_help();
        return true;
    }

    printf("Starting Doom... (quit from Doom's menu to come back to shred OS)\n");
    stdio_flush();
    sleep_ms(200);                                  // let the USB serial console send that
    watchdog_hw->scratch[2] = DOOM_MAGIC;
    watchdog_hw->scratch[3] = ~DOOM_MAGIC;
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
}
