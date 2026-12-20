#ifndef PSRAM_MAP_H
#define PSRAM_MAP_H

// Where shred OS's own variables in PSRAM are, by group (the name each
// module gives __uninitialized_psram()), for System monitor's PSRAM map.
// The groups are laid out in name order (the Pico SDK's linker script sorts
// them); psram_map.c puts a marker after each one, and CMakeLists.txt finds
// the groups' names in the sources (psram_groups.h, in the build folder).

#include <stdint.h>

typedef struct {
    const char *name;               // the group ("tls")
    const char *what;               // what it holds, in words ("HTTPS (TLS)")
    uintptr_t   addr;
    uint32_t    size;
} psram_group_t;

int psram_groups(psram_group_t *out, int max);     // in address order (empty ones left out)

#endif
