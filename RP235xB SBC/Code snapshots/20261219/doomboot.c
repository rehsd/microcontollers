#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "pico/runtime_init.h"
#include "hardware/watchdog.h"
#include "hardware/sync.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/scb.h"
#include "hardware/regs/addressmap.h"
#include "console.h"
#include "fs.h"
#include "ff.h"
#include "psramctl.h"
#include "doomboot.h"

// Watchdog scratch[2]/[3] carry the "start Doom" marker across the restart,
// and Doom's reason when it couldn't start (scratch[2] = DOOM_FAIL_MAGIC).
// (scratch[1] is the 'reboot' marker; scratch[4]-[7] belong to the SDK/boot ROM.)
#define DOOM_MAGIC          0x444F4F4Du     // "DOOM"
#define DOOM_FAIL_MAGIC     0x444F4F45u     // "DOOE" (shred-doom: shred_storage.h)

// shred OS's note to Doom of which WAD to load: the end of PSRAM, written
// through the uncached window so it's in the chip itself when the board
// restarts (shred-doom: shred_storage.h, shred_handoff_t)
#define HANDOFF_ADDR        (0x117FFF00u - XIP_BASE + XIP_NOCACHE_NOALLOC_BASE)
#define HANDOFF_MAGIC       0x57414421u     // "WAD!"
typedef struct {
    uint32_t magic;
    uint32_t check;                         // magic ^ the sum of path's bytes
    char     path[120];
} handoff_t;

#define WAD_DEFAULT         "/DOOM/DOOM1.WHX"
#define WAD_MAX             (7u * 1024 * 1024)
#define SAVES_DIR           "/DOOM/SAVES"
#define SAVE_SLOTS          8

#define RAM_START           0x20000000u
#define RAM_END             0x20082000u     // end of SRAM incl. scratch X/Y

extern char __flash_binary_end;             // end of shred OS in flash (linker)

// The Doom image's vector table: initial stack pointer and reset handler
static bool image_valid(void) {
    const uint32_t *v = (const uint32_t *)DOOM_IMAGE_BASE;
    uint32_t sp = v[0], pc = v[1] & ~1u;
    return sp > RAM_START && sp <= RAM_END && (sp & 3) == 0 &&
           pc >= DOOM_IMAGE_BASE && pc < DOOM_IMAGE_END;
}

