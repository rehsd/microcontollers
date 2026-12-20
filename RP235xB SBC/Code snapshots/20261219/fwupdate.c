// Installing a new shred OS from a .uf2 file: see fwupdate.h and fwrec.h.
//
// What shred OS does here: reads the file block by block, checks everything
// it can (it's a UF2 for the RP2350, every block is there once, it writes
// nothing outside the bootloader and shred OS's own slot, it starts like a
// shred OS and says which one it is), and keeps the image in PSRAM. To
// install, it leaves a request next to the image and restarts; the
// bootloader does the writing. The one thing shred OS writes to flash is the
// "checked in" record, once a new version has run well for half a minute.

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"
#include "console.h"
#include "ff.h"
#include "fs.h"
#include "ppool.h"
#include "psramctl.h"
#include "buildinfo.h"
#include "doomboot.h"
#include "seclog.h"
#include "fwupdate.h"
#ifndef BOOT_HOST
#include "video.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/qmi.h"
#include "pico/bootrom.h"
#endif

#define UF2_MAGIC0          0x0A324655u
#define UF2_MAGIC1          0x9E5D5157u
#define UF2_MAGIC_END       0x0AB16F30u
#define UF2_FLAG_NOT_MAIN   0x00000001u
#define UF2_FLAG_FAMILY     0x00002000u
#define FAMILY_RP2350_ARM_S 0xE48BFF59u
#define FAMILY_ABSOLUTE     0xE48BFF57u
#define MAX_BLOCKS          ((OS_END - FLASH_XIP_BASE) / 256)       // bootloader + shred OS, 256 bytes a block
#define IDENT_TAG           "SHREDOS-IDENT:"
#define CHECK_IN_AFTER_MS   30000u                  // a new version checks in after running this long
#ifndef PSRAM_VAR
#define PSRAM_VAR __uninitialized_psram("fwupdate")
#endif

static uint8_t   *img;                              // PSRAM: OS_MAX bytes of image, the request (a sector), the file's bootloader
#define REQ_OFF     OS_MAX
#define BOOT_OFF    (OS_MAX + FLASH_SECTOR)
#define IMG_BYTES   (BOOT_OFF + BOOTLOADER_SIZE)
static bool       have;                             // img holds a checked image
static fw_info_t  info;
static uint64_t   restart_at;                       // a restart asked for 'later' (0: none)
static bool       checked_in;                       // the 30-second check has been done
static uint64_t   check_at = (uint64_t)CHECK_IN_AFTER_MS * 1000u;   // when to try it (later if HDMI audio is playing)

// ---------------------------------------------------------------------------
// The image's own words: "SHREDOS-IDENT:v0.22 built Dec 19 2026 16:40:00"
// ---------------------------------------------------------------------------

static bool find_ident(const uint8_t *p, uint32_t len, char *out, size_t n) {
    size_t tl = sizeof IDENT_TAG - 1;
    for (uint32_t i = 0; i + tl < len; i++) {
        if (p[i] != 'S' || memcmp(p + i, IDENT_TAG, tl)) continue;
        size_t k = 0;
        for (uint32_t j = i + tl; j < len && p[j] >= 32 && p[j] < 127 && k + 1 < n; j++) out[k++] = (char)p[j];
        out[k] = '\0';
        return k > 0;
    }
    return false;
}

const char *fwu_running_label(void) { return build_ident + sizeof IDENT_TAG - 1; }

bool fwu_rollback_label(char *out, size_t n) {
    const fw_rollback_t *h = (const fw_rollback_t *)ROLLBACK_BASE;
    out[0] = '\0';
    if (!fw_rollback_ok(h)) return false;
    if (!find_ident((const uint8_t *)ROLLBACK_IMAGE, h->size, out, n)) snprintf(out, n, "a shred OS of %lu KB", (unsigned long)(h->size / 1024));
    return true;
}

// A bootloader's version ("1.0"), from its own start-up message
static void bootloader_label_at(const uint8_t *p, char *out, size_t n) {
    static const char tag[] = "shred OS bootloader ";
    for (uint32_t i = 0; i + sizeof tag < BOOTLOADER_SIZE; i++) {
        if (p[i] == 's' && !memcmp(p + i, tag, sizeof tag - 1)) {
            size_t k = 0;
            for (uint32_t j = i + sizeof tag - 1; j < BOOTLOADER_SIZE && p[j] > 32 && p[j] < 127 && k + 1 < n; j++) out[k++] = (char)p[j];
            out[k] = '\0';
            return;
        }
    }
    snprintf(out, n, "none");
}

