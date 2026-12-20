#ifndef FS_H
#define FS_H

// Where shred OS keeps its settings files on the SD card (\CONFIG\SCHEDULE.CFG, ...)
#define CONFIG_DIR  "/CONFIG"

// FAT32/exFAT files on the SD card (FatFs: ff.c, configured in ffconf.h; disk
// access through sdcard.c in fs_diskio.c). The card is mounted at start-up and
// whenever one is inserted; long file names; times from the DS3231. USB thumb
// drives appear as the folders \thumb1 and \thumb2 at the top of the card
// (usbdisk.c; ff.c's FF_STR_VOLUME_ID 3).
//
// Console: dir, tree, where, find, hexdump, cd, pwd, type, write, append,
//          md, del, move/ren, copy, vol, fsbench ('help files'). The names
//          are DOS's.
//          Names with spaces go in double quotes. Wildcards (* and ?) work in
//          the file-name part for dir, where, find, del, copy and move. Switches
//          are DOS-style (/s, /w, /p, /on ...): a one-letter word after '/'
//          that the command knows is a switch, so a folder really called "/s"
//          is written \s or "/s".
//          Tab completes the file or folder name being typed (console.c).
//          'command > file' and 'command >> file' send a command's output to
//          a file (console.c calls fs_redirect_*).

#include <stdbool.h>

// Mount the card's file system if there is a card, and print one line about it
// (call once at start-up, after sdcard_init())
void fs_init(void);

// Call often (idle loop): mounts the file system after a card is inserted
void fs_task(void);

bool fs_mounted(void);
void fs_drive_gone(int vol);        // usbdisk.c: \thumbN has gone; leave it if it's the current folder
const char *fs_prompt_path(void);  // current folder ("/docs"), or NULL if no card is mounted

// If 'line' is a file command, handle it and return true
bool fs_handle(const char *line);

// Tab completion, used by console.c: the name in 'folder' ("" = the current
// folder) that starts with 'start', in alphabetical order. 'after' NULL gives
// the first (the last if 'backward'); otherwise the one after (before) 'after',
// going round at the end. 'dirs_only' leaves files out. False if none.
bool fs_complete(const char *folder, const char *start, const char *after,
                 bool backward, bool dirs_only, char *out, size_t n);

// Output redirection, used by console.c: open the file (prints the reason and
// returns false if it can't), pass printed text through, close. Color codes
// are left out of the file.
bool fs_redirect_begin(const char *name, bool append);
void fs_redirect_write(const char *buf, int len);
void fs_redirect_end(void);

#endif // FS_H
