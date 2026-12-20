#ifndef SDCARD_H
#define SDCARD_H

// SD card in SPI mode on the shred RP2350B board's microSD socket.
// The card has SPI1 to itself (MISO GPIO28, CS GPIO29, SCK GPIO30, MOSI GPIO31)
// and a card-detect switch on GPIO2. Core 0 only.
//
// Console: 'sdread SECTOR [LEN]', 'sdwrite SECTOR OFFSET BYTES...',
//          'sdbench [MB]' (read speed test), 'sdinit' (detect a card; also
//          automatic on insert and removal),
//          'sd' (details and help).

#include <stdint.h>
#include <stdbool.h>

// ---- Pins (keep in sync with gpioctl.h) ----
#define SD_PIN_MISO     28      // SPI1 RX
#define SD_PIN_CS       29      // chip select (plain GPIO)
#define SD_PIN_SCK      30      // SPI1 SCK
#define SD_PIN_MOSI     31      // SPI1 TX
#define SD_PIN_CD       2       // card detect switch
#define SD_CD_ACTIVE_LOW 1      // 1 = the switch pulls CD low when a card is in; set 0 if it reads backwards

#define SD_SECTOR_SIZE  512

// Detect and initialize the card (sets up SPI1 and its pins on the first call).
// Safe to call again later, e.g. after inserting a card ('sdinit').
bool sdcard_init(void);
bool sdcard_present(void);
uint32_t sdcard_sectors(void);              // card size in 512-byte sectors (0 if unknown)
uint32_t sdcard_speed_hz(void);             // the SPI clock for reads and writes
// A new clock for reads and writes (0: the default, 21 MHz), tried on the
// card; *ok false (and the old one kept) if the card couldn't be read at it
uint32_t sdcard_set_speed(uint32_t hz, bool *ok);
uint32_t sdcard_changes(void);              // counts card inits and removals (for remounting)
bool sdcard_detect_switch(void);            // true if the socket's switch says a card is inserted

// Call often (idle loop): notices a card being inserted (initializes it) or
// removed (marks it gone), from the detect switch
void sdcard_task(void);

// Read/write one 512-byte sector. Return false on error or with no card.
bool sdcard_read_sector(uint32_t sector, uint8_t *buf);
bool sdcard_write_sector(uint32_t sector, const uint8_t *buf);

// Write 'count' consecutive sectors from buf (count * 512 bytes) with one
// multi-block command: several times faster than one sector at a time
bool sdcard_write_sectors(uint32_t sector, uint32_t count, const uint8_t *buf);

// Read 'count' consecutive sectors into buf (count * 512 bytes) with one
// multi-block command, which is much faster than reading them one at a time.
bool sdcard_read_sectors(uint32_t sector, uint32_t count, uint8_t *buf);

// If 'line' is an SD card command, handle it and return true
bool sdcard_handle(const char *line);

#endif // SDCARD_H
