#ifndef FS_H
#define FS_H

// FAT32/exFAT files on the SD card (FatFs: ff.c, configured in ffconf.h; disk
// access through sdcard.c in fs_diskio.c). The card is mounted at start-up and
// whenever one is inserted; long file names; times from the DS3231.
//
// Console: ls [PATH], cd [PATH], pwd, cat FILE, write FILE TEXT,
//          append FILE TEXT, mkdir DIR, rm PATH, mv OLD NEW, cp SRC DST,
//          df, fsbench [KB]. Names with spaces go in double quotes.

#include <stdbool.h>

// Mount the card's file system if there is a card, and print one line about it
// (call once at start-up, after sdcard_init())
void fs_init(void);

// Call often (idle loop): mounts the file system after a card is inserted
void fs_task(void);

bool fs_mounted(void);
const char *fs_prompt_path(void);  // current folder ("/docs"), or NULL if no card is mounted

// If 'line' is a file command, handle it and return true
bool fs_handle(const char *line);

#endif // FS_H
