// FatFs disk interface, and the timestamp source. Drive 0 is the SD card
// (sdcard.c); drives 1 and 2 are USB thumb drives (usbdisk.c: \thumb1, \thumb2).

#include <stdbool.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "sdcard.h"
#include "rtc.h"
#include "usbdisk.h"

// Nonzero while a card read or write is running: text printed then (an error
// from sdcard.c) must not be written to a redirected output file, because
// FatFs can't be entered a second time
volatile int fs_diskio_busy = 0;

DSTATUS disk_status(BYTE pdrv) {
    if (pdrv >= 1 && pdrv <= USBDISK_SLOTS) return (DSTATUS)usbdisk_status(pdrv - 1);
    if (pdrv != 0) return STA_NOINIT;
    return sdcard_present() ? 0 : (STA_NOINIT | STA_NODISK);
}

// The card is initialized by sdcard.c (at start-up and when one is inserted);
// FatFs only asks whether it's ready
DSTATUS disk_initialize(BYTE pdrv) {
    return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv >= 1 && pdrv <= USBDISK_SLOTS && count) {
        fs_diskio_busy++;
        DRESULT r = (DRESULT)usbdisk_read(pdrv - 1, buff, (uint32_t)sector, count);
        fs_diskio_busy--;
        return r;
    }
    if (pdrv != 0 || count == 0) return RES_PARERR;
    if (!sdcard_present()) return RES_NOTRDY;
    fs_diskio_busy++;
    bool ok = sdcard_read_sectors((uint32_t)sector, count, buff);
    fs_diskio_busy--;
    return ok ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv >= 1 && pdrv <= USBDISK_SLOTS && count) {
        fs_diskio_busy++;
        DRESULT r = (DRESULT)usbdisk_write(pdrv - 1, buff, (uint32_t)sector, count);
        fs_diskio_busy--;
        return r;
    }
    if (pdrv != 0 || count == 0) return RES_PARERR;
    if (!sdcard_present()) return RES_NOTRDY;
    fs_diskio_busy++;
    bool ok = sdcard_write_sectors((uint32_t)sector, count, buff);     // one multi-block command for the run
    fs_diskio_busy--;
    return ok ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (pdrv >= 1 && pdrv <= USBDISK_SLOTS) {
        if (usbdisk_status(pdrv - 1)) return RES_NOTRDY;
        switch (cmd) {
            case CTRL_SYNC:        return usbdisk_sync(pdrv - 1) ? RES_OK : RES_ERROR;  // the last write (write-behind) has gone
            case GET_SECTOR_COUNT: *(LBA_t *)buff = usbdisk_sectors(pdrv - 1); return RES_OK;
            case GET_SECTOR_SIZE:  *(WORD *)buff = 512; return RES_OK;
            case GET_BLOCK_SIZE:   *(DWORD *)buff = 1; return RES_OK;
            default:               return RES_PARERR;
        }
    }
    if (pdrv != 0) return RES_PARERR;
    if (!sdcard_present()) return RES_NOTRDY;
    switch (cmd) {
        case CTRL_SYNC:                 // each sector write waits until the card has it
            return RES_OK;
        case GET_SECTOR_COUNT:
            *(LBA_t *)buff = sdcard_sectors();
            return RES_OK;
        case GET_SECTOR_SIZE:
            *(WORD *)buff = SD_SECTOR_SIZE;
            return RES_OK;
        case GET_BLOCK_SIZE:            // erase block size in sectors (unknown: 1)
            *(DWORD *)buff = 1;
            return RES_OK;
        default:
            return RES_PARERR;
    }
}

// File times from the DS3231; a fixed date if it isn't there or lost power
DWORD get_fattime(void) {
    rtc_datetime_t t;
    if (rtc_present() && !rtc_lost_power() && rtc_get(&t) && t.year >= 1980) {
        return (DWORD)(t.year - 1980) << 25 | (DWORD)t.month << 21 | (DWORD)t.day << 16 |
               (DWORD)t.hour << 11 | (DWORD)t.minute << 5 | (DWORD)(t.second / 2);
    }
    return (DWORD)(FF_NORTC_YEAR - 1980) << 25 | (DWORD)FF_NORTC_MON << 21 | (DWORD)FF_NORTC_MDAY << 16;
}
