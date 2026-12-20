#ifndef FWREC_H
#define FWREC_H

// The firmware update's records, shared by the bootloader (bootloader/boot.c)
// and shred OS (fwupdate.c). Both sides use only what's here to agree on
// what's in flash, so this file is the contract between them. The bootloader
// does all the writing but one: shred OS writes CONFIRMED (a new record, in
// the sector the newest one isn't in) when a new version has started well.
//
// The update record says where an update has got to. It is kept twice, in
// the first two sectors of staging (REC_A, REC_B): each new record goes in
// the sector the newest one isn't in, with a higher sequence number, so a
// power cut while writing one leaves the other intact.
// Once a record is in, the bootloader (1.1 on) erases the other sector, so
// shred OS's CONFIRMED only has to program one page (about 1 ms with
// everything stopped; erasing a sector takes 40+ ms, which USB hubs and
// keyboards don't ride through).
//
//   state         who sets it     what the bootloader does at the next start
//   NONE          -               starts shred OS
//   STAGED        bootloader      copies shred OS to rollback, then staging into shred OS
//                 (from shred OS's request: the image in PSRAM, fw_request_t)
//   BACKED_UP     bootloader      (resumes) copies staging into shred OS
//   TRIAL         bootloader      counts the start; after TRIAL_TRIES without a
//                                 CONFIRMED, puts the rollback copy back
//   CONFIRMED     shred OS        starts shred OS (the new one checked in)
//   RESTORE       bootloader      copies rollback into shred OS (also at shred OS's request)
//   RESTORED      bootloader      starts shred OS (the rolled-back one)
//   FAILED        bootloader      starts shred OS (staging didn't check out: nothing changed)
//
// Each copy reads from a slot it isn't writing, so after a power cut the
// bootloader simply does that step again from the start.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "flashmap.h"

#define REC_A               STAGING_BASE
#define REC_B               (STAGING_BASE + FLASH_SECTOR)
#define REC_MAGIC           0x55504454u     // "UPDT"
#define ROLLBACK_MAGIC      0x524F4C4Cu     // "ROLL"
#define TRIAL_TRIES         3               // starts without checking in before the rollback goes back in
#define BOOT_GO_MAGIC       0x474F2121u     // "GO!!": watchdog scratch[0], the bootloader's "start shred OS now"
#define BOOT_WORK_MAGIC     0x46575550u     // "FWUP": watchdog scratch[0], "there's a request in PSRAM" (fw_request_t)
#define PSRAM_CACHED        0x11000000u     // PSRAM, through the cache
#define PSRAM_UNCACHED      0x15000000u     // ... and around it
#define PSRAM_SIZE          0x00800000u

enum {
    REC_NONE, REC_STAGED, REC_BACKED_UP, REC_TRIAL, REC_CONFIRMED,
    REC_RESTORE, REC_RESTORED, REC_FAILED,
};

// Where an update came from (for 'update status')
enum { FWSRC_NONE, FWSRC_CONSOLE, FWSRC_WEB, FWSRC_DESKTOP };

typedef struct {
    uint32_t magic;
    uint32_t seq;                   // higher is newer
    uint32_t state;                 // REC_*
    uint32_t tries;                 // TRIAL: starts so far
    uint32_t size;                  // the staged image: bytes (from OS_BASE)
    uint32_t crc;                   // ... its CRC-32
    uint32_t source;                // FWSRC_*
    uint32_t why;                   // FAILED / RESTORED: the reason (FWR_*)
    uint32_t old_size;              // STAGED: how much of shred OS's slot the one being replaced uses (0: unknown)
    char     label[64];             // the image's version text, if it had one
    uint32_t check;                 // CRC-32 of everything above
} fw_record_t;

enum { FWR_OK, FWR_STAGING_BAD, FWR_COPY_BAD, FWR_TRIAL_FAILED, FWR_ASKED, FWR_OS_BAD };

// The rollback slot's header (its first sector): what's in it
typedef struct {
    uint32_t magic;                 // ROLLBACK_MAGIC once the copy is whole
    uint32_t size, crc;
    char     label[64];
    uint32_t check;
} fw_rollback_t;

// CRC-32 (the usual one, as zlib's), four bits at a time: small, and quick enough
static inline uint32_t fw_crc32(uint32_t crc, const void *data, uint32_t len) {
    static const uint32_t t[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ t[crc & 15];
        crc = (crc >> 4) ^ t[crc & 15];
    }
    return ~crc;
}

// shred OS's request to the bootloader, in PSRAM (in shred OS's own buffer,
// just after the image; watchdog scratch[3] has its address). shred OS
// itself never writes the image to flash: it checks the file, leaves it in
// PSRAM with this request and restarts, and the bootloader writes it to
// staging with nothing else running. A power cut before then loses the
// request and changes nothing.
#define FW_REQUEST_MAGIC    0x52455155u     // "REQU"
enum { FWQ_STAGE = 1, FWQ_RESTORE = 2 };
typedef struct {
    uint32_t magic;
    uint32_t kind;                  // FWQ_*
    uint32_t addr;                  // STAGE: where the image is in PSRAM (its cached address, 0x11xxxxxx)
    uint32_t size, crc;             // ... and what it is
    uint32_t source;                // FWSRC_*
    uint32_t old_size;              // the running shred OS's size (for its rollback copy)
    char     label[64];
    uint32_t check;                 // CRC-32 of everything above
} fw_request_t;

static inline bool fw_request_ok(const fw_request_t *q) {
    return q->magic == FW_REQUEST_MAGIC && q->check == fw_crc32(0, q, (uint32_t)offsetof(fw_request_t, check));
}

static inline bool fw_record_ok(const fw_record_t *r) {
    return r->magic == REC_MAGIC && r->check == fw_crc32(0, r, (uint32_t)offsetof(fw_record_t, check));
}

// The newer of the two records (NULL: neither is whole)
static inline const fw_record_t *fw_record_current(void) {
    const fw_record_t *a = (const fw_record_t *)REC_A, *b = (const fw_record_t *)REC_B;
    bool oa = fw_record_ok(a), ob = fw_record_ok(b);
    if (oa && ob) return a->seq >= b->seq ? a : b;
    return oa ? a : ob ? b : NULL;
}

static inline bool fw_rollback_ok(const fw_rollback_t *h) {
    return h->magic == ROLLBACK_MAGIC && h->size > 0 && h->size <= OS_MAX &&
           h->check == fw_crc32(0, h, (uint32_t)offsetof(fw_rollback_t, check));
}

// A plausible shred OS start-up table at 'at' (shred OS's own slot, or a copy
// of it in staging or rollback): the stack in SRAM, the reset handler inside
// shred OS's slot (where the image is built to run)
static inline bool fw_vectors_ok(uint32_t at) {
    const uint32_t *v = (const uint32_t *)at;
    uint32_t sp = v[0], pc = v[1] & ~1u;
    return sp > 0x20000000u && sp <= 0x20082000u && (sp & 3) == 0 && pc >= OS_BASE && pc < OS_END;
}

#endif