static void bootloader_label(char *out, size_t n) { bootloader_label_at((const uint8_t *)BOOTLOADER_BASE, out, n); }

// ---------------------------------------------------------------------------
// Reading and checking a .uf2
// ---------------------------------------------------------------------------

static void countdown_stop(void);
void fwu_discard(void) {
    countdown_stop();                               // (the request is in img)
    if (img) ppool_free(img);
    img = NULL;
    have = false;
}

bool fwu_loaded(fw_info_t *out) {
    if (have && out) *out = info;
    return have;
}

static uint8_t PSRAM_VAR seen[MAX_BLOCKS / 8];       // (PSRAM: SRAM is scarce, and these are only for a check)
static uint8_t PSRAM_VAR blk[512];

#define FAIL(...) do { snprintf(err, n, __VA_ARGS__); goto bad; } while (0)

bool fwu_load_file(const char *path, fw_info_t *out, char *err, size_t n) {
    FIL f;
    bool open = false;
    fwu_discard();
    if (!psramctl_ready()) { snprintf(err, n, "the PSRAM isn't working"); return false; }
    if (f_open(&f, path, FA_READ) != FR_OK) { snprintf(err, n, "can't open %s", path); return false; }
    open = true;
    FSIZE_t fsize = f_size(&f);
    if (fsize == 0 || fsize % 512) FAIL("that isn't a .uf2 file (its size isn't a multiple of 512)");
    if (fsize / 512 > MAX_BLOCKS * 2) FAIL("it's too big for shred OS (%lu KB)", (unsigned long)(fsize / 1024));
    img = ppool_alloc(IMG_BYTES, PP_SYS);
    if (!img) FAIL("not enough free PSRAM for it (3 MB): close some programs and try again");
    ppool_label(img, "firmware update");
    memset(img, 0xFF, IMG_BYTES);
    memset(seen, 0, sizeof seen);
    memset(&info, 0, sizeof info);
    info.bootloader_same = true;

    uint32_t total = 0, count = 0, end = 0;
    bool first = false;
    for (FSIZE_t at = 0; at < fsize; at += 512) {
        UINT got = 0;
        if (f_read(&f, blk, 512, &got) != FR_OK || got != 512) FAIL("couldn't read the file");
        uint32_t w[8];
        memcpy(w, blk, sizeof w);
        uint32_t magic_end;
        memcpy(&magic_end, blk + 508, 4);
        uint32_t flags = w[2], addr = w[3], len = w[4], no = w[5], num = w[6], fam = w[7];
        if (w[0] != UF2_MAGIC0 || w[1] != UF2_MAGIC1 || magic_end != UF2_MAGIC_END) FAIL("block %lu isn't a UF2 block: not a .uf2 file, or it's damaged", (unsigned long)(at / 512));
        if (flags & UF2_FLAG_NOT_MAIN) continue;    // (comments and the like: not for flash)
        if (!(flags & UF2_FLAG_FAMILY) || (fam != FAMILY_RP2350_ARM_S && fam != FAMILY_ABSOLUTE))
            FAIL("it isn't firmware for the RP2350's Arm cores (family %08lX)", (unsigned long)fam);
        if (len != 256 || (addr & 255)) FAIL("block %lu isn't laid out as the build makes them", (unsigned long)no);
        if (!total) {
            total = num;
            if (!total || total > MAX_BLOCKS) FAIL("it has %lu blocks: more than shred OS's space holds", (unsigned long)total);
        }
        if (num != total || no >= total) FAIL("its blocks don't agree on how many there are: the file is damaged");
        if (seen[no / 8] & (1u << (no % 8))) FAIL("block %lu is in it twice: the file is damaged", (unsigned long)no);
        seen[no / 8] |= (uint8_t)(1u << (no % 8));
        count++;
        const uint8_t *data = blk + 32;
        if (addr >= BOOTLOADER_BASE && addr + 256 <= OS_BASE) {
            info.has_bootloader = true;
            memcpy(img + BOOT_OFF + (addr - BOOTLOADER_BASE), data, 256);
        } else if (addr >= OS_BASE && addr + 256 <= OS_END) {
            memcpy(img + (addr - OS_BASE), data, 256);
            if (addr == OS_BASE) first = true;
            if (addr + 256 > end) end = addr + 256;
        } else {
            FAIL("it writes to 0x%08lX, outside shred OS's space (0x%08lX-0x%08lX): it isn't a shred OS build "
                 "(Doom's, the NES emulator's, or one from before the bootloader?)", (unsigned long)addr,
                 (unsigned long)FLASH_XIP_BASE, (unsigned long)(OS_END - 1));
        }
        if ((count & 255) == 0) tight_loop_contents();
    }
    f_close(&f);
    open = false;
    if (count != total) FAIL("%lu of its %lu blocks are missing: the file is cut short or damaged", (unsigned long)(total - count), (unsigned long)total);
    if (!first || !fw_vectors_ok((uint32_t)(uintptr_t)img)) FAIL("it doesn't start like a shred OS built for 0x%08lX (a build from before the bootloader starts at 0x10000000: "
                                                         "load that kind over USB, in BOOTSEL mode)", (unsigned long)OS_BASE);
    info.size = end - OS_BASE;
    if (!find_ident(img, info.size, info.label, sizeof info.label)) FAIL("it doesn't say it's shred OS (no build identity in it)");
    info.crc = fw_crc32(0, img, info.size);
    if (info.has_bootloader) {                      // the same bootloader: the same version (padding may differ)
        char mine[24], theirs[24];
        bootloader_label(mine, sizeof mine);
        bootloader_label_at(img + BOOT_OFF, theirs, sizeof theirs);
        info.bootloader_same = !strcmp(mine, theirs);
    }
    info.blocks = total;
    have = true;
    if (out) *out = info;
    return true;
bad:
    if (open) f_close(&f);
    fwu_discard();
    return false;
}

