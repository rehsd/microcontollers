// USB thumb drives: TinyUSB's mass storage driver on core 1, FatFs drives 1
// and 2 on core 0. See usbdisk.h.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include "ppool.h"
#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "tusb.h"
#include "ff.h"
#include "diskio.h"
#include "console.h"
#include "fs.h"
#include "usbdisk.h"
#include "usbhost.h"
#include "psramctl.h"

#define IO_WAIT_MS      20000           // a transfer that takes longer than this: the stick is in trouble
#define MAX_PIECE       32              // sectors in one request (16 KB)

enum { S_EMPTY, S_ARRIVED, S_MOUNTED, S_EJECTED, S_FAILED };       // a slot's state (core 0 acts on these)
enum { P_IDLE, P_PENDING, P_BUSY, P_DONE };                         // a request's phase

typedef struct {
    // core 1 (the USB side)
    volatile bool     present;          // a stick is in it, ready (tuh_msc_mount_cb .. umount)
    volatile uint8_t  dev;
    volatile uint32_t blocks, bsize;
    volatile uint32_t arrivals;         // counts arrivals, so core 0 sees a quick unplug-replug
    uint16_t vid, pid;
    // core 0 (the FatFs side)
    uint8_t  state;
    uint32_t seen_arrivals;
    // a request: core 0 fills it in and sets phase PENDING; core 1 starts it
    // (BUSY) and finishes it (DONE); core 0 takes the result (IDLE)
    volatile uint8_t  phase;
    volatile bool     write, ok;
    volatile uint32_t lba;
    volatile uint16_t count;
    void *volatile    buf;
} slot_t;

static slot_t slots[USBDISK_SLOTS];
static FATFS fatfs_usb[USBDISK_SLOTS];

static const char *const drive_id[USBDISK_SLOTS] = { "1:", "2:" };

// ---------------------------------------------------------------------------
// Core 1: TinyUSB
// ---------------------------------------------------------------------------

static slot_t *slot_of(uint8_t dev) {
    for (int i = 0; i < USBDISK_SLOTS; i++) if (slots[i].present && slots[i].dev == dev) return &slots[i];
    return NULL;
}

int usbdisk_slot_of_dev(uint8_t dev) {
    for (int i = 0; i < USBDISK_SLOTS; i++) if (slots[i].present && slots[i].dev == dev) return i + 1;
    return 0;
}

void tuh_msc_mount_cb(uint8_t dev) {
    for (int i = 0; i < USBDISK_SLOTS; i++) {
        slot_t *s = &slots[i];
        if (s->present) continue;
        s->dev = dev;
        s->blocks = tuh_msc_get_block_count(dev, 0);
        s->bsize = tuh_msc_get_block_size(dev, 0);
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(dev, &vid, &pid);
        s->vid = vid;
        s->pid = pid;
        __dmb();
        s->present = true;
        s->arrivals++;
        return;
    }
    printf(ANSI_YELLOW "USB drive: only %d at a time; this one is left alone" ANSI_RESET "\n", USBDISK_SLOTS);
}

void tuh_msc_umount_cb(uint8_t dev) {
    slot_t *s = slot_of(dev);
    if (!s) return;
    s->present = false;
    if (s->phase == P_PENDING || s->phase == P_BUSY) {     // a transfer it was doing fails
        s->ok = false;
        __dmb();
        s->phase = P_DONE;
    }
}

static bool io_done(uint8_t dev, tuh_msc_complete_data_t const *cb) {
    slot_t *s = &slots[cb->user_arg];
    if (s->phase != P_BUSY || s->dev != dev) return true;
    s->ok = cb->csw->status == 0;
    __dmb();
    s->phase = P_DONE;
    return true;
}

