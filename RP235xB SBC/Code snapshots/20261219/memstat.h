#ifndef MEMSTAT_H
#define MEMSTAT_H
// Where the memory goes: internal RAM (frame buffer, code and variables,
// heap, the two cores' stacks) and the PSRAM (shred OS's own variables and
// the pool, by owner), for the 'memory' command and System monitor's Memory
// window. The stacks' deepest use since start-up is measured by filling
// them with a pattern at the very start (memstat_mark_stacks) and looking
// for the lowest word that's no longer the pattern.

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    // Internal RAM (0x20000000 to the heap's end; the stacks are apart)
    uint32_t ram_total;         // up to the heap's end
    uint32_t fb;                // the frame buffer, if it's in internal RAM
    uint32_t data;              // code kept in RAM, and variables with starting values
    uint32_t bss;               // other variables (the frame buffer left out)
    uint32_t heap_total, heap_used, heap_free;
    uint32_t heap_reached;      // the most the heap has ever reached (it doesn't shrink)
    uint32_t heap_top_free;     // free in one piece at the top (what one big malloc can get)
    uint32_t stack_size[2], stack_peak[2];  // core 0's and core 1's main stacks
    // PSRAM
    bool     psram;
    uint32_t psram_total, psram_fixed;      // shred OS's own PSRAM variables
    uint32_t pool_total, pool_used, pool_peak, pool_largest;
    uint32_t pool_gui, pool_sys, pool_programs;
} memstat_t;

void memstat_mark_stacks(void);         // first thing in main(), before core 1 starts
void memstat_get(memstat_t *m);
bool memstat_handle(const char *line);  // 'memory'

#endif
