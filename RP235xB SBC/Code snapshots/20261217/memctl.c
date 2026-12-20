#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <unistd.h>
#include "pico/stdlib.h"
#include "console.h"
#include "psramctl.h"
#include "memctl.h"
#include "gui.h"

#define MEMTEST_DEFAULT_KB  64
#define MEMTEST_RESERVE_KB  8       // heap left free during a test (USB, printf, malloc overhead)
#define MEMTEST_MAX_PASSES  100

// ---- PSRAM (external, on QSPI chip-select 1) ----
#ifdef SHRED_PSRAM_SIZE
#define PSRAM_SIZE_BYTES    SHRED_PSRAM_SIZE    // from boards/shred_rp2350b.h (APS6404L, 8 MB)
#else
#define PSRAM_SIZE_BYTES    (8u * 1024 * 1024)  // match your PSRAM chip
#endif
#define PSRAM_CACHED_BASE   PSRAMCTL_CACHED_BASE    // XIP chip-select 1, through the cache
#define PSRAM_UNCACHED_BASE PSRAMCTL_UNCACHED_BASE  // same memory, bypassing the cache
#define FUNC_XIP_CS1        9                   // GPIO function select: QSPI chip-select 1

// ---------------------------------------------------------------------------
// Accessible regions (RP2350 address map, matches the SDK's addressmap.h)
// ---------------------------------------------------------------------------
// R  = readable, W = writable.
// atomic = peripheral block with SET/CLR alias addresses (+0x2000 / +0x3000).
// Peripheral blocks are listed as 16 KB: registers plus their three aliases.
// Anything not listed here is refused (unmapped addresses would fault).

#define R   1
#define W   2
#define RW  (R | W)

typedef struct {
    const char *name;
    uint32_t    start;
    uint32_t    size;
    uint8_t     access;
    bool        atomic;
} mem_region_t;