void usbdisk_task(void) {
    // While a device is being set up, start nothing: setting up a device
    // during thumb drive traffic can fail (seen with a second stick at
    // start-up, while the first was being mounted), and a device that fails
    // isn't tried again until it's plugged in again
    if (!usbhost_bus_quiet()) return;
    for (int i = 0; i < USBDISK_SLOTS; i++) {
        slot_t *s = &slots[i];
        if (s->phase != P_PENDING) continue;
        __dmb();
        if (!s->present) { s->ok = false; s->phase = P_DONE; continue; }
        if (!tuh_msc_ready(s->dev)) continue;                // (the last command is still finishing)
        s->phase = P_BUSY;
        bool started = s->write
            ? tuh_msc_write10(s->dev, 0, s->buf, s->lba, s->count, io_done, (uintptr_t)i)
            : tuh_msc_read10(s->dev, 0, s->buf, s->lba, s->count, io_done, (uintptr_t)i);
        if (!started) s->phase = P_PENDING;                  // try again next time round
    }
}

// ---------------------------------------------------------------------------
// Core 0: FatFs's disk functions for drives 1 and 2
// ---------------------------------------------------------------------------

static bool usable(int slot) {
    return slot >= 0 && slot < USBDISK_SLOTS && slots[slot].present && slots[slot].bsize == 512;
}

int usbdisk_status(int slot) {
    if (slot < 0 || slot >= USBDISK_SLOTS || !slots[slot].present) return STA_NOINIT | STA_NODISK;
    if (slots[slot].bsize != 512) return STA_NOINIT;
    return 0;
}

uint32_t usbdisk_sectors(int slot) { return usable(slot) ? slots[slot].blocks : 0; }

// For the video check's warning: what the drive reads were doing meanwhile
static uint32_t diag_reads, diag_longest_us, diag_irqoff, diag_irqoff_from;

void usbdisk_diag(char *out, int n) {
    snprintf(out, (size_t)n, "drive reads %lu, longest %lu ms, with interrupts off %lu%s",
             (unsigned long)diag_reads, (unsigned long)(diag_longest_us / 1000), (unsigned long)diag_irqoff,
             diag_irqoff ? "" : "");
    if (diag_irqoff) {
        size_t k = strlen(out);
        snprintf(out + k, (size_t)n - k, " (called from %08lX)", (unsigned long)diag_irqoff_from);
    }
    diag_reads = diag_longest_us = diag_irqoff = 0;
}

// Hand a piece to core 1 (start) and wait for it (finish)
static uint64_t t_start[USBDISK_SLOTS];

static void start(int slot, bool write, uint8_t *buf, uint32_t lba, unsigned count) {
    slot_t *s = &slots[slot];
    uint32_t primask;
    __asm volatile ("mrs %0, primask" : "=r"(primask));
    if (primask & 1) { diag_irqoff++; diag_irqoff_from = (uint32_t)(uintptr_t)__builtin_return_address(0); }
    diag_reads++;
    t_start[slot] = time_us_64();
    s->write = write;
    s->buf = buf;
    s->lba = lba;
    s->count = (uint16_t)count;
    s->ok = false;
    __dmb();
    s->phase = P_PENDING;
}

static bool __attribute__((noinline)) finish(int slot) {
    slot_t *s = &slots[slot];
    absolute_time_t limit = make_timeout_time_ms(IO_WAIT_MS);
    while (s->phase != P_DONE) {
        if (time_reached(limit) || (!s->present && s->phase != P_BUSY)) {
            // The stick has stopped answering: give up on it until it's plugged in again
            if (s->phase == P_PENDING) s->phase = P_IDLE;   // (not started: don't let it start later)
            s->state = S_FAILED;
            return false;
        }
        tight_loop_contents();
    }
    __dmb();
    bool ok = s->ok;
    s->phase = P_IDLE;
    uint32_t took = (uint32_t)(time_us_64() - t_start[slot]);
    if (took > diag_longest_us) diag_longest_us = took;
    return ok;
}

static bool transfer(int slot, bool write, uint8_t *buf, uint32_t lba, unsigned count) {
    start(slot, write, buf, lba, count);
    return finish(slot);
}

// Write-behind: a write is copied here and handed to core 1, and FatFs goes
// on (reading the SD card for the next piece, say) while it goes to the
// stick. The next read or write, a sync, and letting go of the stick all
// wait for it first; a write that failed fails whatever comes next.
static uint8_t __uninitialized_psram("usbwb") wb_buf[USBDISK_SLOTS][MAX_PIECE * 512];
static bool wb_on[USBDISK_SLOTS], wb_failed[USBDISK_SLOTS];