// ---------------------------------------------------------------------------
// Installing, and rolling back: a request in PSRAM, then a restart
// ---------------------------------------------------------------------------

bool fwu_can_install(char *why, size_t n) {
    const fw_record_t *r = fw_record_current();
    if (!have) { snprintf(why, n, "no update has been checked yet"); return false; }
    if (r && r->state == REC_TRIAL) {
        snprintf(why, n, "this shred OS was just installed and hasn't checked in yet (it does after %lu seconds)",
                 (unsigned long)(CHECK_IN_AFTER_MS / 1000));
        return false;
    }
    if (doom_old_saves_pending()) {
        snprintf(why, n, "Doom's saved games from before are still in flash, where the rollback copy goes: "
                         "run 'doom export' first to copy them to the SD card");
        return false;
    }
    if (fw_crc32(0, img, info.size) != info.crc) { snprintf(why, n, "the copy in PSRAM has changed: check the file again"); return false; }
    return true;
}

static void __attribute__((noreturn)) restart_for(fw_request_t *q) {
    q->check = fw_crc32(0, q, (uint32_t)offsetof(fw_request_t, check));
    xip_cache_clean_all();                          // (the image and the request: into the PSRAM chip itself)
    uint32_t uncached = (uint32_t)(uintptr_t)q - PSRAM_CACHED + PSRAM_UNCACHED;
    stdio_flush();
    sleep_ms(100);
    save_and_disable_interrupts();
    watchdog_hw->scratch[3] = uncached;
    watchdog_hw->scratch[0] = BOOT_WORK_MAGIC;
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
}

static fw_request_t *pending;                       // made, waiting for restart_at
static int restart_left;                            // seconds still to count down

// A restart asked for 'later' counts down from RESTART_COUNTDOWN seconds on
// every console, so what was printed before it can be read; 'update cancel'
// (or Cancel in the app) stops it.
#define RESTART_COUNTDOWN   10
static void countdown_start(fw_request_t *q) {
    pending = q;
    restart_left = RESTART_COUNTDOWN;
    restart_at = time_us_64() + 1000000u;
    console_notify(ANSI_BOLD "Restarting in %d seconds" ANSI_RESET " ('update cancel' stops it)\n", RESTART_COUNTDOWN);
}
// Each second the countdown line is written again in place: the console has
// just cleared its prompt line (under the countdown) for the notice, so one
// line up is the countdown. (Another message in between gets overwritten by
// the next count; it was a second old by then.)
static void countdown_show(void) {
    if (restart_left > 0)
        console_notify("\x1b[A\r" ANSI_BOLD "Restarting in %d second%s" ANSI_RESET " ('update cancel' stops it)\x1b[K\n",
                       restart_left, restart_left == 1 ? "" : "s");
    else
        console_notify("\x1b[A\r" ANSI_BOLD "Restarting now." ANSI_RESET "\x1b[K\n");
}
static void countdown_stop(void) {
    if (!pending) return;
    pending = NULL;
    restart_at = 0;
    console_notify(ANSI_YELLOW "Restart cancelled: nothing was changed." ANSI_RESET "\n");
}
bool fwu_restart_pending(void) { return pending != NULL; }

