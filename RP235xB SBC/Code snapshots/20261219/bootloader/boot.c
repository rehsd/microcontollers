// shred OS's bootloader: the first thing in flash (0x10000000, 64 KB). It
// comes in shred OS's own .uf2 and .elf (bootloader_image.S), and shred OS
// never writes it. On an ordinary
// start it checks the update record (fwrec.h) and jumps straight into shred OS
// at OS_BASE, before anything else is set up. When an update is under way it
// does the copying (staging into shred OS, shred OS into rollback, or rollback
// back into shred OS), checks each copy, notes each step in the record, and
// restarts; the next start goes into shred OS.
//
// Safeguards:
// - Every copy reads a slot it isn't writing, so a power cut part-way is put
//   right by doing that step again at the next start.
// - shred OS's first sector (its vector table) is written last: a copy cut
//   short leaves no start-up table, so nothing half-written is ever run.
// - A new shred OS gets TRIAL_TRIES starts to check in (CONFIRMED); if it
//   doesn't, the rollback copy goes back in.
// - The bootloader writes only shred OS's slot, staging (the records) and
//   rollback: never itself, Doom, or the NES emulator.
// - If shred OS isn't whole and there's no rollback copy to put back, it
//   restarts into the chip's own USB boot mode (BOOTSEL), from which a PC can
//   always load firmware.
//
// The LED (GPIO36) blinks quickly while it copies.

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/runtime_init.h"
#include "pico/bootrom.h"
#include "hardware/flash.h"
#include "hardware/psram.h"
#include "hardware/watchdog.h"
#include "hardware/sync.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/scb.h"
#include "fwrec.h"

#define BOOTLOADER_VERSION  "1.1"
#define LED_PIN             36

// ---------------------------------------------------------------------------
// Into shred OS
// ---------------------------------------------------------------------------

#ifdef BOOT_HOST
void __attribute__((noreturn)) boot_host_enter(uint32_t sp, uint32_t pc);   // (tests on a PC: bootloader/test)
#endif

static void __attribute__((noreturn)) enter_os(void) {
    const uint32_t *v = (const uint32_t *)OS_BASE;
#ifdef BOOT_HOST
    boot_host_enter(v[0], v[1]);
#else
    m33_hw->syst_csr = 0;
    for (int i = 0; i < 2; i++) {
        m33_hw->nvic_icer[i] = 0xFFFFFFFFu;
        m33_hw->nvic_icpr[i] = 0xFFFFFFFFu;
    }
    scb_hw->vtor = OS_BASE;
    __asm volatile (
        "msr msplim, %2\n"
        "msr psplim, %2\n"
        "msr msp, %0\n"
        "dsb\n"
        "isb\n"
        "bx %1\n"
        : : "r"(v[0]), "r"(v[1]), "r"(0) : "memory");
    __builtin_unreachable();
#endif
}

static bool os_ok(void) { return fw_vectors_ok(OS_BASE); }

// Runs before clocks or anything else are set up (as Doom's launcher does in
// shred OS): if there's nothing to do, shred OS starts in the chip's boot state
static bool work_asked;                             // shred OS left a request in PSRAM
static uint32_t work_at;                            // ... here (its uncached address)

static void boot_early(void) {
    bool go = watchdog_hw->scratch[0] == BOOT_GO_MAGIC;
    work_asked = watchdog_hw->scratch[0] == BOOT_WORK_MAGIC;
    work_at = watchdog_hw->scratch[3];
    if (work_asked) watchdog_hw->scratch[3] = 0;
    watchdog_hw->scratch[0] = 0;
    if (work_asked || !os_ok()) return;             // main() decides
    if (go) enter_os();
    const fw_record_t *r = fw_record_current();
    if (!r || r->state == REC_NONE || r->state == REC_CONFIRMED || r->state == REC_RESTORED || r->state == REC_FAILED)
        enter_os();
}
PICO_RUNTIME_INIT_FUNC_HW(boot_early, "00001");

// ---------------------------------------------------------------------------
// Flash (only these three areas, ever)
// ---------------------------------------------------------------------------