static bool wb_wait(int slot) {
    if (wb_on[slot]) {
        wb_on[slot] = false;
        if (!finish(slot)) wb_failed[slot] = true;
    }
    return !wb_failed[slot];
}

bool usbdisk_sync(int slot) {
    return slot < 0 || slot >= USBDISK_SLOTS || wb_wait(slot);
}

static int io(int slot, bool write, uint8_t *buf, uint32_t sector, unsigned count) {
    if (!usable(slot) || slots[slot].state == S_FAILED) return RES_NOTRDY;
    if ((uint64_t)sector + count > slots[slot].blocks) return RES_PARERR;
    if (!wb_wait(slot)) return RES_ERROR;
    while (count) {
        unsigned n = count < MAX_PIECE ? count : MAX_PIECE;
        if (write) {                                    // copied, started, and not waited for
            if (!wb_wait(slot)) return RES_ERROR;
            memcpy(wb_buf[slot], buf, n * 512u);
            start(slot, true, wb_buf[slot], sector, n);
            wb_on[slot] = true;
        } else if (!transfer(slot, false, buf, sector, n)) return RES_ERROR;
        buf += n * 512u;
        sector += n;
        count -= n;
    }
    return RES_OK;
}

int usbdisk_read(int slot, uint8_t *buf, uint32_t sector, unsigned count) { return io(slot, false, buf, sector, count); }
static uint32_t writes[USBDISK_SLOTS];                 // (the free space count starts over after a write)

int usbdisk_write(int slot, const uint8_t *buf, uint32_t sector, unsigned count) {
    if (slot >= 0 && slot < USBDISK_SLOTS) writes[slot]++;
    return io(slot, true, (uint8_t *)buf, sector, count);
}

// FatFs asks (ff.c, FF_STR_VOLUME_ID 3) whether \thumbN is there, to list it
// in the SD card's top folder
int ff_vdrive_present(int vol) {
    int slot = vol - 1;
    return slot >= 0 && slot < USBDISK_SLOTS && slots[slot].state == S_MOUNTED && slots[slot].present;
}

// ---------------------------------------------------------------------------
// Core 0: mounting and letting go
// ---------------------------------------------------------------------------

static void size_text(char *out, size_t n, uint64_t bytes) {
    if (bytes >= (1ull << 30)) snprintf(out, n, "%.1f GB", (double)bytes / (double)(1ull << 30));
    else snprintf(out, n, "%lu MB", (unsigned long)(bytes >> 20));
}

static const char *fs_kind(BYTE t) { return t == FS_EXFAT ? "exFAT" : t == FS_FAT32 ? "FAT32" : t == FS_FAT16 ? "FAT16" : "FAT12"; }

static void let_go(int i, const char *why) {
    slot_t *s = &slots[i];
    if (s->state == S_MOUNTED || s->state == S_FAILED) {
        usbdisk_sync(i);
        f_mount(NULL, drive_id[i], 0);
        fs_drive_gone(i + 1);                           // the current folder was on it: back to the SD card
    }
    if (why) printf(ANSI_YELLOW "USB drive \\thumb%d %s" ANSI_RESET "\n", i + 1, why);
}

// ---------------------------------------------------------------------------
// Core 0: counting a stick's free space in the background. When a stick's
// FAT32 FSInfo doesn't have the count (or it's exFAT), FatFs works it out by
// reading the whole FAT (or the exFAT bitmap) the first time anything asks
// (Files, 'vol', 'dir'), and over this USB host that takes seconds. So right
// after a stick is mounted it's done here a couple of sectors at a time, as
// FatFs would, and handed to FatFs, which then knows it.
// ---------------------------------------------------------------------------

#define COUNT_SECTORS   2               // a step: two sectors (about 20 ms over USB)
#define COUNT_EVERY_MS  40              // and then a pause, so everything else carries on
#define COUNT_AFTER_S   20              // not in start-up's first seconds: with HTTPS, SSH and
                                        // the HDMI switch also busy, the video lost its place

