#ifndef SFTP_H
#define SFTP_H

// SFTP (version 3, as OpenSSH, WinSCP, FileZilla and scp use it): the file
// server inside an SSH connection (sshd.c). It serves the whole SD card, with
// "/" as the card's top folder, on core 0 (the SD card is core 0's alone).
//
// Requests come from the SSH channel's incoming bytes and replies go to its
// outgoing ones, through sftp_io_t. Big reads and writes are streamed a piece
// at a time, so the consoles stay responsive while a file is copied.
//
// Offered: open, read, write, close, stat/lstat/fstat, setstat/fsetstat (the
// date, and the size), opendir/readdir, remove, mkdir, rmdir, rename,
// realpath. Not offered: links (FAT has none), extensions.
//
// Every file written, removed or renamed, and every folder made or removed,
// goes in the security log.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SFTP_SESSIONS   2               // one per SSH connection
#define SFTP_HANDLES    4               // open files and folders per session

typedef struct {
    void     *ctx;
    uint32_t (*avail)(void *ctx);                           // bytes from the client waiting
    uint32_t (*peek)(void *ctx, uint8_t *d, uint32_t n);    // copy without taking
    void     (*skip)(void *ctx, uint32_t n);                // take
    uint32_t (*room)(void *ctx);                            // space for replies
    void     (*put)(void *ctx, const uint8_t *d, uint32_t n);   // add a reply (fits: checked with room)
} sftp_io_t;

// A session starts (who: "user@address", for the log)
void sftp_begin(int n, const char *who);

// Handle what has arrived, a piece at a time. Returns true if it did
// something (call again soon), false if it's waiting. Sets *fatal if the
// client broke the protocol (the connection should be closed).
bool sftp_step(int n, const sftp_io_t *io, bool *fatal);

// The session ends: open files are closed (what was written is kept).
// summary gets e.g. "2 files written (1.2 MB), 5 read (300 KB)", or "".
void sftp_end(int n, char *summary, size_t len);

#endif // SFTP_H
