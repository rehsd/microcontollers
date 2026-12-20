// Tests of the bootloader (../boot.c) and the firmware update (../../fwupdate.c)
// on a PC: a pretend 16 MB flash at 0x10000000 and 8 MB PSRAM at 0x11000000
// (and its uncached window at 0x15000000), the board's restarts, and power
// cuts at every single flash operation of an update.
//
//   sh build.sh && ./fwtest
//
// Linux only (it maps memory at those fixed addresses).

#define _GNU_SOURCE
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include "hoststub.h"
#include "fwrec.h"
#include "fwupdate.h"
#include "ff.h"

#undef printf

host_wd_t host_wd;
host_m33_t host_m33;
host_scb_t host_scb;
int host_quiet = 1;
const char *build_ident = NULL;                 // set per pretend image (fwupdate.c reads it as an array)

void boot_host_early(void);
int boot_main(void);
void fwu_host_reset(void);

static uint8_t *flash = (uint8_t *)0x10000000, *psram = (uint8_t *)0x11000000;

// ---- the board ----------------------------------------------------------------

enum { J_REBOOT = 1, J_OS, J_BOOTSEL, J_CUT };
static jmp_buf board;
static long ops, cut_at = -1;                   // flash operations so far; the one the power goes at
static uint32_t os_sp, os_pc;

// Flash operations on the records, shred OS's first sector or rollback's header:
// a sweep tries the power going at each of these (and every few in between)
static long special[4096];
static int nspecial;
static bool noting;

static void note(uint32_t off) {
    uint32_t a = FLASH_XIP_BASE + off;
    bool sp = (a >= REC_A && a < REC_B + FLASH_SECTOR) || (a >= OS_BASE && a < OS_BASE + FLASH_SECTOR) ||
              (a >= ROLLBACK_BASE && a < ROLLBACK_IMAGE) || (a >= STAGING_IMAGE && a < STAGING_IMAGE + FLASH_SECTOR) ||
              (a >= ROLLBACK_IMAGE && a < ROLLBACK_IMAGE + FLASH_SECTOR);
    if (noting && sp && nspecial < 4096) special[nspecial++] = ops + 1;
}

static void maybe_cut(void) {
    if (++ops == cut_at) longjmp(board, J_CUT);
}

static long erases;                                 // sector erases so far (the check-in should make none)
void flash_range_erase(uint32_t off, size_t n) {
    erases++;
    if (off % FLASH_SECTOR || n % FLASH_SECTOR || off + n > FLASH_TOTAL) { printf("bad erase %x %zx\n", off, n); exit(1); }
    for (size_t s = 0; s < n; s += FLASH_SECTOR) {
        note(off + (uint32_t)s);
        if (ops + 1 == cut_at) memset(flash + off + s, 0xFF, FLASH_SECTOR / 2);   // a sector half erased
        maybe_cut();
        memset(flash + off + s, 0xFF, FLASH_SECTOR);
    }
}

void flash_range_program(uint32_t off, const uint8_t *d, size_t n) {
    if (off % 256 || n % 256 || off + n > FLASH_TOTAL) { printf("bad program %x %zx\n", off, n); exit(1); }
    for (size_t p = 0; p < n; p += 256) {
        note(off + (uint32_t)p);
        if (ops + 1 == cut_at) for (int i = 0; i < 128; i++) flash[off + p + i] &= d[p + i];   // a page half written
        maybe_cut();
        for (int i = 0; i < 256; i++) flash[off + p + i] &= d[p + i];      // (flash only clears bits)
    }
}

void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t ms) { (void)pc; (void)sp; (void)ms; longjmp(board, J_REBOOT); }
void rom_reset_usb_boot_extra(int pin, uint32_t mask, bool low) { (void)pin; (void)mask; (void)low; longjmp(board, J_BOOTSEL); }
void boot_host_enter(uint32_t sp, uint32_t pc) { os_sp = sp; os_pc = pc; longjmp(board, J_OS); }
bool psram_is_available(void) { return true; }
int flash_safe_execute(void (*f)(void *), void *p, uint32_t ms) { (void)ms; f(p); return PICO_OK; }
static uint64_t now_us;
uint64_t time_us_64(void) { return now_us; }
static uint32_t pool_next;
void *ppool_alloc(uint32_t bytes, int owner) {
    (void)owner;
    if (pool_next + bytes > 0x700000) return NULL;
    void *p = psram + 0x100000 + pool_next;     // (somewhere in the middle, as shred OS's pool would)
    pool_next += (bytes + 4095) & ~4095u;
    return p;
}
bool host_old_saves;
bool doom_old_saves_pending(void) { return host_old_saves; }