static fw_request_t *request_area(void) {
    if (!img) { img = ppool_alloc(FLASH_SECTOR, PP_SYS); if (img) ppool_label(img, "firmware update"); }
    if (!img) return NULL;
    return (fw_request_t *)(img + (have ? REQ_OFF : 0));
}

bool fwu_install(int source, bool later, char *why, size_t n) {
    if (pending) { snprintf(why, n, "a restart is already counting down"); return false; }
    if (!fwu_can_install(why, n)) return false;
    fw_request_t *q = request_area();
    if (!q) { snprintf(why, n, "not enough free PSRAM"); return false; }
    memset(q, 0, sizeof *q);
    q->magic = FW_REQUEST_MAGIC;
    q->kind = FWQ_STAGE;
    q->addr = (uint32_t)(uintptr_t)img;
    q->size = info.size;
    q->crc = info.crc;
    q->source = (uint32_t)source;
#ifdef BOOT_HOST
    extern uint32_t host_os_size;                   // (bootloader/test)
    q->old_size = host_os_size;
#else
    extern char __flash_binary_end;
    q->old_size = (uint32_t)(uintptr_t)&__flash_binary_end - OS_BASE;
#endif
    snprintf(q->label, sizeof q->label, "%s", info.label);
    static const char *const from[] = { "", "console", "web page", "desktop" };
    seclog(SEC_FIRMWARE, "Installing shred OS %s (from the %s)", info.label, from[source >= 0 && source < 4 ? source : 0]);
    seclog_flush();
    console_notify(ANSI_BOLD "Installing shred OS %s: the board restarts, the bootloader puts it in place "
                   "(the LED blinks quickly for a while), and it starts. Don't switch off meanwhile." ANSI_RESET "\n", info.label);
    if (later) { countdown_start(q); return true; }
    restart_for(q);
}

bool fwu_rollback(bool later, char *why, size_t n) {
    if (pending) { snprintf(why, n, "a restart is already counting down"); return false; }
    const fw_rollback_t *h = (const fw_rollback_t *)ROLLBACK_BASE;
    if (!fw_rollback_ok(h) || fw_crc32(0, (const void *)ROLLBACK_IMAGE, h->size) != h->crc) {
        snprintf(why, n, "there's no rollback copy (one is kept from the first update on)");
        return false;
    }
    if (!psramctl_ready()) { snprintf(why, n, "the PSRAM isn't working"); return false; }
    fw_request_t *q = request_area();
    if (!q) { snprintf(why, n, "not enough free PSRAM"); return false; }
    memset(q, 0, sizeof *q);
    q->magic = FW_REQUEST_MAGIC;
    q->kind = FWQ_RESTORE;
    char l[64];
    fwu_rollback_label(l, sizeof l);
    seclog(SEC_FIRMWARE, "Rolling back to shred OS %s", l);
    seclog_flush();
    console_notify(ANSI_BOLD "Putting back shred OS %s: the board restarts." ANSI_RESET "\n", l);
    if (later) { countdown_start(q); return true; }
    restart_for(q);
}

// ---------------------------------------------------------------------------
// Checking in: the one record shred OS writes
// ---------------------------------------------------------------------------

typedef struct { uint32_t into; const uint8_t *page; bool erased; } rec_write_t;

// Is the page a record would go in still erased? Then writing it is just
// programming that page: about 1 ms with everything stopped, instead of 40+ ms
// for erasing the sector first (which USB devices and hubs don't survive).
static bool page_erased(uint32_t at) {
    const uint32_t *p = (const uint32_t *)at;
    for (uint32_t i = 0; i < 256 / 4; i++) if (p[i] != 0xFFFFFFFFu) return false;
    return true;
}
static uint8_t rec_page[256];                       // (SRAM: programmed from here while flash is busy)

#ifndef BOOT_HOST
// After a flash write the SDK sets flash reading up again with the boot ROM's
// saved setup, which isn't what shred OS was reading it with: code running
// from flash then ran slow (and the video interrupt fell behind). So the
// write is followed by putting back the exact setup from before: the ROM
// takes the flash out of continuous-read mode, the old settings go back with
// one read that sends the command (and the mode bits that start continuous
// reading again), and the old format follows. Checked by reading flash
// uncached and comparing; if it doesn't match, the SDK's setup stays.
typedef struct { uint32_t timing, rcmd, rfmt; } qmi_win_t;
static qmi_win_t xip_before, xip_sdk;               // (shown by 'update test write')
static int xip_result;                              // 1 put back, 0 SDK setup kept, -1 not tried
#define XIP_PROBES 8

