#ifndef USBDISK_H
#define USBDISK_H

// USB thumb drives on the USB host port (directly, or through a hub). Each
// one shows up as a folder at the top of the SD card: the first as \thumb1,
// the second as \thumb2. Everything that uses files reaches them that way:
// dir, copy, cd and the other commands, programs and QBasic, SFTP and the web
// Files tab.
//
// They are FatFs drives 1 and 2 (the SD card is 0): ff.c, built with
// FF_STR_VOLUME_ID 3, turns "\thumb1\..." into drive 1 and anything else into
// the SD card. FAT, FAT32 and exFAT sticks with 512-byte sectors work.
//
// The work is split between the cores: TinyUSB (core 1) talks to the stick;
// FatFs (core 0) asks it for sectors through a request slot and waits. The
// board's USB host is full speed, done by PIO, which moves one 64-byte packet
// per millisecond each way: about 60 KB/s. Fine for programs and documents;
// slow for big files, and core 0 waits while a piece is moved.
//
// 'eject' (or 'eject thumb1') finishes writing and lets go of a stick, so it
// can be pulled out safely. Pulling one out while it's being written can
// damage its files, as on a PC.

#include <stdbool.h>
#include <stdint.h>

#define USBDISK_SLOTS   2               // \thumb1, \thumb2 (FatFs drives 1 and 2)

// ---- Core 1: from the USB host task (usbhost.c) ----
void usbdisk_task(void);                // starts the transfers core 0 has asked for
int  usbdisk_slot_of_dev(uint8_t dev);  // 'usb': which \thumbN a device is (1, 2), or 0

// ---- Core 0 ----
void usbdisk_fs_task(void);             // fs.c: mount sticks that arrive, let go of ones that leave
bool usbdisk_handle(const char *line);  // 'eject [thumbN]', 'format thumbN'
void usbdisk_eject_all(void);           // shutdown / reboot: let go of every drive in use
bool usbdisk_free_pending(int n);       // \thumbN's free space is still being counted (in the background)
void usbdisk_diag(char *out, int n);    // video.c: drive reads since the last call (and resets the counts)

// FatFs's disk functions for drives 1.. (fs_diskio.c)
int  usbdisk_status(int slot);          // 0 ready, else STA_NOINIT/STA_NODISK bits
int  usbdisk_read(int slot, uint8_t *buf, uint32_t sector, unsigned count);     // a DRESULT
int  usbdisk_write(int slot, const uint8_t *buf, uint32_t sector, unsigned count);
bool usbdisk_sync(int slot);            // a write still going (write-behind) has finished; false if it failed
uint32_t usbdisk_sectors(int slot);

#endif // USBDISK_H
