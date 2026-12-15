#ifndef MEMCTL_H
#define MEMCTL_H

// Memory and register access for the shred OS console:
//   peek, poke, dump, setbits, clrbits, memtest, mem (help + region list)
//
// Only known-valid regions are accessible, 32-bit aligned. Flash, ROM, and
// system-critical blocks (clocks, PLLs, power, flash interface, OTP, USB...)
// are read-only or not accessible at all. External PSRAM is accessible only
// once it has been set up (a pin assigned to QSPI chip-select 1).

#include <stdbool.h>

// If 'line' is one of the memory commands, handle it and return true.
// Otherwise return false so the caller can try other commands.
bool memctl_handle(const char *line);

#endif // MEMCTL_H