static bool writable(uint32_t addr, uint32_t len) {
    uint32_t end = addr + len;
    return (addr >= OS_BASE && end <= OS_END) || (addr >= STAGING_BASE && end <= STAGING_END) ||
           (addr >= ROLLBACK_BASE && end <= ROLLBACK_END);
}

static void flash_erase(uint32_t addr, uint32_t len) {     // addr, len: sector multiples
    if (!writable(addr, len) || (addr | len) % FLASH_SECTOR) { printf("boot: refused erase %08lX+%lX\n", (unsigned long)addr, (unsigned long)len); return; }
    uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(addr - FLASH_XIP_BASE, len);
    restore_interrupts(irq);
}

static void flash_write(uint32_t addr, const uint8_t *data, uint32_t len) {   // len: page multiple
    if (!writable(addr, len) || (addr | len) % 256) { printf("boot: refused write %08lX+%lX\n", (unsigned long)addr, (unsigned long)len); return; }
    uint32_t irq = save_and_disable_interrupts();
    flash_range_program(addr - FLASH_XIP_BASE, data, len);
    restore_interrupts(irq);
}

static uint8_t buf[FLASH_SECTOR];

static void led_toggle(void) { gpio_xor_mask64(1ull << LED_PIN); }

// Copy 'size' bytes from src to dst (each the start of a slot), the first
// sector last, then check the copy's CRC
static bool copy_image(uint32_t dst, uint32_t src, uint32_t size, uint32_t crc) {
    uint32_t span = (size + FLASH_SECTOR - 1) / FLASH_SECTOR * FLASH_SECTOR;
    printf("boot: copying %lu bytes %08lX -> %08lX\n", (unsigned long)size, (unsigned long)src, (unsigned long)dst);
    flash_erase(dst, span);
    for (uint32_t off = FLASH_SECTOR; off < span; off += FLASH_SECTOR) {
        memcpy(buf, (const void *)(src + off), FLASH_SECTOR);
        flash_write(dst + off, buf, FLASH_SECTOR);
        if ((off & 0x7FFF) == 0) led_toggle();
    }
    memcpy(buf, (const void *)src, FLASH_SECTOR);
    flash_write(dst, buf, FLASH_SECTOR);
    bool ok = fw_crc32(0, (const void *)dst, size) == crc;
    printf("boot: copy %s\n", ok ? "checks out" : "is wrong");
    return ok;
}

// ---------------------------------------------------------------------------
// The record
// ---------------------------------------------------------------------------

static fw_record_t rec;                             // the current one (a copy)

static void record_put(uint32_t state) {
    const fw_record_t *cur = fw_record_current();
    uint32_t into = cur == (const fw_record_t *)REC_A ? REC_B : REC_A;
    rec.magic = REC_MAGIC;
    rec.seq = cur ? cur->seq + 1 : 1;
    rec.state = state;
    rec.check = fw_crc32(0, &rec, (uint32_t)offsetof(fw_record_t, check));
    memset(buf, 0xFF, sizeof buf);
    memcpy(buf, &rec, sizeof rec);
    flash_erase(into, FLASH_SECTOR);
    flash_write(into, buf, 256 * ((sizeof rec + 255) / 256));
    printf("boot: record %lu (state %lu)\n", (unsigned long)rec.seq, (unsigned long)state);
    // Leave the other sector erased, so that shred OS's check-in only has to
    // program a page (about 1 ms) and not erase a sector (40+ ms: long enough
    // to upset USB devices). Only once the new record is in and is the one
    // that counts; a power cut here still leaves the new one.
    uint32_t other = into == REC_A ? REC_B : REC_A;
    if (fw_record_current() == (const fw_record_t *)into) {
        const uint32_t *w = (const uint32_t *)other;
        bool erased = true;
        for (uint32_t i = 0; i < FLASH_SECTOR / 4; i++) if (w[i] != 0xFFFFFFFFu) { erased = false; break; }
        if (!erased) flash_erase(other, FLASH_SECTOR);
    }
}

// How much of shred OS's slot is in use (for its rollback copy): to the last
// byte that isn't erased
static uint32_t os_used(void) {
    const uint32_t *w = (const uint32_t *)OS_BASE;
    uint32_t n = OS_MAX / 4;
    while (n && w[n - 1] == 0xFFFFFFFFu) n--;
    return n * 4;
}

