#ifndef BACKUP_H
#define BACKUP_H

// backup thumbN [/copy]: the whole SD card to a USB thumb drive.
//
// First the card is counted (files, folders, bytes) and the drive's free
// space checked; it stops there if the backup won't fit. Then everything goes
// into \thumbN\SDBACKUP\SD-YYYYMMDD-HHMM.ZIP: a ZIP with the files stored as
// they are (no compression: most of the card is already-compressed sound and
// pictures, and the thumb drive's speed is the limit either way), with their
// dates and attributes; ZIP64 past 4 GB (exFAT drives only: FAT can't hold a
// file that big). /copy makes a folder of that name instead, with the same
// tree, dates and attributes. Any key stops it (an unfinished ZIP is
// deleted). Files that can't be read are left out and listed.
//
// idle: the background jobs, run between pieces (network, video, audio).

#include <stdbool.h>

#include <stddef.h>
#include <stdint.h>

bool backup_handle(const char *line, void (*idle)(void));

// The web page's download (httpd.c): the same ZIP made as it is sent. start
// lists the card (a few seconds for thousands of files) and works out the
// exact length; fill gives the next bytes (0: done, -1: the card failed);
// close tidies up (always call it, finished or not). One at a time, and not
// while 'backup' runs. Files that change meanwhile are sent as they were
// listed (cut short or padded); ones that can't be read are sent as zeros
// and counted in backup_zip_failed().
bool backup_zip_start(uint64_t *length, uint32_t *files, uint64_t *bytes, char *name, size_t name_n, char *err, size_t n);
int  backup_zip_fill(uint8_t *out, int max);
void backup_zip_close(void);
uint32_t backup_zip_failed(void);

// The web page's downloads: the last whole one's speed (bytes a second, 0:
// none yet), kept in the EEPROM with the USB backups' speed
uint32_t backup_web_rate(void);
void backup_note_web_rate(uint32_t rate);       // a whole download went (rate 0: too short to measure)

// For Settings: the thumb drive backups' speed (bytes a second, 0: none yet),
// and when the last backup of either kind finished (a FAT date and time, 0: never)
uint32_t backup_usb_rate(void);
uint32_t backup_last_time(void);

#endif // BACKUP_H
