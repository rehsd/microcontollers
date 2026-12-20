// ppool.c - the PSRAM pool (see ppool.h)

#include <string.h>
#include "ppool.h"

#ifndef GUI_HOST
#include "pico/stdlib.h"
#define POOL_PSRAM  __uninitialized_psram("ppool")
#include "psramctl.h"
extern char __psram_end__;                  // (linker) end of shred OS's own PSRAM variables
// The PSRAM's end (through the cache): 8 MB (APS6404L) or 16 MB (an ISSI
// IS66WVS16M8, as the Pico SDK's psram_detect_size() reads its ID); the
// cached window for QSPI CS1 is 16 MB, 0x11000000 to 0x11FFFFFF
#define POOL_END    ((uintptr_t)0x11000000u + (psramctl_size() > 0x01000000u ? 0x01000000u : psramctl_size()))
#else
extern uint8_t host_pool[];                 // (the PC test build)
#define HOST_POOL_SIZE  0x00480000u
#define POOL_PSRAM
#endif

#define POOL_BLOCKS PPOOL_BLOCKS_MAX

typedef struct { uintptr_t addr; uint32_t size; int8_t owner; uint8_t label; } block_t;  // owner PP_FREE: free; label: labels[] (0: none)
static block_t POOL_PSRAM blocks[POOL_BLOCKS];  // in address order, end to end (nblocks of them)
static int nblocks;
static uint32_t pool_used, pool_total, pool_peak;   // (pool_peak: the most pool_used has been)
static bool ready;

// What each block is for (System monitor's PSRAM map): short names, shared
// by the blocks that have the same one
#define LABELS      48
static char POOL_PSRAM labels[LABELS][PPOOL_LABEL_LEN];

static uint8_t intern(const char *what) {
    if (!what || !*what) return 0;
    for (int k = 1; k < LABELS; k++) if (!strncmp(labels[k], what, PPOOL_LABEL_LEN - 1) && labels[k][0]) return (uint8_t)k;
    for (int k = 1; k < LABELS; k++) {                      // a free one (empty, or no block has it any more)
        bool used = false;
        for (int i = 0; i < nblocks && !used; i++) used = blocks[i].label == k && blocks[i].owner != PP_FREE;
        if (used) continue;
        strncpy(labels[k], what, PPOOL_LABEL_LEN - 1);
        labels[k][PPOOL_LABEL_LEN - 1] = '\0';
        return (uint8_t)k;
    }
    return 0;
}

void ppool_init(void) {
    if (ready) return;
    nblocks = 0;
    memset(labels, 0, sizeof labels);
#ifndef GUI_HOST
    if (!psramctl_ready() || psramctl_size() < 8u * 1024 * 1024) return;
    uintptr_t low = ((uintptr_t)&__psram_end__ + 65535u) & ~(uintptr_t)65535u;     // (64 KB steps: programs need it)
    uintptr_t end = POOL_END;
    if (low >= end) return;
    blocks[nblocks++] = (block_t){ low, (uint32_t)(end - low), PP_FREE };
#else
    blocks[nblocks++] = (block_t){ (uintptr_t)host_pool, HOST_POOL_SIZE, PP_FREE };
#endif
    pool_total = blocks[0].size;
    pool_used = 0;
    ready = true;
}

// Split block i so that a piece of 'size' bytes starts at 'at' inside it; returns its index
static int carve(int i, uintptr_t at, uint32_t size) {
    block_t *b = &blocks[i];
    if (at > b->addr) {                                     // a free piece before it
        if (nblocks >= POOL_BLOCKS) return -1;
        memmove(&blocks[i + 1], &blocks[i], sizeof(block_t) * (size_t)(nblocks - i));
        nblocks++;
        blocks[i].size = (uint32_t)(at - blocks[i].addr);
        i++;
        blocks[i].addr = at;
        blocks[i].size -= blocks[i - 1].size;
        b = &blocks[i];
    }
    if (b->size > size) {                                   // and after it
        if (nblocks >= POOL_BLOCKS) return -1;
        memmove(&blocks[i + 2], &blocks[i + 1], sizeof(block_t) * (size_t)(nblocks - i - 1));
        nblocks++;
        blocks[i + 1] = (block_t){ b->addr + size, b->size - size, PP_FREE };
        b->size = size;
    }
    return i;
}