static __force_inline void qmi_get(int w, qmi_win_t *q) { q->timing = qmi_hw->m[w].timing; q->rcmd = qmi_hw->m[w].rcmd; q->rfmt = qmi_hw->m[w].rfmt; }
static __force_inline void qmi_set(int w, const qmi_win_t *q) { qmi_hw->m[w].timing = q->timing; qmi_hw->m[w].rcmd = q->rcmd; qmi_hw->m[w].rfmt = q->rfmt; }
static __force_inline const volatile uint32_t *probe_addr(int i) {      // spread over the bootloader and shred OS
    return (const volatile uint32_t *)(XIP_NOCACHE_NOALLOC_BASE + (uint32_t)i * 0x10004u + 0x100u);
}

static void __no_inline_not_in_flash_func(write_record)(void *arg) {
    const rec_write_t *w = (const rec_write_t *)arg;
    if (w->into != REC_A && w->into != REC_B) return;           // the record's two sectors, nothing else
    uint32_t want[XIP_PROBES];
    qmi_win_t cs1;
    qmi_get(0, &xip_before);
    qmi_get(1, &cs1);
    for (int i = 0; i < XIP_PROBES; i++) want[i] = *probe_addr(i);

    if (!w->erased) flash_range_erase(w->into - FLASH_XIP_BASE, FLASH_SECTOR);   // (bootloader 1.1 leaves it erased)
    flash_range_program(w->into - FLASH_XIP_BASE, w->page, sizeof rec_page);

    qmi_get(0, &xip_sdk);
    xip_result = -1;
    if (xip_sdk.timing == xip_before.timing && xip_sdk.rcmd == xip_before.rcmd && xip_sdk.rfmt == xip_before.rfmt) return;
    rom_flash_exit_xip_fn exit_xip = (rom_flash_exit_xip_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_EXIT_XIP);
    rom_flash_flush_cache_fn flush = (rom_flash_flush_cache_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_FLUSH_CACHE);
    exit_xip();                                     // (also resets both windows to 03h reads)
    flush();
    qmi_win_t first = xip_before;
    first.rfmt |= QMI_M0_RFMT_PREFIX_LEN_BITS;      // send the command this once
    qmi_set(0, &first);
    (void)*probe_addr(0);
    qmi_set(0, &xip_before);
    qmi_set(1, &cs1);                               // PSRAM's window as it was
    bool same = true;
    for (int i = 0; i < XIP_PROBES; i++) if (*probe_addr(i) != want[i]) same = false;
    if (same) { xip_result = 1; return; }
    // Didn't read back right: return to the SDK's setup (as the write left it)
    exit_xip();
    flush();
    qmi_set(0, &xip_sdk);
    (void)*probe_addr(0);
    qmi_set(1, &cs1);
    xip_result = 0;
}
#else
static void write_record(void *arg) {
    const rec_write_t *w = (const rec_write_t *)arg;
    if (w->into != REC_A && w->into != REC_B) return;           // the record's two sectors, nothing else
    if (!w->erased) flash_range_erase(w->into - FLASH_XIP_BASE, FLASH_SECTOR);   // (bootloader 1.1 leaves it erased)
    flash_range_program(w->into - FLASH_XIP_BASE, w->page, sizeof rec_page);
}
#endif

// The flash write stops everything on core 0 with interrupts off for tens of
// milliseconds, so the HDMI output is switched off cleanly first and back on
// after (the monitor blanks for a second or two). Not while HDMI audio plays
// (it rides in the signal): then the check-in waits.
#ifndef BOOT_HOST
static bool video_pause(bool *paused) {
    *paused = false;
    if (!video_running() || !video_signal_on()) return true;    // nothing going out
    if (!video_signal(false)) return false;                       // HDMI audio playing: later
    *paused = true;
    return true;
}
static void video_resume(bool paused) { if (paused) video_signal(true); }
#else
static bool video_pause(bool *paused) { *paused = false; return true; }
static void video_resume(bool paused) { (void)paused; }
#endif