FRESULT f_open(FIL *f, const char *path, int mode) {
    (void)mode;
    f->fp = fopen(path, "rb");
    if (!f->fp) return FR_NO_FILE;
    fseek(f->fp, 0, SEEK_END);
    f->size = (FSIZE_t)ftell(f->fp);
    fseek(f->fp, 0, SEEK_SET);
    return FR_OK;
}
FRESULT f_read(FIL *f, void *b, UINT n, UINT *got) { *got = (UINT)fread(b, 1, n, f->fp); return FR_OK; }
FRESULT f_close(FIL *f) { fclose(f->fp); return FR_OK; }

// Power on (or a restart): until shred OS is running (J_OS) or the chip is in
// BOOTSEL. 'power' = a real power cut came first (scratch and PSRAM lost).
static int run_board(bool power) {
    for (int guard = 0; guard < 50; guard++) {
        if (power) {
            memset((void *)host_wd.scratch, 0, sizeof host_wd.scratch);
            memset(psram, 0x5A, 0x800000);      // (PSRAM forgets everything)
            power = false;
        }
        int j = setjmp(board);
        if (j == J_OS) return J_OS;
        if (j == J_BOOTSEL) return J_BOOTSEL;
        if (j == J_CUT) { cut_at = -1; power = true; continue; }
        if (j == J_REBOOT) continue;
        boot_host_early();
        boot_main();
        printf("boot_main returned\n");
        exit(1);
    }
    printf("the board kept restarting\n");
    exit(1);
}

// ---- pretend shred OS images ---------------------------------------------------------

typedef struct { uint8_t *bytes; uint32_t size; char ident[80]; } image_t;

static image_t make_image(const char *ver, uint32_t size, uint32_t seed, bool good_vectors) {
    image_t im;
    im.size = size;
    im.bytes = malloc(size);
    uint32_t x = seed;
    for (uint32_t i = 0; i < size; i++) { x = x * 1103515245u + 12345u; im.bytes[i] = (uint8_t)(x >> 16); }
    uint32_t v[2] = { 0x20082000u, good_vectors ? OS_BASE + 0x1C1u : 0x12345679u };
    memcpy(im.bytes, v, 8);
    snprintf(im.ident, sizeof im.ident, "SHREDOS-IDENT:%s built test", ver);
    memcpy(im.bytes + size / 2, im.ident, strlen(im.ident) + 1);
    return im;
}

static uint8_t bootloader_bytes[0x8000];

// A .uf2 as the build makes it: the bootloader's blocks, then shred OS's
static void write_uf2(const char *path, const image_t *im, bool with_boot, int drop_block, uint32_t stray_addr) {
    FILE *f = fopen(path, "wb");
    uint32_t nboot = with_boot ? sizeof bootloader_bytes / 256 : 0, nos = (im->size + 255) / 256, total = nboot + nos + (stray_addr ? 1 : 0);
    uint32_t no = 0;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t addr = i < nboot ? BOOTLOADER_BASE + i * 256 : i < nboot + nos ? OS_BASE + (i - nboot) * 256 : stray_addr;
        uint8_t b[512] = {0};
        uint32_t h[8] = { 0x0A324655u, 0x9E5D5157u, 0x2000, addr, 256, no++, total, 0xE48BFF59u };
        memcpy(b, h, 32);
        if (i < nboot) memcpy(b + 32, bootloader_bytes + i * 256, 256);
        else if (i < nboot + nos) {
            uint32_t off = (i - nboot) * 256, k = im->size - off < 256 ? im->size - off : 256;
            memset(b + 32, 0xFF, 256);
            memcpy(b + 32, im->bytes + off, k);
        }
        uint32_t e = 0x0AB16F30u;
        memcpy(b + 508, &e, 4);
        if ((int)i != drop_block) fwrite(b, 1, 512, f);
    }
    fclose(f);
}

static bool os_is(const image_t *im) { return !memcmp((const void *)OS_BASE, im->bytes, im->size); }

static void fresh_board(const image_t *os, bool doom_saves) {
    memset(flash, 0xFF, FLASH_TOTAL);
    memcpy(flash, bootloader_bytes, sizeof bootloader_bytes);
    memcpy(flash + (OS_BASE - FLASH_XIP_BASE), os->bytes, os->size);
    if (doom_saves) memset(flash + 0xFFF000, 0x42, 0x1000);     // (old Doom saves at the very end)
    memset(flash + 0x200000, 0x37, 0x40000);       // (the old Doom image, now inside shred OS's slot)
    memset((void *)host_wd.scratch, 0, sizeof host_wd.scratch);
    ops = 0;
    cut_at = -1;
}