// The current shred OS into rollback (unless it's there already). Its size is
// what it said when it asked for the update, or else all its slot holds
static bool backup_os(void) {
    const fw_rollback_t *h = (const fw_rollback_t *)ROLLBACK_BASE;
    uint32_t size = rec.old_size && rec.old_size <= OS_MAX ? rec.old_size : os_used();
    if (!size) return false;
    uint32_t crc = fw_crc32(0, (const void *)OS_BASE, size);
    if (fw_rollback_ok(h) && h->size == size && h->crc == crc &&
        fw_crc32(0, (const void *)ROLLBACK_IMAGE, size) == crc) return true;
    flash_erase(ROLLBACK_BASE, FLASH_SECTOR);       // (the header first: a half-made copy is never trusted)
    if (!copy_image(ROLLBACK_IMAGE, OS_BASE, size, crc)) return false;
    fw_rollback_t nh;
    memset(&nh, 0, sizeof nh);
    nh.magic = ROLLBACK_MAGIC;
    nh.size = size;
    nh.crc = crc;
    // the old record's label is the old image's, if it came by an update
    snprintf(nh.label, sizeof nh.label, "%s", "previous shred OS");
    nh.check = fw_crc32(0, &nh, (uint32_t)offsetof(fw_rollback_t, check));
    memset(buf, 0xFF, sizeof buf);
    memcpy(buf, &nh, sizeof nh);
    flash_write(ROLLBACK_BASE, buf, 256);
    return fw_rollback_ok((const fw_rollback_t *)ROLLBACK_BASE);
}

static bool restore_os(void) {
    const fw_rollback_t *h = (const fw_rollback_t *)ROLLBACK_BASE;
    if (!fw_rollback_ok(h) || fw_crc32(0, (const void *)ROLLBACK_IMAGE, h->size) != h->crc) return false;
    return copy_image(OS_BASE, ROLLBACK_IMAGE, h->size, h->crc);
}

static void __attribute__((noreturn)) restart_into_os(void) {
    printf("boot: starting shred OS\n");
    sleep_ms(20);
    watchdog_hw->scratch[0] = BOOT_GO_MAGIC;
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
}

static void __attribute__((noreturn)) to_bootsel(void) {
    printf("boot: no shred OS to start: USB boot mode (BOOTSEL)\n");
    sleep_ms(20);
    rom_reset_usb_boot_extra(LED_PIN, 0, false);    // (the LED shows USB activity)
    while (true) tight_loop_contents();
}

// shred OS's request (fwrec.h, fw_request_t): an image in PSRAM to stage, or
// "put the rollback copy back". Taken once, then cleared.
static void take_request(void) {
    if (!psram_is_available()) { printf("boot: no PSRAM: request ignored\n"); return; }
    if (work_at < PSRAM_UNCACHED || work_at > PSRAM_UNCACHED + PSRAM_SIZE - sizeof(fw_request_t) || (work_at & 3)) {
        printf("boot: the request's address is wrong: ignored\n");
        return;
    }
    fw_request_t q;
    memcpy(&q, (const void *)work_at, sizeof q);
    ((volatile fw_request_t *)work_at)->magic = 0;  // (used once, whatever happens)
    if (!fw_request_ok(&q)) { printf("boot: the request isn't whole: ignored\n"); return; }
    if (q.kind == FWQ_RESTORE) {
        rec.why = FWR_ASKED;
        record_put(REC_RESTORE);
        return;
    }
    if (q.kind != FWQ_STAGE || !q.size || q.size > OS_MAX || q.addr < PSRAM_CACHED || q.addr + q.size > PSRAM_CACHED + PSRAM_SIZE ||
        fw_crc32(0, (const void *)q.addr, q.size) != q.crc || !fw_vectors_ok(q.addr)) {
        printf("boot: the image in PSRAM doesn't check out: nothing changed\n");
        return;
    }
    // into staging, checked, then the record says so
    uint32_t span = (q.size + FLASH_SECTOR - 1) / FLASH_SECTOR * FLASH_SECTOR;
    printf("boot: staging %lu bytes\n", (unsigned long)q.size);
    flash_erase(STAGING_IMAGE, span);
    for (uint32_t off = 0; off < span; off += FLASH_SECTOR) {
        memset(buf, 0xFF, sizeof buf);
        memcpy(buf, (const void *)(q.addr + off), off + FLASH_SECTOR <= q.size ? FLASH_SECTOR : q.size - off);
        flash_write(STAGING_IMAGE + off, buf, FLASH_SECTOR);
        if ((off & 0x7FFF) == 0) led_toggle();
    }
    if (fw_crc32(0, (const void *)STAGING_IMAGE, q.size) != q.crc) {
        printf("boot: staging didn't take the image: nothing changed\n");
        return;
    }
    memset(&rec, 0, sizeof rec);
    rec.size = q.size;
    rec.crc = q.crc;
    rec.source = q.source;
    rec.old_size = (q.old_size + 3) & ~3u;
    memcpy(rec.label, q.label, sizeof rec.label);
    rec.label[sizeof rec.label - 1] = '\0';
    record_put(REC_STAGED);
}