// -1: not now (try again shortly), 0: the write failed, 1: done or nothing to do
static int check_in(void) {
    const fw_record_t *cur = fw_record_current();
    if (!cur || cur->state != REC_TRIAL) return 1;
    if (fw_crc32(0, (const void *)OS_BASE, cur->size) != cur->crc) return 1;   // (not that image: the bootloader sorts it out)
    fw_record_t r = *cur;
    r.seq = cur->seq + 1;
    r.state = REC_CONFIRMED;
    r.check = fw_crc32(0, &r, (uint32_t)offsetof(fw_record_t, check));
    memset(rec_page, 0xFF, sizeof rec_page);
    memcpy(rec_page, &r, sizeof r);
    uint32_t into = cur == (const fw_record_t *)REC_A ? REC_B : REC_A;
    rec_write_t w = { into, rec_page, page_erased(into) };
    bool paused;
    if (!video_pause(&paused)) return -1;
    int rc = flash_safe_execute(write_record, &w, 2000);
    video_resume(paused);
    const fw_record_t *now = fw_record_current();
    bool ok = rc == PICO_OK && now && now->state == REC_CONFIRMED && now->seq == r.seq;
#ifndef BOOT_HOST
    if (xip_result == 0) console_notify(ANSI_YELLOW "Firmware update: flash reading couldn't be put back as it was after the check-in; restart when convenient." ANSI_RESET "\n");
#endif
    console_notify(ok ? ANSI_BGREEN "Firmware update: shred OS %s is installed and checked in." ANSI_RESET "\n"
                      : ANSI_YELLOW "Firmware update: couldn't note that shred OS %s started well (it tries again at the next start)." ANSI_RESET "\n",
                   r.label);
    return ok ? 1 : 0;
}

#ifdef BOOT_HOST
void fwu_host_reset(void) { img = NULL; have = false; restart_at = 0; pending = NULL; checked_in = false; check_at = (uint64_t)CHECK_IN_AFTER_MS * 1000u; }   // (a pretend restart: bootloader/test)
#endif