// The running shred OS: which one, and set fwupdate.c up as it would be after a start
uint32_t host_os_size;                              // what the running one says its size is (fwupdate.c)

static void os_started(const image_t *a, const image_t *b) {
    fwu_host_reset();
    pool_next = 0;
    now_us = 0;
    build_ident = os_is(a) ? a->ident : os_is(b) ? b->ident : "SHREDOS-IDENT:?";
    host_os_size = os_is(a) ? a->size : os_is(b) ? b->size : 0;
}

// shred OS runs long enough to check in (J_CUT if the power went meanwhile)
static int os_runs_well(void) {
    int j = setjmp(board);
    if (j) return j;
    now_us = 31000000;
    fwu_poll();
    return 0;
}

// Which cuts to try: every one near a special operation, and every STEP-th
// in between (FWTEST_STEP=1 tries them all; it takes a while)
static long step = 23;
static bool wanted(long c, long total) {
    if (c <= 8 || c > total - 8 || c % step == 0) return true;
    for (int i = 0; i < nspecial; i++) if (c >= special[i] - 3 && c <= special[i] + 3) return true;
    return false;
}

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static int state(void) { const fw_record_t *r = fw_record_current(); return r ? (int)r->state : -1; }

// From A running: check B's file and install it. Returns how the board ended up.
static int update_to(const char *uf2, const image_t *a, const image_t *b) {
    char err[240];
    fw_info_t i;
    os_started(a, b);
    if (!fwu_load_file(uf2, &i, err, sizeof err)) { printf("load: %s\n", err); return -1; }
    int j = setjmp(board);
    if (j == 0) { fwu_install(FWSRC_CONSOLE, false, err, sizeof err); printf("install: %s\n", err); return -1; }
    if (j != J_REBOOT) return -1;
    return run_board(false);
}

