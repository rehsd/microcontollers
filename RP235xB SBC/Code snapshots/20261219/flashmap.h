#ifndef FLASHMAP_H
#define FLASHMAP_H

// The board's 16 MB of flash, all in one place (the bootloader, the firmware
// update, Doom's and the NES emulator's launchers use these):
//
//   0x10000000  bootloader (64 KB): never written by shred OS
//   0x10010000  shred OS (up to 3008 KB)
//   0x10300000  Doom (1 MB; its WAD and saved games are on the SD card)
//   0x10400000  spare (2 MB)
//   0x10600000  NES emulator (4 MB)
//   0x10A00000  staging: an update waiting to go in (3 MB)
//   0x10D00000  rollback: the shred OS before the last update (3 MB)
//
// Staging and rollback each start with a 64 KB header area (the update
// records live at the start of staging's), then the image itself, so each
// holds an image up to the size of shred OS's slot.

#define FLASH_XIP_BASE      0x10000000u
#define FLASH_TOTAL         (16u * 1024 * 1024)
#define FLASH_SECTOR        4096u

#define BOOTLOADER_BASE     0x10000000u
#define BOOTLOADER_SIZE     0x00010000u

#define OS_BASE             0x10010000u
#define OS_END              0x10300000u             // (one past)
#define OS_MAX              (OS_END - OS_BASE)      // 3008 KB

#define DOOM_IMAGE_BASE     0x10300000u
#define DOOM_IMAGE_END      0x10400000u

#define SPARE_BASE          0x10400000u
#define SPARE_END           0x10600000u

#define NES_IMAGE_BASE      0x10600000u
#define NES_IMAGE_END       0x10A00000u

#define STAGING_BASE        0x10A00000u             // update records: the first two sectors
#define STAGING_IMAGE       0x10A10000u
#define STAGING_END         0x10D00000u
#define ROLLBACK_BASE       0x10D00000u             // rollback's header: its first sector
#define ROLLBACK_IMAGE      0x10D10000u
#define ROLLBACK_END        0x11000000u

// Before this layout, Doom kept its saved games at the very end of flash,
// growing down (they now fall inside rollback's slot): 'doom export' copies
// them to the SD card before anything is written there
#define OLD_DOOM_SAVES_FLOOR 0x10E00000u

#endif