void *ppool_alloc_aligned(uint32_t bytes, uint32_t align, int owner) {
    if (!ready) ppool_init();
    if (!bytes) bytes = 1;
    bytes = (bytes + 31u) & ~31u;
    if (align < 32) align = 32;
    // Best fit: the smallest free block it fits in (big blocks stay whole for programs)
    int best = -1;
    uintptr_t best_at = 0;
    for (int i = 0; i < nblocks; i++) {
        block_t *b = &blocks[i];
        if (b->owner != PP_FREE) continue;
        uintptr_t at = (b->addr + align - 1) & ~(uintptr_t)(align - 1);
        if (at - b->addr > b->size || b->size - (at - b->addr) < bytes) continue;
        if (best < 0 || b->size < blocks[best].size) { best = i; best_at = at; }
    }
    if (best < 0) return NULL;
    int i = carve(best, best_at, bytes);
    if (i < 0) return NULL;
    blocks[i].owner = (int8_t)owner;
    blocks[i].label = 0;
    pool_used += blocks[i].size;
    if (pool_used > pool_peak) pool_peak = pool_used;
    return (void *)blocks[i].addr;
}

void *ppool_alloc(uint32_t bytes, int owner) { return ppool_alloc_aligned(bytes, 32, owner); }

void *ppool_alloc_at(uintptr_t at, uint32_t bytes, int owner) {
    if (!ready) ppool_init();
    bytes = (bytes + 31u) & ~31u;
    for (int i = 0; i < nblocks; i++) {
        block_t *b = &blocks[i];
        if (at < b->addr || at >= b->addr + b->size) continue;
        if (b->owner != PP_FREE || at + bytes > b->addr + b->size) return NULL;
        int k = carve(i, at, bytes);
        if (k < 0) return NULL;
        blocks[k].owner = (int8_t)owner;
        blocks[k].label = 0;
        pool_used += blocks[k].size;
        if (pool_used > pool_peak) pool_peak = pool_used;
        return (void *)blocks[k].addr;
    }
    return NULL;
}

static bool touching(int i) { return blocks[i].addr + blocks[i].size == blocks[i + 1].addr; }

static void release(int i) {
    blocks[i].owner = PP_FREE;
    blocks[i].label = 0;
    pool_used -= blocks[i].size;
    if (i + 1 < nblocks && blocks[i + 1].owner == PP_FREE && touching(i)) {    // join with the next free block
        blocks[i].size += blocks[i + 1].size;
        memmove(&blocks[i + 1], &blocks[i + 2], sizeof(block_t) * (size_t)(nblocks - i - 2));
        nblocks--;
    }
    if (i > 0 && blocks[i - 1].owner == PP_FREE && touching(i - 1)) {          // and the one before
        blocks[i - 1].size += blocks[i].size;
        memmove(&blocks[i], &blocks[i + 1], sizeof(block_t) * (size_t)(nblocks - i - 1));
        nblocks--;
    }
}

void ppool_free(void *p) {
    if (!p) return;
    uintptr_t addr = (uintptr_t)p;
    for (int i = 0; i < nblocks; i++)
        if (blocks[i].addr == addr && blocks[i].owner != PP_FREE) { release(i); return; }
}

void ppool_free_owner(int owner) {
    for (int i = 0; i < nblocks; ) {
        if (blocks[i].owner == owner) {
            int before = nblocks;
            release(i);
            if (nblocks < before && i > 0) i--;             // (joined with the one before: look at it again)
            continue;
        }
        i++;
    }
}

uint32_t ppool_used(void) { return pool_used; }
uint32_t ppool_peak(void) { return pool_peak; }
uint32_t ppool_size(void) { if (!ready) ppool_init(); return pool_total; }

uint32_t ppool_used_by(int owner) {
    uint32_t n = 0;
    for (int i = 0; i < nblocks; i++) if (blocks[i].owner == owner) n += blocks[i].size;
    return n;
}

uint32_t ppool_largest_free(void) {
    uint32_t m = 0;
    for (int i = 0; i < nblocks; i++) if (blocks[i].owner == PP_FREE && blocks[i].size > m) m = blocks[i].size;
    return m;
}

void ppool_label(void *p, const char *what) {
    if (!p) return;
    for (int i = 0; i < nblocks; i++)
        if (blocks[i].addr == (uintptr_t)p && blocks[i].owner != PP_FREE) { blocks[i].label = intern(what); return; }
}

uintptr_t ppool_start(void) { if (!ready) ppool_init(); return nblocks ? blocks[0].addr : 0; }

int ppool_blocks(ppool_block_t *out, int max) {
    int n = 0;
    for (int i = 0; i < nblocks && n < max; i++, n++) {
        out[n].addr = blocks[i].addr;
        out[n].size = blocks[i].size;
        out[n].owner = blocks[i].owner;
        if (blocks[i].label) memcpy(out[n].what, labels[blocks[i].label], PPOOL_LABEL_LEN);
        else out[n].what[0] = '\0';
    }
    return n;
}