static struct {
    bool on;
    int slot;
    LBA_t sect;
    DWORD left, nfree;
    uint32_t writes;
    absolute_time_t next;
    uint8_t buf[COUNT_SECTORS * 512];
} cnt;

static void count_start(int i) {
    FATFS *fs = &fatfs_usb[i];
    if (fs->fs_type != FS_FAT32 && fs->fs_type != FS_FAT16 && fs->fs_type != FS_EXFAT) return;   // (FAT12: small, quick)
    if (fs->free_clst <= fs->n_fatent - 2) return;          // FSInfo had it
    cnt.on = true;
    cnt.slot = i;
    cnt.nfree = 0;
    cnt.writes = writes[i];
    if (fs->fs_type == FS_EXFAT) { cnt.sect = fs->bitbase; cnt.left = fs->n_fatent - 2; }      // bits
    else { cnt.sect = fs->fatbase; cnt.left = fs->n_fatent; }                                    // entries
    cnt.next = make_timeout_time_ms(200);                   // (let the "connected" message out first)
}

static bool count_tried[USBDISK_SLOTS];

// Is \thumbN's free space still being counted (Files waits for it rather than counting too)
bool usbdisk_free_pending(int n) {
    int i = n - 1;
    if (i < 0 || i >= USBDISK_SLOTS) return false;
    return (cnt.on && cnt.slot == i) || (slots[i].state == S_MOUNTED && !count_tried[i]);
}

static void count_step(void) {
    if (time_us_64() < COUNT_AFTER_S * 1000000ull) return;  // start-up settles first
    if (!cnt.on) {                                          // the next stick waiting for its count
        for (int i = 0; i < USBDISK_SLOTS; i++)
            if (slots[i].state == S_MOUNTED && !count_tried[i]) { count_tried[i] = true; count_start(i); break; }
    }
    if (!cnt.on || !time_reached(cnt.next)) return;
    int i = cnt.slot;
    FATFS *fs = &fatfs_usb[i];
    if (slots[i].state != S_MOUNTED || !slots[i].present || !fs->fs_type) { cnt.on = false; return; }   // gone
    if (fs->free_clst <= fs->n_fatent - 2) { cnt.on = false; return; }      // FatFs counted it meanwhile ('vol')
    if (writes[i] != cnt.writes || fs->wflag) { count_start(i); return; }   // written to: start over
    if (usbdisk_read(i, cnt.buf, (uint32_t)cnt.sect, COUNT_SECTORS) != RES_OK) { cnt.on = false; return; }
    cnt.sect += COUNT_SECTORS;
    for (int k = 0; k < COUNT_SECTORS * 512 && cnt.left; ) {
        if (fs->fs_type == FS_EXFAT) {
            uint8_t bm = (uint8_t)~cnt.buf[k++];
            for (int b = 0; b < 8 && cnt.left; b++, cnt.left--) { cnt.nfree += bm & 1; bm >>= 1; }
        } else if (fs->fs_type == FS_FAT16) {
            if ((cnt.buf[k] | cnt.buf[k + 1] << 8) == 0) cnt.nfree++;
            k += 2;
            cnt.left--;
        } else {
            uint32_t e = (uint32_t)cnt.buf[k] | (uint32_t)cnt.buf[k + 1] << 8 | (uint32_t)cnt.buf[k + 2] << 16 | (uint32_t)cnt.buf[k + 3] << 24;
            if ((e & 0x0FFFFFFF) == 0) cnt.nfree++;
            k += 4;
            cnt.left--;
        }
    }
    if (!cnt.left) {
        fs->free_clst = cnt.nfree;                          // as f_getfree() would leave it
        fs->fsi_flag |= 1;
        cnt.on = false;
        usb_note("\\thumb%d: free space counted\n", i + 1);
        return;
    }
    cnt.next = make_timeout_time_ms(COUNT_EVERY_MS);
}