int main(int argc, char **argv) {
    int fd = memfd_create("psram", 0);
    if (ftruncate(fd, 0x800000) != 0) return 1;
    if (mmap(flash, FLASH_TOTAL, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != flash ||
        mmap(psram, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != psram ||
        mmap((void *)0x15000000, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != (void *)0x15000000) {
        printf("can't map the pretend memory\n");
        return 1;
    }
    if (argc > 1) {                              // ./fwtest FILE.uf2: check a real build's file
        memset(flash, 0xFF, FLASH_TOTAL);
        if (argc > 2) { FILE *bf = fopen(argv[2], "rb"); if (bf) { size_t got = fread(flash, 1, 0x10000, bf); (void)got; fclose(bf); } }
        build_ident = "SHREDOS-IDENT:test";
        char err[240];
        fw_info_t i;
        if (!fwu_load_file(argv[1], &i, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        printf("shred OS %s: %lu bytes, CRC %08lX, %lu blocks, bootloader %s\n", i.label, (unsigned long)i.size,
               (unsigned long)i.crc, (unsigned long)i.blocks, !i.has_bootloader ? "not in it" : i.bootloader_same ? "the same" : "different");
        return 0;
    }
    for (size_t i = 0; i < sizeof bootloader_bytes; i++) bootloader_bytes[i] = (uint8_t)(i * 7 + 3);
    if (getenv("FWTEST_STEP")) step = atol(getenv("FWTEST_STEP"));
    setvbuf(stdout, NULL, _IONBF, 0);
    image_t A = make_image("vA", 1400 * 1024 + 123, 1, true);
    image_t B = make_image("vB", 1500 * 1024 + 77, 2, true);
    image_t Bbad = make_image("vBad", 1300 * 1024, 3, true);
    image_t Big = make_image("vBig", OS_MAX + 4096, 4, true);
    write_uf2("/tmp/fw_B.uf2", &B, true, -1, 0);
    write_uf2("/tmp/fw_Bbad.uf2", &Bbad, true, -1, 0);

    // 1. An ordinary start: straight into shred OS
    fresh_board(&A, false);
    CHECK(run_board(true) == J_OS && os_is(&A), "an ordinary start");
    CHECK(ops == 0, "an ordinary start wrote flash (%ld)", ops);

    // 2. A whole update, no trouble: B in, checked in; A in rollback
    fresh_board(&A, false);
    CHECK(update_to("/tmp/fw_B.uf2", &A, &B) == J_OS && os_is(&B), "update to B");
    CHECK(state() == REC_TRIAL, "after the update: TRIAL (%d)", state());
    os_started(&A, &B);
    long e0 = erases;
    os_runs_well();
    CHECK(state() == REC_CONFIRMED, "B checked in (%d)", state());
    CHECK(erases == e0, "the check-in only programmed a page (%ld erases)", erases - e0);
    char rb[64];
    CHECK(fwu_rollback_label(rb, sizeof rb) && strstr(rb, "vA"), "rollback holds A (%s)", rb);
    CHECK(((const fw_rollback_t *)ROLLBACK_BASE)->size == ((A.size + 3) & ~3u), "the rollback copy is A's size (%lu)",
          (unsigned long)((const fw_rollback_t *)ROLLBACK_BASE)->size);
    long before = ops;
    CHECK(run_board(true) == J_OS && os_is(&B) && ops == before, "B starts straight away afterwards");

    // 3. A bad new version (never checks in): after 3 starts A comes back
    fresh_board(&A, false);
    write_uf2("/tmp/fw_Bbad.uf2", &Bbad, true, -1, 0);
    CHECK(update_to("/tmp/fw_Bbad.uf2", &A, &Bbad) == J_OS && os_is(&Bbad), "Bbad goes in");
    int k;
    for (k = 0; k < 6 && os_is(&Bbad); k++) CHECK(run_board(true) == J_OS, "restart %d", k);   // (it crashes: the board restarts)
    CHECK(os_is(&A) && state() == REC_RESTORED, "A back after Bbad failed (starts %d, state %d)", k, state());

    // 4. 'update rollback' after a good update
    fresh_board(&A, false);
    update_to("/tmp/fw_B.uf2", &A, &B);
    os_started(&A, &B); os_runs_well();
    {
        char err[200];
        int j = setjmp(board);
        if (j == 0) { fwu_rollback(false, err, sizeof err); CHECK(0, "rollback: %s", err); }
        CHECK(run_board(false) == J_OS && os_is(&A) && state() == REC_RESTORED, "rollback to A");
    }

    // 5. Files that must be refused (nothing written)
    struct { const char *name; const image_t *im; bool boot; int drop; uint32_t stray; const char *what; } bad[] = {
        { "/tmp/fw_x1.uf2", &B, true, 100, 0, "a block missing" },
        { "/tmp/fw_x2.uf2", &B, true, -1, 0x10300000, "a block for Doom's space" },
        { "/tmp/fw_x3.uf2", &Big, true, -1, 0, "too big for the slot" },
    };
    for (size_t t = 0; t < sizeof bad / sizeof bad[0]; t++) {
        write_uf2(bad[t].name, bad[t].im, bad[t].boot, bad[t].drop, bad[t].stray);
        fresh_board(&A, false);
        os_started(&A, &B);
        char err[240];
        fw_info_t i;
        bool ok = fwu_load_file(bad[t].name, &i, err, sizeof err);
        CHECK(!ok, "refused: %s", bad[t].what);
        if (!ok) printf("  ok, refused (%s): %s\n", bad[t].what, err);
        CHECK(ops == 0, "nothing written for %s", bad[t].what);
    }
    {   // an old build linked at 0x10000000 (from before the bootloader)
        image_t Old = make_image("vOld", 900 * 1024, 5, true);
        FILE *f = fopen("/tmp/fw_x4.uf2", "wb");
        for (uint32_t i = 0; i < Old.size / 256; i++) {
            uint8_t b[512] = {0};
            uint32_t h[8] = { 0x0A324655u, 0x9E5D5157u, 0x2000, 0x10000000u + i * 256, 256, i, Old.size / 256, 0xE48BFF59u };
            memcpy(b, h, 32); memcpy(b + 32, Old.bytes + i * 256, 256);
            uint32_t e = 0x0AB16F30u; memcpy(b + 508, &e, 4);
            fwrite(b, 1, 512, f);
        }
        fclose(f);
        os_started(&A, &B);
        char err[240];
        fw_info_t i;
        bool ok = fwu_load_file("/tmp/fw_x4.uf2", &i, err, sizeof err);
        CHECK(!ok, "refused: an old build at 0x10000000");
        if (!ok) printf("  ok, refused (an old build at 0x10000000): %s\n", err);
    }

    // 6. Old Doom saves still in flash: no install until they're exported
    fresh_board(&A, true);
    host_old_saves = true;
    {
        os_started(&A, &B);
        char err[240];
        fw_info_t i;
        fwu_load_file("/tmp/fw_B.uf2", &i, err, sizeof err);
        CHECK(!fwu_install(FWSRC_CONSOLE, false, err, sizeof err), "install refused while old Doom saves are in flash");
        printf("  ok, refused: %s\n", err);
        CHECK(flash[0xFFF000] == 0x42, "the old saves are untouched");
    }
    host_old_saves = false;

    // 7. A power cut at every flash operation of an update, then the power
    //    comes back: shred OS (A or B) always starts, never half of one, and
    //    once B has run well, B stays
    fresh_board(&A, false);
    ops = 0;
    nspecial = 0;
    noting = true;
    update_to("/tmp/fw_B.uf2", &A, &B);
    os_started(&A, &B); os_runs_well();
    noting = false;
    long total = ops;
    printf("An update takes %ld flash operations; cutting the power at many of them...\n", total);
    int a_after = 0, b_after = 0, odd = 0;
    int tried = 0;
    for (long c = 1; c <= total; c++) {
        if (!wanted(c, total)) continue;
        tried++;
        fresh_board(&A, false);
        cut_at = c;
        int r = update_to("/tmp/fw_B.uf2", &A, &B);
        if (r != J_OS) { odd++; printf("cut %ld: didn't start shred OS (%d)\n", c, r); continue; }
        if (!os_is(&A) && !os_is(&B)) { odd++; printf("cut %ld: shred OS is neither A nor B!\n", c); continue; }
        if (os_is(&B)) {                        // B runs: it checks in
            os_started(&A, &B);
            if (os_runs_well() == J_CUT) {      // (the cut was in the check-in itself)
                cut_at = -1;
                if (run_board(true) != J_OS) { odd++; continue; }
                os_started(&A, &B);
                if (os_is(&B)) os_runs_well();
            }
        }
        cut_at = -1;
        // and the next starts are steady
        for (int s = 0; s < 4; s++) if (run_board(true) != J_OS) odd++;
        if (os_is(&B)) b_after++; else if (os_is(&A)) a_after++; else odd++;
        if (os_is(&B) && state() != REC_CONFIRMED) { odd++; printf("cut %ld: B runs but isn't confirmed (%d)\n", c, state()); }
    }
    CHECK(odd == 0, "%d power cuts went wrong", odd);
    printf("  %d cuts tried: then B ran %d times, A %d times (an update cut short is simply not there), %d problems\n", tried, b_after, a_after, odd);

    // 8. Power cuts while a bad version is being rolled back
    fresh_board(&A, false);
    ops = 0;
    nspecial = 0;
    noting = true;
    update_to("/tmp/fw_Bbad.uf2", &A, &Bbad);
    for (int s = 0; s < 6 && !os_is(&A); s++) run_board(true);
    noting = false;
    long total2 = ops;
    int odd2 = 0, tried2 = 0;
    for (long c = 1; c <= total2; c++) {
        if (!wanted(c, total2)) continue;
        tried2++;
        fresh_board(&A, false);
        cut_at = c;
        int r = update_to("/tmp/fw_Bbad.uf2", &A, &Bbad);
        for (int s = 0; s < 8 && r == J_OS && !os_is(&A); s++) r = run_board(true);
        if (r != J_OS || !os_is(&A)) { odd2++; printf("rollback cut %ld: ended %d, A? %d\n", c, r, os_is(&A)); }
    }
    CHECK(odd2 == 0, "%d power cuts during a rollback went wrong", odd2);
    printf("A bad version's update and rollback: %ld flash operations, %d cuts tried: %d problems\n", total2, tried2, odd2);

    // 9. shred OS loaded from a PC (VS Code) while a new one was on trial: the PC's one stays
    fresh_board(&A, false);
    update_to("/tmp/fw_B.uf2", &A, &B);
    memset(flash + (OS_BASE - FLASH_XIP_BASE), 0xFF, OS_MAX);
    memcpy(flash + (OS_BASE - FLASH_XIP_BASE), A.bytes, A.size);
    CHECK(run_board(true) == J_OS && os_is(&A) && state() == REC_NONE, "a PC's shred OS during the trial stays (%d)", state());

    // 10. Nothing to start and no rollback copy: BOOTSEL, not a jump into nothing
    fresh_board(&A, false);
    memset(flash + (OS_BASE - FLASH_XIP_BASE), 0xFF, 4096);
    CHECK(run_board(true) == J_BOOTSEL, "no shred OS at all: BOOTSEL");

    printf(fails ? "%d FAILED\n" : "All passed.\n", fails);
    return fails != 0;
}