static const mem_region_t regions[] = {
    // Memory (shred RP2350B board: W25Q128 16 MB flash, APS6404L 8 MB PSRAM on CS1 / GPIO47)
    { "rom",        0x00000000, 0x00008000,            R,  false },  // bootrom (32 KB)
    { "flash",      0x10000000, PICO_FLASH_SIZE_BYTES, R,  false },  // XIP flash (16 MB), read-only
    { "psram",      PSRAM_CACHED_BASE,   PSRAM_SIZE_BYTES, RW, false },  // PSRAM through the XIP cache
    { "psram_nc",   PSRAM_UNCACHED_BASE, PSRAM_SIZE_BYTES, RW, false },  // same PSRAM, bypassing the cache
    { "sram",       0x20000000, 0x00082000,            RW, false },  // 520 KB incl. scratch X/Y

    // APB peripherals. R only = writing could hang, crash, or brick the boot.
    { "sysinfo",    0x40000000, 0x4000, R,  true },
    { "syscfg",     0x40008000, 0x4000, RW, true },
    { "clocks",     0x40010000, 0x4000, R,  true },  // clk_sys 252 MHz, clk_peri/hstx 126 MHz
    { "psm",        0x40018000, 0x4000, R,  true },
    { "resets",     0x40020000, 0x4000, R,  true },
    { "io_bank0",   0x40028000, 0x4000, RW, true },  // GPIO0-47 functions (incl. PSRAM CS on 47)
    { "io_qspi",    0x40030000, 0x4000, R,  true },  // flash pins
    { "pads_bank0", 0x40038000, 0x4000, RW, true },
    { "pads_qspi",  0x40040000, 0x4000, R,  true },  // flash pins
    { "xosc",       0x40048000, 0x4000, R,  true },
    { "pll_sys",    0x40050000, 0x4000, R,  true },
    { "pll_usb",    0x40058000, 0x4000, R,  true },  // 48 MHz for the native USB port (the console)
    { "accessctrl", 0x40060000, 0x4000, R,  true },
    { "busctrl",    0x40068000, 0x4000, RW, true },  // bus perf counters
    { "uart0",      0x40070000, 0x4000, RW, true },  // header H9 (GPIO0/1)
    { "uart1",      0x40078000, 0x4000, RW, true },
    { "spi0",       0x40080000, 0x4000, RW, true },  // shared bus: LCD (slot 0), MCP23S17 (slot 6), W5500 (slot 7)
    { "spi1",       0x40088000, 0x4000, RW, true },  // SD card
    { "i2c0",       0x40090000, 0x4000, RW, true },  // QWIIC devices, WM8960 control
    { "i2c1",       0x40098000, 0x4000, RW, true },  // HDMI DDC: the monitor's EDID (hdmi.c)
    { "adc",        0x400a0000, 0x4000, RW, true },  // temperature (channel 8); GPIO40-43 are the NES pads
    { "pwm",        0x400a8000, 0x4000, RW, true },  // buzzer (GPIO20)
    { "timer0",     0x400b0000, 0x4000, R,  true },  // SDK timebase (sleep_ms etc.)
    { "timer1",     0x400b8000, 0x4000, RW, true },
    { "hstx_ctrl",  0x400c0000, 0x4000, RW, true },  // DVI video; writes can drop the picture
    { "xip_ctrl",   0x400c8000, 0x4000, R,  true },  // flash/PSRAM cache
    { "xip_qmi",    0x400d0000, 0x4000, R,  true },  // flash/PSRAM interface (CS0 and CS1 timing)
    { "watchdog",   0x400d8000, 0x4000, RW, true },
    { "bootram",    0x400e0000, 0x4000, R,  true },
    { "rosc",       0x400e8000, 0x4000, R,  true },
    { "trng",       0x400f0000, 0x4000, RW, true },
    { "sha256",     0x400f8000, 0x4000, RW, true },
    { "powman",     0x40100000, 0x4000, R,  true },  // core voltage (1.20 V), reset reasons
    { "ticks",      0x40108000, 0x4000, R,  true },
    // OTP (0x40120000+) and CoreSight are deliberately not listed.

    // AHB peripherals (USB is deliberately not listed: it carries this console)
    { "dma",        0x50000000, 0x4000, RW, true },  // video, audio and PIO-USB streams; writes can stop them
    { "pio0",       0x50200000, 0x4000, RW, true },  // USB host (PIO-USB, with pio1)
    { "pio1",       0x50300000, 0x4000, RW, true },  // USB host (PIO-USB)
    { "pio2",       0x50400000, 0x4000, RW, true },  // I2S to the WM8960

    // Core-local
    { "sio",        0xd0000000, 0x0200, RW, false },  // GPIO (incl. GPIO32-47 "hi" registers), FIFOs, spinlocks
    { "scs",        0xe000e000, 0x1000, R,  false },  // SysTick, NVIC, SCB
};

#define ALIAS_SET   0x2000
#define ALIAS_CLR   0x3000
#define ALIAS_MASK  0x3000

#define PEEK_MAX_WORDS  64
#define DUMP_DEFAULT    256
#define DUMP_MAX        4096

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Region containing the 32-bit word at addr, or NULL
static const mem_region_t *find_region(uint32_t addr) {
    for (size_t i = 0; i < count_of(regions); i++) {
        const mem_region_t *r = &regions[i];
        if (addr >= r->start && addr - r->start <= r->size - 4) return r;
    }
    return NULL;
}

// Parse an address: hex number ("40088000" or "0x40088000"),
// or a region name with optional hex offset ("spi1", "spi1+8")
static bool parse_addr(const char *s, uint32_t *out) {
    if (!s || !*s) return false;
    char *end;

    const char *plus = strchr(s, '+');
    size_t name_len = plus ? (size_t)(plus - s) : strlen(s);
    for (size_t i = 0; i < count_of(regions); i++) {
        if (strlen(regions[i].name) == name_len &&
            strncasecmp(s, regions[i].name, name_len) == 0) {
            uint32_t offset = 0;
            if (plus) {
                offset = strtoul(plus + 1, &end, 16);
                if (end == plus + 1 || *end) return false;
            }
            *out = regions[i].start + offset;
            return true;
        }
    }

    unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end) return false;
    *out = (uint32_t)v;
    return true;
}