void usbdisk_fs_task(void) {
    count_step();
    for (int i = 0; i < USBDISK_SLOTS; i++) {
        slot_t *s = &slots[i];
        bool present = s->present;
        __dmb();
        if (!present) {
            if (s->state != S_EMPTY) {
                bool was_mounted = s->state == S_MOUNTED;
                let_go(i, was_mounted ? "removed (next time, 'eject' it first)"
                                      : s->state == S_EJECTED ? "removed" : NULL);
                s->state = S_EMPTY;
            }
            continue;
        }
        if (s->arrivals != s->seen_arrivals) {          // a stick has arrived (maybe a replug)
            if (s->state != S_EMPTY) let_go(i, NULL);
            s->seen_arrivals = s->arrivals;
            s->state = S_ARRIVED;
            s->phase = P_IDLE;
            char size[16];
            size_text(size, sizeof size, (uint64_t)s->blocks * s->bsize);
            if (s->bsize != 512) {
                printf(ANSI_YELLOW "USB drive %04X:%04X (%s): %lu-byte sectors aren't supported (only 512)" ANSI_RESET "\n",
                       s->vid, s->pid, size, (unsigned long)s->bsize);
                s->state = S_FAILED;
                continue;
            }
            FRESULT r = f_mount(&fatfs_usb[i], drive_id[i], 1);
            if (r != FR_OK) {
                printf(ANSI_YELLOW "USB drive %04X:%04X (%s): %s" ANSI_RESET "\n", s->vid, s->pid, size,
                       r == FR_NO_FILESYSTEM ? "not FAT, FAT32 or exFAT (format it on a PC)" : "couldn't be read");
                usbdisk_sync(i);
                f_mount(NULL, drive_id[i], 0);
                s->state = S_FAILED;
                continue;
            }
            char label[24] = "";
            char path[12];
            snprintf(path, sizeof path, "\\thumb%d", i + 1);
            f_getlabel(drive_id[i], label, NULL);
            s->state = S_MOUNTED;
            wb_failed[i] = wb_on[i] = false;
            usb_note("\\thumb%d mounted (device %u)\n", i + 1, s->dev);
            count_tried[i] = false;                         // its free space: counted in the background
            printf(ANSI_BGREEN "USB drive connected" ANSI_RESET ": %s, %s %s%s%s%s\n", path, size,
                   fs_kind(fatfs_usb[i].fs_type), label[0] ? " '" : "", label, label[0] ? "'" : "");
        }
    }
}

// ---------------------------------------------------------------------------
// Core 0: 'format thumbN' (never the SD card)
// ---------------------------------------------------------------------------

#define FORMAT_WORK     (32 * 1024)             // f_mkfs's buffer: bigger writes the empty tables faster
static uint8_t *format_work;                    // (from the PSRAM pool while formatting)

static bool format_confirm(const char *question) {
    if (console_current_session() < 0) return false;   // (no one to answer: a scheduled task, start-up)
    fflush(stdout);
    console_raw_write(question, (int)strlen(question));
    console_raw_write(" (y/n)? ", 8);
    int c;
    do { c = console_raw_getc(-1); } while (c != 'y' && c != 'Y' && c != 'n' && c != 'N' && c != 3 && c != '\r');
    bool yes = (c == 'y' || c == 'Y');
    console_raw_write(yes ? "y\r\n" : "n\r\n", 3);
    return yes;
}

static void format_usage(void) {
    printf("Usage: format thumbN [/fs:fat32|/fs:exfat] [/v:LABEL]\n");
    printf("  Erases a USB thumb drive: FAT32 up to 32 GB, exFAT above (or as /fs:\n");
    printf("  says), with the label LABEL (up to 11 letters). The SD card can't be\n");
    printf("  formatted here.\n");
}

