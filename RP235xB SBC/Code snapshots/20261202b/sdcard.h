#ifndef SDCARD_H
#define SDCARD_H

// SD card in SPI mode, using the slot on the back of the ILI9341 LCD module.
// Shares SPI1 with the LCD (SCK GPIO10, MOSI GPIO11); the SD card has its own
// MISO and chip select. Each SD transfer switches SPI1 to the card's speed and
// restores the LCD's speed afterwards. Core 0 only.
//
// Console: 'sdread SECTOR [LEN]', 'sdwrite SECTOR OFFSET BYTES...',
//          'sdinit' (detect a card), 'sd' (details and help).

#include <stdint.h>
#include <stdbool.h>

// ---- Pins (keep in sync with gpioctl.h) ----
#define SD_PIN_MISO     8       // SPI1 RX (module's SD_MISO)
#define SD_PIN_CS       22      // module's SD_CS

#define SD_SECTOR_SIZE  512

// Drive the card's chip select high. Call before lcd_init(), so the card
// ignores the LCD traffic on the shared bus.
void sdcard_init_pins(void);

// Detect and initialize the card. Call after lcd_init() (which sets up SPI1).
// Safe to call again later, e.g. after inserting a card ('sdinit').
bool sdcard_init(void);
bool sdcard_present(void);
uint32_t sdcard_sectors(void);              // card size in 512-byte sectors (0 if unknown)

// Read/write one 512-byte sector. Return false on error or with no card.
bool sdcard_read_sector(uint32_t sector, uint8_t *buf);
bool sdcard_write_sector(uint32_t sector, const uint8_t *buf);

// If 'line' is an SD card command, handle it and return true
bool sdcard_handle(const char *line);

#endif // SDCARD_H
