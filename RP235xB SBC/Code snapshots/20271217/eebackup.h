#ifndef EEBACKUP_H
#define EEBACKUP_H

// EEPROM backup and restore in a password-encrypted file (eebackup.c):
// 'eeprom backup [FILE]', 'eeprom restore FILE', 'eeprom size'.

#include <stdbool.h>
#include <stdint.h>

// The chip's real size in bytes (4 KB to 64 KB), found once; 0 if it didn't answer
uint32_t eebackup_capacity(void);

// If 'line' is one of the commands above, handle it and return true
bool eebackup_handle(const char *line);

#endif // EEBACKUP_H