static void cmd_format(const char *a) {
    int which = 0, want = 0;                        // want: 0 by size, 1 FAT32, 2 exFAT
    char label[12] = "";
    char tok[32];
    while (*a) {
        while (*a == ' ') a++;
        if (!*a) break;
        int n = 0;
        if (*a == '"') {                            // /v:"MY STICK" is one word
            a++;
            while (*a && *a != '"' && n < (int)sizeof tok - 1) tok[n++] = *a++;
            if (*a == '"') a++;
        } else {
            while (*a && *a != ' ' && n < (int)sizeof tok - 1) {
                if (*a == '"') { a++; while (*a && *a != '"' && n < (int)sizeof tok - 1) tok[n++] = *a++; if (*a == '"') a++; continue; }
                tok[n++] = *a++;
            }
        }
        tok[n] = '\0';
        const char *t = tok;
        while (*t == '\\' || *t == '/') {           // \thumb1 or /thumb1 (but not a /switch)
            if (*t == '/' && (t[1] | 0x20) != 't') break;
            t++;
        }
        if (strncasecmp(t, "/fs:", 4) == 0) {
            if (strcasecmp(t + 4, "fat32") == 0) want = 1;
            else if (strcasecmp(t + 4, "exfat") == 0) want = 2;
            else { format_usage(); return; }
        } else if (strncasecmp(t, "/v:", 3) == 0) {
            if (strlen(t + 3) > 11) { printf(ANSI_RED "format: a label is at most 11 letters" ANSI_RESET "\n"); return; }
            strcpy(label, t + 3);
        } else if (strncasecmp(t, "thumb", 5) == 0 && t[5] >= '1' && t[5] <= '0' + USBDISK_SLOTS &&
                   (!t[6] || ((t[6] == '\\' || t[6] == '/') && !t[7]))) {
            which = t[5] - '0';
        } else {
            printf(ANSI_RED "format: only a USB thumb drive (thumb1, thumb2) can be formatted;" ANSI_RESET "\n");
            printf(ANSI_RED "        never the SD card" ANSI_RESET "\n");
            return;
        }
    }
    if (!which) { format_usage(); return; }
    int i = which - 1;
    slot_t *s = &slots[i];
    if (!s->present) { printf("format: no USB drive in \\thumb%d\n", which); return; }
    if (s->bsize != 512) { printf(ANSI_RED "format: this drive has %lu-byte sectors; only 512 work here" ANSI_RESET "\n", (unsigned long)s->bsize); return; }
    if (!psramctl_ready()) { printf(ANSI_RED "format: needs the PSRAM" ANSI_RESET "\n"); return; }

    uint64_t bytes = (uint64_t)s->blocks * 512u;
    bool exfat = want ? want == 2 : bytes > (32ull << 30);
    // Cluster size: big ones keep the FAT small, which is what takes the time
    // at 60 KB/s (4 KB clusters on a 4 GB stick: an 8 MB FAT, two minutes)
    DWORD au = 0;
    if (exfat) au = bytes >= (32ull << 30) ? 128 * 1024 : 32 * 1024;
    else if (bytes / (32 * 1024) >= 70000) au = 32 * 1024;      // FAT32 needs 65525 clusters at least
    MKFS_PARM opt = { (BYTE)(exfat ? FM_EXFAT : (FM_FAT | FM_FAT32)), 2, 0, 0, au };

    char size[16], now[48] = "";
    size_text(size, sizeof size, bytes);
    if (s->state == S_MOUNTED) {
        char old[24] = "";
        f_getlabel(drive_id[i], old, NULL);
        snprintf(now, sizeof now, ", now %s%s%s%s", fs_kind(fatfs_usb[i].fs_type),
                 old[0] ? " '" : "", old, old[0] ? "'" : "");
    }
    printf("\\thumb%d: %04X:%04X, %s%s\n", which, s->vid, s->pid, size, now);
    char q[96];
    snprintf(q, sizeof q, "Erase everything on it and format it as %s%s%s%s", exfat ? "exFAT" : "FAT32",
             label[0] ? " '" : "", label, label[0] ? "'" : "");
    if (!format_confirm(q)) return;

    if (s->state == S_MOUNTED) {
        usbdisk_sync(i);
        f_mount(NULL, drive_id[i], 0);
        fs_drive_gone(which);
    }
    s->state = S_ARRIVED;                           // (reads and writes allowed, even if it had failed)
    wb_failed[i] = wb_on[i] = false;
    printf("Formatting...\r");
    fflush(stdout);
    absolute_time_t t0 = get_absolute_time();
    format_work = ppool_alloc(FORMAT_WORK, PP_SYS);
    ppool_label(format_work, "USB format");
    static uint8_t small_work[512];                 // (the pool's full: one sector at a time, slow but it works)
    uint8_t *fw = format_work ? format_work : small_work;
    UINT fwn = format_work ? FORMAT_WORK : sizeof small_work;
    FRESULT r = f_mkfs(drive_id[i], &opt, fw, fwn);
    if (r == FR_MKFS_ABORTED && !exfat && au) {     // too small for FAT32 with big clusters: let FatFs pick
        opt.au_size = 0;
        r = f_mkfs(drive_id[i], &opt, fw, fwn);
    }
    if (format_work) { ppool_free(format_work); format_work = NULL; }
    printf("\x1b[K");
    if (r != FR_OK) {
        printf(ANSI_RED "format: failed (%s); the drive may be unusable until formatted again" ANSI_RESET "\n",
               r == FR_MKFS_ABORTED ? "the size doesn't suit that format" :
               r == FR_NOT_READY ? "the drive was removed" : "a write failed");
        s->state = S_FAILED;
        return;
    }
    r = f_mount(&fatfs_usb[i], drive_id[i], 1);
    if (r != FR_OK) {
        printf(ANSI_RED "format: done, but the new volume couldn't be read" ANSI_RESET "\n");
        usbdisk_sync(i);
        f_mount(NULL, drive_id[i], 0);
        s->state = S_FAILED;
        return;
    }
    if (label[0]) {
        char lp[16];
        snprintf(lp, sizeof lp, "%s%s", drive_id[i], label);
        if (f_setlabel(lp) != FR_OK) printf(ANSI_YELLOW "format: the label wasn't accepted" ANSI_RESET "\n");
    }
    s->state = S_MOUNTED;
    uint32_t secs = (uint32_t)(absolute_time_diff_us(t0, get_absolute_time()) / 1000000);
    printf(ANSI_BGREEN "Formatted" ANSI_RESET ": \\thumb%d, %s %s, %lu KB clusters (%lu s)\n", which, size,
           fs_kind(fatfs_usb[i].fs_type), (unsigned long)(fatfs_usb[i].csize / 2), (unsigned long)secs);
}