static bool parse_hex(const char *s, uint32_t *out) {
    if (!s || !*s) return false;
    char *end;
    unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end) return false;
    *out = (uint32_t)v;
    return true;
}

// PSRAM taken by variables placed there (__in_psram / __uninitialized_psram,
// e.g. the video frame buffer), rounded up to 4 KB. memtest leaves it alone.
extern char __psram_start__, __psram_end__;
static uint32_t psram_in_use(void) {
    uint32_t used = (uint32_t)(&__psram_end__ - &__psram_start__);
    return (used + 4095u) & ~4095u;
}

// PSRAM is usable only if the SDK found a chip on GPIO47 at boot (psramctl.c)
static bool psram_ready(void) { return psramctl_ready(); }

static void print_psram_not_ready(void) {
    printf(ANSI_RED "PSRAM is not available" ANSI_RESET
           " (no chip detected on GPIO47 at boot; see 'psram')\n");
}

// Check that a word can be accessed; prints the reason if not
static const mem_region_t *check_access(uint32_t addr, bool write) {
    if (addr & 3) {
        printf(ANSI_RED "Address %08lX is not 4-byte aligned" ANSI_RESET "\n", (unsigned long)addr);
        return NULL;
    }
    const mem_region_t *r = find_region(addr);
    if (!r) {
        printf(ANSI_RED "Address %08lX is not in an accessible region" ANSI_RESET
               " (type 'mem' for the list)\n", (unsigned long)addr);
        return NULL;
    }
    if (strncmp(r->name, "psram", 5) == 0) {                     // psram and psram_nc
        if (!psram_ready()) {
            print_psram_not_ready();
            return NULL;
        }
        if (addr - r->start >= psramctl_size()) {                  // chip smaller than the window
            printf(ANSI_RED "Address %08lX is past the end of the %u KB PSRAM" ANSI_RESET "\n",
                   (unsigned long)addr, (unsigned)(psramctl_size() / 1024));
            return NULL;
        }
    }
    if (write && !(r->access & W)) {
        printf(ANSI_RED "%s is read-only here" ANSI_RESET
               " (writing it could hang or crash the system)\n", r->name);
        return NULL;
    }
    return r;
}

