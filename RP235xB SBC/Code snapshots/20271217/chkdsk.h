#ifndef CHKDSK_H
#define CHKDSK_H

// chkdsk [thumbN] [/f]: check a FAT file system (the SD card, or a thumb
// drive). Every file's and folder's chain of clusters is followed, marking
// them (in a map that borrows the program area: it needs no program
// running): clusters shared by two of them, chains that break off or point
// past the drive's end, and files shorter on the drive than their size are
// reported. Then the whole FAT is read for clusters in use by nothing (lost)
// and the free count, which is compared with the one the drive keeps.
//
// /f frees the lost clusters and corrects the free count (and lets nothing
// else run meanwhile, so nothing writes to the drive during the check); the
// other problems are only reported. exFAT drives aren't checked (yet).

#include <stdbool.h>

bool chkdsk_handle(const char *line, void (*idle)(void));

#endif // CHKDSK_H