void fwu_poll(void) {
    uint64_t now = time_us_64();
    if (!checked_in && now >= check_at) {
        if (check_in() < 0) check_at = now + 5000000u;          // HDMI audio playing: again in 5 s
        else checked_in = true;
    }
    if (restart_at && now >= restart_at && pending) {
        restart_left--;
        countdown_show();
        if (restart_left > 0) restart_at += 1000000u;
        else { restart_at = 0; restart_for(pending); }
    }
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

static const char *why_text(uint32_t why) {
    switch (why) {
        case FWR_STAGING_BAD:  return "the image didn't check out in flash";
        case FWR_COPY_BAD:     return "a copy didn't check out";
        case FWR_TRIAL_FAILED: return "the new version didn't start properly 3 times";
        case FWR_ASKED:        return "asked for";
        case FWR_OS_BAD:       return "shred OS wasn't whole";
        default:               return "";
    }
}

const char *fwu_state_text(void) {
    static char t[120];
    const fw_record_t *r = fw_record_current();
    if (!r) return "no update yet";
    switch (r->state) {
        case REC_NONE:      return "no update under way";
        case REC_STAGED: case REC_BACKED_UP: return "being installed";
        case REC_TRIAL:     snprintf(t, sizeof t, "new: checking in (start %lu of %d)", (unsigned long)r->tries, TRIAL_TRIES); return t;
        case REC_CONFIRMED: snprintf(t, sizeof t, "updated to %s, checked in", r->label); return t;
        case REC_RESTORE:   return "being rolled back";
        case REC_RESTORED:  snprintf(t, sizeof t, "rolled back (%s)", why_text(r->why)); return t;
        case REC_FAILED:    snprintf(t, sizeof t, "the last update didn't go in (%s): nothing changed", why_text(r->why)); return t;
        default:            return "?";
    }
}

static void json_str(char *out, int *k, int n, const char *s) {
    *k += snprintf(out + *k, (size_t)(n - *k), "\"");
    for (; *s && *k < n - 8; s++) {
        if (*s == '"' || *s == '\\') *k += snprintf(out + *k, (size_t)(n - *k), "\\%c", *s);
        else if ((unsigned char)*s >= 32) out[(*k)++] = *s;
    }
    *k += snprintf(out + *k, (size_t)(n - *k), "\"");
}

int fwu_status_json(char *out, int n) {
    int k = 0;
    char rb[64], bl[24], why[200];
    bool has_rb = fwu_rollback_label(rb, sizeof rb);
    bootloader_label(bl, sizeof bl);
    const fw_record_t *r = fw_record_current();
    k += snprintf(out + k, (size_t)(n - k), "{\"running\":");
    json_str(out, &k, n, fwu_running_label());
    k += snprintf(out + k, (size_t)(n - k), ",\"bootloader\":");
    json_str(out, &k, n, bl);
    k += snprintf(out + k, (size_t)(n - k), ",\"state\":");
    json_str(out, &k, n, fwu_state_text());
    k += snprintf(out + k, (size_t)(n - k), ",\"trial\":%s,\"rollback\":", r && r->state == REC_TRIAL ? "true" : "false");
    if (has_rb) json_str(out, &k, n, rb); else k += snprintf(out + k, (size_t)(n - k), "null");
    k += snprintf(out + k, (size_t)(n - k), ",\"oldDoomSaves\":%s,\"loaded\":", doom_old_saves_pending() ? "true" : "false");
    if (have) {
        k += snprintf(out + k, (size_t)(n - k), "{\"label\":");
        json_str(out, &k, n, info.label);
        k += snprintf(out + k, (size_t)(n - k), ",\"size\":%lu,\"bootloader\":%s,\"bootloaderSame\":%s}",
                      (unsigned long)info.size, info.has_bootloader ? "true" : "false", info.bootloader_same ? "true" : "false");
    } else k += snprintf(out + k, (size_t)(n - k), "null");
    bool can = fwu_can_install(why, sizeof why);
    k += snprintf(out + k, (size_t)(n - k), ",\"canInstall\":%s,\"why\":", can ? "true" : "false");
    json_str(out, &k, n, can ? "" : why);
    // up: ms since this start (the page sees a restart by it going down);
    // restartIn: seconds left of a restart's countdown (0: none)
    k += snprintf(out + k, (size_t)(n - k), ",\"up\":%lu,\"restartIn\":%d}",
                  (unsigned long)(time_us_64() / 1000u), pending ? (restart_left > 0 ? restart_left : 1) : 0);
    return k < n ? k : n - 1;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_info(const fw_info_t *i) {
    printf("Image       : shred OS %s\n", i->label);
    printf("Size        : %lu KB of %lu KB (CRC %08lX, %lu blocks)\n", (unsigned long)(i->size / 1024),
           (unsigned long)(OS_MAX / 1024), (unsigned long)i->crc, (unsigned long)i->blocks);
    if (i->has_bootloader && !i->bootloader_same)
        printf(ANSI_YELLOW "Bootloader  : this build has a different one; an update leaves the installed one as it is "
               "(load the .uf2 over USB, in BOOTSEL mode, to change it)" ANSI_RESET "\n");
}

static void print_status(void) {
    char rb[64], bl[24];
    bootloader_label(bl, sizeof bl);
    printf("Running     : shred OS %s\n", fwu_running_label());
    printf("Bootloader  : %s\n", bl);
    printf("Update      : %s\n", fwu_state_text());
    printf("Rollback    : %s\n", fwu_rollback_label(rb, sizeof rb) ? rb : "none yet");
    fw_info_t i;
    if (fwu_loaded(&i)) { printf("Checked     : (ready: 'update install')\n"); print_info(&i); }
    if (doom_old_saves_pending()) printf(ANSI_YELLOW "Note        : Doom's old saved games are still in flash: 'doom export' first" ANSI_RESET "\n");
}

#ifndef BOOT_HOST
// 'update test wait|write': the check-in's pause on its own, to find what loses
// the HDMI picture. wait: interrupts off for 100 ms (as a flash write does)
// without touching the flash; write: write the current record again (the next
// sequence number, same state: changes nothing about the update).
static void __not_in_flash_func(busy_100ms)(void *arg) {
    (void)arg;
    uint32_t t0 = timer_hw->timerawl;
    while (timer_hw->timerawl - t0 < 100000u) tight_loop_contents();
}

static void update_test(const char *what) {
    bool write = !strcmp(what, "write");
    if (!write && strcmp(what, "wait")) { printf("Usage: update test wait|write\n"); return; }
    rec_write_t w = { 0, NULL, false };
    if (write) {
        const fw_record_t *cur = fw_record_current();
        if (!cur) { printf("No update record to write again.\n"); return; }
        fw_record_t r = *cur;
        r.seq = cur->seq + 1;
        r.check = fw_crc32(0, &r, (uint32_t)offsetof(fw_record_t, check));
        memset(rec_page, 0xFF, sizeof rec_page);
        memcpy(rec_page, &r, sizeof r);
        w.into = cur == (const fw_record_t *)REC_A ? REC_B : REC_A;
        w.page = rec_page;
        w.erased = page_erased(w.into);
        if (!w.erased) {
            printf("The spare record page isn't erased, so this write would need a 40+ ms erase\n"
                   "(USB hubs and keyboards don't ride through that). Not done. The bootloader\n"
                   "leaves it erased when it writes the next record (an update or a rollback).\n");
            return;
        }
    }
    printf("Before:\n");
    video_diag();
    bool paused;
    if (!video_pause(&paused)) { printf("Not while HDMI audio is playing.\n"); return; }
    uint64_t t0 = time_us_64();
    int rc = flash_safe_execute(write ? write_record : busy_100ms, write ? (void *)&w : NULL, 2000);
    uint32_t us = (uint32_t)(time_us_64() - t0);
    video_resume(paused);
    printf("%s: result %d, %lu us with everything stopped (video %s)\n",
           write ? (w.erased ? "Record written again (into an erased page)" : "Record written again (sector erased first)") : "Waited",
           rc, (unsigned long)us, paused ? "switched off and on" : "left alone");
    if (write) {
        printf("Flash reading before: timing %08lX rcmd %08lX rfmt %08lX\n", (unsigned long)xip_before.timing,
               (unsigned long)xip_before.rcmd, (unsigned long)xip_before.rfmt);
        printf("SDK left it:          timing %08lX rcmd %08lX rfmt %08lX\n", (unsigned long)xip_sdk.timing,
               (unsigned long)xip_sdk.rcmd, (unsigned long)xip_sdk.rfmt);
        printf("%s\n", xip_result > 0 ? "Put back as before (checked)." : xip_result == 0
               ? "Couldn't put it back (didn't read back right): the SDK's setup stays." : "Same as before: nothing to put back.");
    }
    sleep_ms(1500);
    printf("1.5 s after:\n");
    video_diag();
}
#endif

bool fwupdate_handle(const char *line) {
    if (strncmp(line, "update", 6) != 0 || (line[6] != '\0' && line[6] != ' ')) return false;
    const char *a = line + 6;
    while (*a == ' ') a++;
    char err[240];
    if (!*a || !strcmp(a, "status")) { print_status(); return true; }
    if (!strcmp(a, "/?") || !strcmp(a, "help")) {
        printf("Usage: update                 what's running, the last update, the rollback copy\n");
        printf("       update FILE.UF2        check a new shred OS (from the SD card or \\thumbN)\n");
        printf("       update install [FILE]  install the one checked (or check FILE first): the board restarts\n");
        printf("       update rollback        put back the shred OS from before the last update\n");
        printf("       update cancel          stop a restart that's counting down, or forget the one checked\n");
        return true;
    }
#ifndef BOOT_HOST
    if (!strncmp(a, "test", 4) && (a[4] == ' ' || !a[4])) { a += 4; while (*a == ' ') a++; update_test(a); return true; }
#endif
    if (!strcmp(a, "cancel")) {
        if (pending) { countdown_stop(); return true; }     // (the checked file stays)
        fwu_discard(); printf("Forgotten.\n"); return true;
    }
    if (!strcmp(a, "rollback")) {
        if (pending) { printf("A restart is already counting down ('update cancel' stops it).\n"); return true; }
        if (!fwu_rollback(true, err, sizeof err)) printf(ANSI_YELLOW "Can't roll back: %s." ANSI_RESET "\n", err);
        return true;
    }
    bool install = !strncmp(a, "install", 7) && (a[7] == '\0' || a[7] == ' ');
    if (install) { a += 7; while (*a == ' ') a++; }
    if (*a) {
        fw_info_t i;
        printf("Checking %s...\n", a);
        if (!fwu_load_file(a, &i, err, sizeof err)) { printf(ANSI_RED "Not usable: %s." ANSI_RESET "\n", err); return true; }
        print_info(&i);
        if (!install) {
            if (!strcmp(i.label, fwu_running_label())) printf("(That's the version running now.)\n");
            if (fwu_can_install(err, sizeof err)) printf(ANSI_BGREEN "It checks out." ANSI_RESET " 'update install' installs it (the board restarts).\n");
            else printf(ANSI_YELLOW "It checks out, but it can't be installed yet: %s." ANSI_RESET "\n", err);
            return true;
        }
    } else if (!have) { printf("Check a file first: update FILE.UF2\n"); return true; }
    if (pending) { printf("A restart is already counting down ('update cancel' stops it).\n"); return true; }
    if (!fwu_install(FWSRC_CONSOLE, true, err, sizeof err)) printf(ANSI_YELLOW "Can't install: %s." ANSI_RESET "\n", err);
    return true;
}