// 'shutdown' / 'reboot': let go of every drive in use
void usbdisk_eject_all(void) {
    for (int i = 0; i < USBDISK_SLOTS; i++) {
        if (slots[i].state != S_MOUNTED) continue;
        usbdisk_sync(i);
        f_mount(NULL, drive_id[i], 0);
        fs_drive_gone(i + 1);
        slots[i].state = S_EJECTED;
        printf("\\thumb%d let go\n", i + 1);
    }
}

// 'eject [thumbN]'
bool usbdisk_handle(const char *line) {
    if (strncmp(line, "format", 6) == 0 && (line[6] == '\0' || line[6] == ' ')) { cmd_format(line + 6); return true; }
    if (strncmp(line, "eject", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;
    const char *a = line + 5;
    while (*a == ' ' || *a == '\\' || *a == '/') a++;
    int which = 0;
    if (*a) {
        bool name = true;
        for (int k = 0; k < 5; k++) if ((a[k] | 0x20) != "thumb"[k]) name = false;
        if (name && a[5] >= '1' && a[5] <= '0' + USBDISK_SLOTS && !a[6]) which = a[5] - '0';
        else { printf("Usage: eject [thumbN]   (with one stick in, just 'eject')\n"); return true; }
    } else {
        int n = 0;
        for (int i = 0; i < USBDISK_SLOTS; i++) if (slots[i].state == S_MOUNTED) { n++; which = i + 1; }
        if (n == 0) { printf("No USB drive is in use\n"); return true; }
        if (n > 1) { printf("Which one? eject thumb1 or eject thumb2\n"); return true; }
    }
    slot_t *s = &slots[which - 1];
    if (s->state != S_MOUNTED) { printf("\\thumb%d isn't in use\n", which); return true; }
    // FatFs writes a file out completely when it's closed, and commands and
    // programs close theirs when they end, so letting go of the drive is enough
    f_mount(NULL, drive_id[which - 1], 0);
    fs_drive_gone(which);
    s->state = S_EJECTED;
    printf("\\thumb%d can be removed now (plug it in again to use it)\n", which);
    return true;
}