static inline uint32_t rd32(uint32_t addr)             { return *(volatile uint32_t *)addr; }
static inline void     wr32(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

// Largest SRAM test buffer that can be allocated right now, in KB. memtest
// sizes its buffer from this (malloc() returns NULL when the heap is full,
// PICO_MALLOC_PANIC=0, but a measured size leaves the reserve below). Counts the never-used space above the heap plus the free chunk at
// the top of the heap (they are contiguous), less a small reserve.
extern char __HeapLimit;
static int memtest_max_sram_kb(void) {
    struct mallinfo mi = mallinfo();
    uint32_t brk   = (uint32_t)sbrk(0);                       // current top of the heap
    uint32_t top   = (uint32_t)&__HeapLimit;
    uint32_t avail = (top > brk ? top - brk : 0) + (uint32_t)mi.keepcost;
    uint32_t kb    = avail / 1024;
    return kb > MEMTEST_RESERVE_KB ? (int)(kb - MEMTEST_RESERVE_KB) : 0;
}

static void print_usage(void) {
    printf("\n");
    printf("  peek ADDR [N]           Read N 32-bit words (default 1, max %d)\n", PEEK_MAX_WORDS);
    printf("  poke ADDR VALUE         Write a 32-bit word, then read it back\n");
    printf("  dump ADDR [LEN]         Hex + ASCII of LEN bytes (default %d, max %d)\n",
           DUMP_DEFAULT, DUMP_MAX);
    printf("  setbits ADDR MASK       Set the bits in MASK, leave the others unchanged\n");
    printf("  clrbits ADDR MASK       Clear the bits in MASK, leave the others unchanged\n");
    printf("  " ANSI_BGREEN "mem" ANSI_RESET "                     Show this help and the accessible regions\n");
    int sram_max = memtest_max_sram_kb();
    printf("  memtest [KB] [P]        Test KB of free SRAM, P passes (default %d, max %d)\n",
        sram_max < MEMTEST_DEFAULT_KB ? sram_max : MEMTEST_DEFAULT_KB, sram_max);
    if (psram_ready()) {
        printf("  memtest psram [KB] [P]  Test free PSRAM (default and max %u KB)\n",
            (unsigned)((psramctl_size() - psram_in_use()) / 1024));
    } else {
        printf("  memtest psram [KB] [P]  Test PSRAM (not detected at boot)\n");
    }
    printf("\n");
    printf("  ADDR, VALUE and MASK are hex (0x optional). N and LEN are decimal.\n");
    printf("  ADDR can be a region name with an optional hex offset: spi1, spi1+8, sram+100\n");
    printf("  Addresses must be 4-byte aligned.\n");
    printf("  " ANSI_BRED "Reading FIFO/data registers (UART, SPI, ADC...) removes data." ANSI_RESET "\n");
    printf("  " ANSI_BRED "Writes take effect immediately." ANSI_RESET "\n");
    printf("\n");

    printf("  %-11s %-8s  %-8s  %s\n", "Region", "Start", "End", "Access");
    for (size_t i = 0; i < count_of(regions); i++) {
        const mem_region_t *r = &regions[i];
        printf("  %-11s %08lX  %08lX  %s\n", r->name,
               (unsigned long)r->start, (unsigned long)(r->start + r->size - 1),
               (r->access & W) ? ANSI_BGREEN "read/write" ANSI_RESET : ANSI_BCYAN "read-only" ANSI_RESET);
    }
    printf("\n");
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

static void cmd_peek(const char *a1, const char *a2) {
    uint32_t addr;
    if (!parse_addr(a1, &addr)) {
        printf(ANSI_RED "Usage: peek ADDR [N]" ANSI_RESET "\n");
        return;
    }
    int n = a2 ? atoi(a2) : 1;
    if (n < 1) n = 1;
    if (n > PEEK_MAX_WORDS) n = PEEK_MAX_WORDS;

    int shown = 0;
    for (int i = 0; i < n; i++) {
        uint32_t a = addr + 4u * i;
        if (!check_access(a, false)) break;
        if (i % 4 == 0) printf("%s%08lX:", i ? "\n" : "", (unsigned long)a);
        printf(" %08lX", (unsigned long)rd32(a));
        shown++;
    }
    if (shown) printf("\n");
}

static void cmd_poke(const char *a1, const char *a2) {
    uint32_t addr, value;
    if (!parse_addr(a1, &addr) || !parse_hex(a2, &value)) {
        printf(ANSI_RED "Usage: poke ADDR VALUE" ANSI_RESET "\n");
        return;
    }
    if (!check_access(addr, true)) return;

    uint32_t before = rd32(addr);
    wr32(addr, value);
    uint32_t after = rd32(addr);
    printf("%08lX: %08lX -> wrote %08lX, reads back %08lX\n",
           (unsigned long)addr, (unsigned long)before,
           (unsigned long)value, (unsigned long)after);
}

static void cmd_dump(const char *a1, const char *a2) {
    uint32_t addr;
    if (!parse_addr(a1, &addr)) {
        printf(ANSI_RED "Usage: dump ADDR [LEN]" ANSI_RESET "\n");
        return;
    }
    int len = a2 ? atoi(a2) : DUMP_DEFAULT;
    if (len < 1) len = DUMP_DEFAULT;
    if (len > DUMP_MAX) len = DUMP_MAX;
    len = (len + 15) & ~15;                     // whole lines of 16 bytes

    for (int off = 0; off < len; off += 16) {
        uint32_t line = addr + off;
        uint8_t bytes[16];

        for (int w = 0; w < 4; w++) {
            if (!check_access(line + 4u * w, false)) return;
            uint32_t v = rd32(line + 4u * w);
            for (int b = 0; b < 4; b++) bytes[w * 4 + b] = (uint8_t)(v >> (8 * b));   // little-endian
        }

        printf("%08lX: ", (unsigned long)line);
        for (int i = 0; i < 16; i++) printf("%02X%s", bytes[i], (i == 7) ? "  " : " ");
        printf(" |");
        for (int i = 0; i < 16; i++) putchar((bytes[i] >= 0x20 && bytes[i] < 0x7F) ? bytes[i] : '.');
        printf("|\n");
    }
}

static void cmd_bits(const char *a1, const char *a2, bool set) {
    uint32_t addr, mask;
    if (!parse_addr(a1, &addr) || !parse_hex(a2, &mask)) {
        printf(ANSI_RED "Usage: %s ADDR MASK" ANSI_RESET "\n", set ? "setbits" : "clrbits");
        return;
    }
    const mem_region_t *r = check_access(addr, true);
    if (!r) return;

    uint32_t before = rd32(addr);
    if (r->atomic && (addr & ALIAS_MASK) == 0) {
        // Peripheral register: use the hardware SET/CLR alias (one atomic write)
        wr32(addr + (set ? ALIAS_SET : ALIAS_CLR), mask);
    } else {
        // Memory or SIO: read-modify-write
        wr32(addr, set ? (before | mask) : (before & ~mask));
    }
    uint32_t after = rd32(addr);
    printf("%08lX: %08lX -> %08lX\n", (unsigned long)addr,
           (unsigned long)before, (unsigned long)after);
}

// ---------------------------------------------------------------------------
// Memory test: SRAM uses a heap buffer (never memory in use); PSRAM is tested
// directly, since nothing else uses it
// ---------------------------------------------------------------------------

typedef struct {
    uint32_t errors;
    uint32_t first_addr, first_expected, first_read;
} mt_result_t;

static void mt_check(mt_result_t *r, volatile uint32_t *p, uint32_t expected) {
    uint32_t got = *p;
    if (got != expected) {
        if (r->errors == 0) {
            r->first_addr     = (uint32_t)p;
            r->first_expected = expected;
            r->first_read     = got;
        }
        r->errors++;
    }
}

static uint32_t mt_report(const char *name, const mt_result_t *r) {
    if (r->errors == 0) {
        printf("  %-24s " ANSI_BGREEN "OK" ANSI_RESET "\n", name);
    } else {
        printf("  %-24s " ANSI_BRED "FAIL" ANSI_RESET "  %lu errors\n"
               "    first at %08lX: expected %08lX, read %08lX\n",
               name, (unsigned long)r->errors, (unsigned long)r->first_addr,
               (unsigned long)r->first_expected, (unsigned long)r->first_read);
    }
    return r->errors;
}

// Data bus: walk a single 1 (then a single 0) through all 32 bits of one word
static uint32_t mt_data_bus(volatile uint32_t *buf) {
    mt_result_t r = {0};
    for (int bit = 0; bit < 32; bit++) {
        buf[0] = 1u << bit;     mt_check(&r, &buf[0], 1u << bit);
        buf[0] = ~(1u << bit);  mt_check(&r, &buf[0], ~(1u << bit));
    }
    return mt_report("Data bus (walking bits)", &r);
}

// Address bus: words at power-of-two offsets must not alias each other
static uint32_t mt_address_bus(volatile uint32_t *buf, size_t words) {
    const uint32_t pattern = 0xAAAAAAAA, anti = 0x55555555;
    mt_result_t r = {0};

    for (size_t off = 1; off < words; off <<= 1) buf[off] = pattern;
    buf[0] = anti;
    for (size_t off = 1; off < words; off <<= 1) mt_check(&r, &buf[off], pattern);
    buf[0] = pattern;

    for (size_t test = 1; test < words; test <<= 1) {
        buf[test] = anti;
        mt_check(&r, &buf[0], pattern);
        for (size_t off = 1; off < words; off <<= 1) {
            if (off != test) mt_check(&r, &buf[off], pattern);
        }
        buf[test] = pattern;
    }
    return mt_report("Address bus", &r);
}

// Fill the whole buffer with one value, then verify
static uint32_t mt_pattern(volatile uint32_t *buf, size_t words, uint32_t value, const char *name) {
    mt_result_t r = {0};
    for (size_t i = 0; i < words; i++) buf[i] = value;
    for (size_t i = 0; i < words; i++) mt_check(&r, &buf[i], value);
    return mt_report(name, &r);
}

// Each word holds its own address (or its inverse): catches swapped/aliased cells
static uint32_t mt_own_address(volatile uint32_t *buf, size_t words, bool invert) {
    mt_result_t r = {0};
    for (size_t i = 0; i < words; i++) {
        uint32_t a = (uint32_t)&buf[i];
        buf[i] = invert ? ~a : a;
    }
    for (size_t i = 0; i < words; i++) {
        uint32_t a = (uint32_t)&buf[i];
        mt_check(&r, &buf[i], invert ? ~a : a);
    }
    return mt_report(invert ? "Inverted own address" : "Own address", &r);
}

// Pseudo-random values (xorshift32), regenerated from the same seed to verify
static uint32_t mt_random(volatile uint32_t *buf, size_t words, uint32_t seed) {
    mt_result_t r = {0};
    uint32_t x = seed;
    for (size_t i = 0; i < words; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        buf[i] = x;
    }
    x = seed;
    for (size_t i = 0; i < words; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        mt_check(&r, &buf[i], x);
    }
    return mt_report("Random values", &r);
}

// Run every test once on the given buffer; returns the number of errors
static uint32_t run_memtests(volatile uint32_t *buf, size_t words, uint32_t seed) {
    uint32_t errors = 0;
    errors += mt_data_bus(buf);
    errors += mt_address_bus(buf, words);
    errors += mt_pattern(buf, words, 0x00000000, "All zeros");
    errors += mt_pattern(buf, words, 0xFFFFFFFF, "All ones");
    errors += mt_pattern(buf, words, 0x55555555, "Checkerboard 55555555");
    errors += mt_pattern(buf, words, 0xAAAAAAAA, "Checkerboard AAAAAAAA");
    errors += mt_own_address(buf, words, false);
    errors += mt_own_address(buf, words, true);
    errors += mt_random(buf, words, seed);
    return errors;
}

// memtest [KB] [P]  or  memtest psram [KB] [P]
static void cmd_memtest(const char *a1, const char *a2, const char *a3) {
    bool psram = a1 && strcasecmp(a1, "psram") == 0;
    if (psram) {
        if (!psram_ready()) {
            print_psram_not_ready();
            return;
        }
        if (gui_running()) {                    // its window pictures are in the free PSRAM
            printf(ANSI_RED "shredx is using the free PSRAM: 'shredx off' first" ANSI_RESET "\n");
            return;
        }
        a1 = a2;                                // shift: memtest psram [KB] [P]
        a2 = a3;
    }

    uint32_t psram_skip = psram ? psram_in_use() : 0;
    int max_kb     = psram ? (int)((psramctl_size() - psram_skip) / 1024) : memtest_max_sram_kb();
    int default_kb = psram ? max_kb : (max_kb < MEMTEST_DEFAULT_KB ? max_kb : MEMTEST_DEFAULT_KB);
    if (max_kb < 1) {
        printf(ANSI_RED "Not enough free SRAM for a test" ANSI_RESET "\n");
        return;
    }

    int kb     = a1 ? atoi(a1) : default_kb;
    int passes = a2 ? atoi(a2) : 1;
    if (kb < 1) kb = default_kb;
    if (kb > max_kb) {
        printf(ANSI_RED "%d KB is more than the %d KB available" ANSI_RESET
               " (%s); test not run\n", kb, max_kb,
               psram ? "PSRAM size" : "free SRAM right now");
        return;
    }
    if (passes < 1)  passes = 1;
    if (passes > MEMTEST_MAX_PASSES) passes = MEMTEST_MAX_PASSES;

    size_t bytes = (size_t)kb * 1024;
    size_t words = bytes / 4;
    volatile uint32_t *buf;

    if (psram) {
        buf = (volatile uint32_t *)(PSRAM_UNCACHED_BASE + psram_skip);  // bypass the cache: test the chip
        if (psram_skip) {
            printf("Skipping the first %lu KB of PSRAM (in use by PSRAM variables)\n",
                   (unsigned long)(psram_skip / 1024));
        }
    } else {
        buf = malloc(bytes);                                // free SRAM from the heap (size checked above)
        if (!buf) {                                         // only if PICO_MALLOC_PANIC is turned off
            printf(ANSI_RED "Could not allocate %d KB for the test" ANSI_RESET
                   " (try a smaller size)\n", kb);
            return;
        }
    }

    printf("\nMemory test (%s): %d KB at %08lX-%08lX, %d pass%s (any key stops)\n",
           psram ? "PSRAM" : "SRAM", kb,
           (unsigned long)(uint32_t)buf, (unsigned long)((uint32_t)buf + bytes - 1),
           passes, passes == 1 ? "" : "es");

    uint32_t total_errors = 0;
    for (int pass = 1; pass <= passes; pass++) {
        if (passes > 1) printf(" Pass %d/%d\n", pass, passes);
        uint64_t t0 = time_us_64();
        total_errors += run_memtests(buf, words, 0x12345678u + pass);
        printf("  (%.1f ms)\n", (time_us_64() - t0) / 1000.0f);
        if (pass < passes && console_key_pressed()) {
            printf("Stopped by key press\n");
            break;
        }
    }

    if (!psram) free((void *)buf);
    printf("Memory test complete: %s  (%lu error%s)\n\n",
           total_errors ? ANSI_BOLD ANSI_BRED "FAIL" ANSI_RESET : ANSI_BOLD ANSI_BGREEN "PASS" ANSI_RESET,
           (unsigned long)total_errors, total_errors == 1 ? "" : "s");
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

bool memctl_handle(const char *line) {
    char cmd[12] = "", a1[32] = "", a2[32] = "", a3[32] = "";
    int n = sscanf(line, "%11s %31s %31s %31s", cmd, a1, a2, a3);
    if (n < 1) return false;

    const char *p1 = (n >= 2) ? a1 : NULL;
    const char *p2 = (n >= 3) ? a2 : NULL;
    const char *p3 = (n >= 4) ? a3 : NULL;

    if      (strcmp(cmd, "peek") == 0)    cmd_peek(p1, p2);
    else if (strcmp(cmd, "poke") == 0)    cmd_poke(p1, p2);
    else if (strcmp(cmd, "dump") == 0)    cmd_dump(p1, p2);
    else if (strcmp(cmd, "setbits") == 0) cmd_bits(p1, p2, true);
    else if (strcmp(cmd, "clrbits") == 0) cmd_bits(p1, p2, false);
    else if (strcmp(cmd, "mem") == 0)     print_usage();
    else if (strcmp(cmd, "memtest") == 0) cmd_memtest(p1, p2, p3);
    else return false;

    return true;
}