bool doom_installed(void) {
    return image_valid();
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

static uint32_t fail_reason;                        // Doom's, from the last start (0: none)

// Runs right after .data/.bss are set up, before clocks or any other runtime
// init, so the chip is still in the state the boot ROM left it in
static void doomboot_check(void) {
    if (watchdog_hw->scratch[2] == DOOM_FAIL_MAGIC) {
        fail_reason = watchdog_hw->scratch[3] ? watchdog_hw->scratch[3] : 99;
        watchdog_hw->scratch[2] = 0;
        watchdog_hw->scratch[3] = 0;
        return;
    }
    if (watchdog_hw->scratch[2] != DOOM_MAGIC || watchdog_hw->scratch[3] != ~DOOM_MAGIC) return;
    watchdog_hw->scratch[2] = 0;                    // one-shot: the next restart is shred OS again
    watchdog_hw->scratch[3] = 0;
    if (image_valid()) enter_image(DOOM_IMAGE_BASE);
}
PICO_RUNTIME_INIT_FUNC_HW(doomboot_check, "00010");    // before PICO_RUNTIME_INIT_BOOTROM_RESET ("00050")

void doomboot_report(void) {
    if (!fail_reason) return;
    static const char *const why[] = {
        "", "the PSRAM didn't answer", "there's no SD card", "the SD card couldn't be read",
        "the WAD isn't on the SD card", "the WAD is empty or over 7 MB", "the WAD couldn't be read",
        "the file isn't a Doom WAD in the .WHX format",
    };
    printf(ANSI_YELLOW "Doom couldn't start: %s." ANSI_RESET "\n",
           fail_reason < sizeof why / sizeof why[0] ? why[fail_reason] : "(an unknown reason)");
    fail_reason = 0;
}

// ---------------------------------------------------------------------------
// Doom's old saved games (at the end of flash, growing down), as its old
// p_saveg.c kept them: from the top, a 4-byte high marker (0x53, slot, size),
// the game, a 4-byte low marker (0xB7, slot, size ^ 0x55AA)
// ---------------------------------------------------------------------------

typedef struct { const uint8_t *data; int size; } old_slot_t;

static int old_saves(old_slot_t *slots) {
    const uint8_t *index = (const uint8_t *)(FLASH_XIP_BASE + FLASH_TOTAL) - 4;
    const uint8_t *limit = (const uint8_t *)OLD_DOOM_SAVES_FLOOR;
    int n = 0;
    for (int i = 0; i < SAVE_SLOTS; i++) { slots[i].data = NULL; slots[i].size = 0; }
    for (int i = 0; i < SAVE_SLOTS; i++) {
        if (index[0] != 0x53 || index[1] < i || index[1] >= SAVE_SLOTS) break;
        int slot = index[1], size = index[2] + (index[3] << 8);
        const uint8_t *start = index - size - 4;
        if (start < limit || start[0] != 0xB7 || start[1] != slot ||
            start[2] != (uint8_t)(size ^ 0x55) || start[3] != (uint8_t)((size >> 8) ^ 0xAA)) break;
        slots[slot].data = start + 4;
        slots[slot].size = size;
        n++;
        i = slot;
        index = start - 4;
    }
    return n;
}

static void save_name(char *out, int slot) { sprintf(out, SAVES_DIR "/DOOMSAV%d.DSG", slot); }

// Is this slot's game on the card, the same bytes?
static bool on_card(const old_slot_t *s, int slot) {
    char p[40];
    save_name(p, slot);
    FIL f;
    if (f_open(&f, p, FA_READ) != FR_OK) return false;
    bool same = f_size(&f) == (FSIZE_t)s->size;
    uint8_t buf[256];
    for (int at = 0; same && at < s->size; ) {
        UINT want = (UINT)(s->size - at) < sizeof buf ? (UINT)(s->size - at) : sizeof buf, got = 0;
        same = f_read(&f, buf, want, &got) == FR_OK && got == want && !memcmp(buf, s->data + at, want);
        at += (int)want;
    }
    f_close(&f);
    return same;
}

bool doom_old_saves_pending(void) {
    old_slot_t s[SAVE_SLOTS];
    if (!old_saves(s)) return false;
    if (!fs_mounted()) return true;
    for (int i = 0; i < SAVE_SLOTS; i++) if (s[i].data && !on_card(&s[i], i)) return true;
    return false;
}

static void export_saves(void) {
    old_slot_t s[SAVE_SLOTS];
    int n = old_saves(s);
    if (!n) { printf("There are no old saved games in flash.\n"); return; }
    if (!fs_mounted()) { printf(ANSI_YELLOW "There's no SD card." ANSI_RESET "\n"); return; }
    f_mkdir("/DOOM");
    FRESULT r = f_mkdir(SAVES_DIR);
    if (r != FR_OK && r != FR_EXIST) { printf(ANSI_RED "Can't make %s (error %d)." ANSI_RESET "\n", SAVES_DIR, (int)r); return; }
    int done = 0, kept = 0;
    for (int i = 0; i < SAVE_SLOTS; i++) {
        if (!s[i].data) continue;
        char p[40], desc[25];
        save_name(p, i);
        snprintf(desc, sizeof desc, "%.24s", (const char *)s[i].data);     // (a saved game starts with its description)
        if (on_card(&s[i], i)) { printf("Slot %d  %-24s  already on the card\n", i, desc); done++; continue; }
        FILINFO fi;
        if (f_stat(p, &fi) == FR_OK) {              // a different game is in that slot on the card: keep both
            printf(ANSI_YELLOW "Slot %d  %-24s  the card has another game in slot %d: not copied" ANSI_RESET "\n", i, desc, i);
            kept++;
            continue;
        }
        FIL f;
        UINT put = 0;
        bool ok = f_open(&f, p, FA_WRITE | FA_CREATE_NEW) == FR_OK;
        if (ok) { ok = f_write(&f, s[i].data, (UINT)s[i].size, &put) == FR_OK && put == (UINT)s[i].size; ok = f_close(&f) == FR_OK && ok; }
        if (ok && on_card(&s[i], i)) { printf("Slot %d  %-24s  copied to %s\n", i, desc, p); done++; }
        else { f_unlink(p); printf(ANSI_RED "Slot %d  couldn't be written." ANSI_RESET "\n", i); kept++; }
    }
    printf("%d of %d saved game%s on the card.%s\n", done, n, n == 1 ? "" : "s",
           kept ? " Move the card's own games out of the way and run 'doom export' again for the rest." : "");
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

// The WAD's whole name on the SD card ("/DOOM/X.WHX"); false if it's somewhere Doom can't reach
static bool wad_name(const char *arg, char *out, size_t size) {
    char tmp[200];
    snprintf(tmp, sizeof tmp, "%s", arg && *arg ? arg : WAD_DEFAULT);
    for (char *p = tmp; *p; p++) if (*p == '\\') *p = '/';
    if (!strncasecmp(tmp, "/thumb", 6)) return false;       // Doom reads the SD card only
    if (tmp[0] == '/') { snprintf(out, size, "%s", tmp); return strlen(tmp) < size; }
    char cwd[160];
    if (f_getcwd(cwd, sizeof cwd) != FR_OK || !strncasecmp(cwd, "/thumb", 6)) return false;
    size_t n = strlen(cwd);
    int w = snprintf(out, size, "%s%s%s", cwd, n && cwd[n - 1] == '/' ? "" : "/", tmp);
    return w > 0 && (size_t)w < size;
}

// 0 if the file looks like a WAD Doom can use, else what's wrong
static const char *wad_check(const char *path, FSIZE_t *size) {
    FIL f;
    if (!fs_mounted()) return "there's no SD card";
    if (f_open(&f, path, FA_READ) != FR_OK) return "it isn't on the SD card";
    *size = f_size(&f);
    uint8_t magic[4] = {0};
    UINT got = 0;
    f_read(&f, magic, 4, &got);
    f_close(&f);
    if (*size < 16 || *size > WAD_MAX) return "it's empty or over 7 MB";
    if (got != 4 || memcmp(magic, "IWHX", 4)) return "it isn't a Doom WAD in the .WHX format (convert a .WAD with shred-doom's tools)";
    return NULL;
}

static int count_saves(void) {
    int n = 0;
    for (int i = 0; i < SAVE_SLOTS; i++) {
        char p[40];
        FILINFO fi;
        save_name(p, i);
        if (f_stat(p, &fi) == FR_OK) n++;
    }
    return n;
}

static void print_info(void) {
    uint32_t os_end = (uint32_t)(uintptr_t)&__flash_binary_end;
    printf("shred OS    : 0x%08lX-0x%08lX (%lu KB of %lu KB)\n", (unsigned long)OS_BASE,
           (unsigned long)os_end, (unsigned long)((os_end - OS_BASE) / 1024), (unsigned long)(OS_MAX / 1024));
    printf("Doom image  : 0x%08lX  %s\n", (unsigned long)DOOM_IMAGE_BASE,
           image_valid() ? ANSI_BGREEN "found" ANSI_RESET : ANSI_YELLOW "not installed" ANSI_RESET);
    FSIZE_t size = 0;
    const char *bad = wad_check(WAD_DEFAULT, &size);
    if (bad) printf("Doom WAD    : \\DOOM\\DOOM1.WHX  " ANSI_YELLOW "%s" ANSI_RESET "\n", bad);
    else printf("Doom WAD    : \\DOOM\\DOOM1.WHX  " ANSI_BGREEN "found" ANSI_RESET " (%lu KB)\n", (unsigned long)(size / 1024));
    if (fs_mounted()) printf("Saved games : %d in \\DOOM\\SAVES\n", count_saves());
    old_slot_t s[SAVE_SLOTS];
    int old = old_saves(s);
    if (old) printf("Old saves   : %d in flash%s\n", old,
                    doom_old_saves_pending() ? ANSI_YELLOW " not on the card yet: 'doom export' copies them" ANSI_RESET : ", all on the card too");
}

static void print_install_help(void) {
    printf("To install: hold BOOTSEL, reset the board, and copy doom_shred.uf2 to the\n");
    printf("RP2350 drive (or: picotool load doom_shred.uf2). shred OS is not touched.\n");
    printf("Then copy doom1.whx to \\DOOM\\DOOM1.WHX on the SD card.\n");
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
    if (strcmp(args, "export") == 0) { export_saves(); return true; }
    if (strcmp(args, "/?") == 0 || strcmp(args, "help") == 0) {
        printf("Usage: doom            start Doom with \\DOOM\\DOOM1.WHX (quit Doom to come back)\n");
        printf("       doom FILE.WHX   start Doom with another WAD on the SD card\n");
        printf("       doom info       where Doom is, its WAD, its saved games\n");
        printf("       doom export     copy saved games from flash (before 0.22) to \\DOOM\\SAVES\n");
        return true;
    }

    if ((uint32_t)(uintptr_t)&__flash_binary_end > DOOM_IMAGE_BASE) {
        printf(ANSI_RED "shred OS has grown past 0x%08lX and overlaps Doom's space." ANSI_RESET "\n",
               (unsigned long)DOOM_IMAGE_BASE);
        return true;
    }
    if (!doom_installed()) {
        printf(ANSI_YELLOW "Doom isn't installed." ANSI_RESET "\n");
        print_install_help();
        return true;
    }
    if (!psramctl_ready()) { printf(ANSI_YELLOW "Doom needs the PSRAM, and it wasn't found." ANSI_RESET "\n"); return true; }
    char path[120];
    if (!wad_name(args, path, sizeof path)) {
        printf(ANSI_YELLOW "The WAD has to be on the SD card (Doom can't read thumb drives)." ANSI_RESET "\n");
        return true;
    }
    FSIZE_t size = 0;
    const char *bad = wad_check(path, &size);
    if (bad) { printf(ANSI_YELLOW "%s: %s." ANSI_RESET "\n", path, bad); return true; }
    if (doom_old_saves_pending())
        printf(ANSI_YELLOW "Note: saved games from before are still in flash; 'doom export' copies them to the card." ANSI_RESET "\n");

    printf("Starting Doom with %s... (quit from Doom's menu to come back to shred OS)\n", path);
    stdio_flush();
    sleep_ms(200);                                  // let the USB serial console send that

    // which WAD, for Doom (it reads the note once, at start-up). Written at
    // the last moment, with nothing else running: that end of PSRAM may hold
    // shred OS's own things until the restart
    uint32_t irq = save_and_disable_interrupts();
    (void)irq;
    volatile handoff_t *h = (volatile handoff_t *)HANDOFF_ADDR;
    uint32_t sum = 0;
    for (size_t i = 0; i < sizeof h->path; i++) {
        char c = i < strlen(path) ? path[i] : '\0';
        h->path[i] = c;
        sum += (uint8_t)c;
    }
    h->check = HANDOFF_MAGIC ^ sum;
    h->magic = HANDOFF_MAGIC;
    watchdog_hw->scratch[2] = DOOM_MAGIC;
    watchdog_hw->scratch[3] = ~DOOM_MAGIC;
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
}