int main(void) {
    stdio_init_all();                               // (UART0 on header H9, for messages)
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, GPIO_OUT);
    printf("\nshred OS bootloader " BOOTLOADER_VERSION "\n");

    const fw_record_t *cur = fw_record_current();
    if (cur) rec = *cur;
    else { memset(&rec, 0, sizeof rec); rec.state = REC_NONE; }
    // a new request only when no update is half-way (the bootloader finishes those first)
    if (work_asked && (rec.state == REC_NONE || rec.state == REC_CONFIRMED || rec.state == REC_RESTORED || rec.state == REC_FAILED))
        take_request();

    for (int step = 0; step < 8; step++) {          // (each pass makes progress; the bound is a backstop)
        switch (rec.state) {
            case REC_STAGED: {
                if (!rec.size || rec.size > OS_MAX || !fw_vectors_ok(STAGING_IMAGE) ||
                    fw_crc32(0, (const void *)STAGING_IMAGE, rec.size) != rec.crc) {
                    rec.why = FWR_STAGING_BAD;      // nothing has been touched yet
                    record_put(REC_FAILED);
                    break;
                }
                if (os_ok() && !backup_os()) {      // (without a whole shred OS there's nothing to keep)
                    rec.why = FWR_COPY_BAD;
                    record_put(REC_FAILED);
                    break;
                }
                record_put(REC_BACKED_UP);
                break;
            }
            case REC_BACKED_UP:
                if (copy_image(OS_BASE, STAGING_IMAGE, rec.size, rec.crc)) {
                    rec.tries = 0;
                    record_put(REC_TRIAL);
                    restart_into_os();
                }
                if (!copy_image(OS_BASE, STAGING_IMAGE, rec.size, rec.crc)) {      // once more, then give up on it
                    rec.why = FWR_COPY_BAD;
                    record_put(REC_RESTORE);
                    break;
                }
                rec.tries = 0;
                record_put(REC_TRIAL);
                restart_into_os();
            case REC_TRIAL:
                if (fw_crc32(0, (const void *)OS_BASE, rec.size) != rec.crc) {
                    rec.why = FWR_OK;               // shred OS was loaded some other way (a PC): that one stays
                    record_put(REC_NONE);
                    break;
                }
                if (rec.tries >= TRIAL_TRIES) {
                    printf("boot: the new shred OS didn't check in after %d starts\n", TRIAL_TRIES);
                    rec.why = FWR_TRIAL_FAILED;
                    record_put(REC_RESTORE);
                    break;
                }
                rec.tries++;
                record_put(REC_TRIAL);
                restart_into_os();
            case REC_RESTORE:
                if (restore_os()) {
                    record_put(REC_RESTORED);
                    restart_into_os();
                }
                if (os_ok()) restart_into_os();     // no good rollback copy: keep what's there
                to_bootsel();
            default:                                // NONE, CONFIRMED, RESTORED, FAILED
                if (os_ok()) restart_into_os();
                if (fw_rollback_ok((const fw_rollback_t *)ROLLBACK_BASE)) {
                    rec.why = FWR_OS_BAD;
                    record_put(REC_RESTORE);
                    break;
                }
                to_bootsel();
        }
    }
    if (os_ok()) restart_into_os();
    to_bootsel();
}
