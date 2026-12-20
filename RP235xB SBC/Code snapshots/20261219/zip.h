#ifndef ZIP_H
#define ZIP_H
// 'zip' and 'unzip' (zip.c): ZIP files, deflate-compressed or stored
#include <stdbool.h>
#include <stdint.h>

bool zip_handle(const char *line, void (*idle)(void));

// How a 'zip' is going, for shredx (Files makes ZIPs with the Terminal hidden)
typedef struct {
    uint32_t runs;                  // zips started so far (a new one: this goes up)
    bool busy, ok;                  // running; (once done) the ZIP was made
    uint32_t files;
    uint64_t bytes;                 // read so far
    char now[64];                   // the file it's at
    char result[200];               // once done: what it said at the end
} zip_status_t;
const zip_status_t *zip_status(void);
void zip_cancel(void);                          // the running zip stops (its ZIP is deleted)
// The password for the next 'zip /p', typed in a shredx dialog rather than at
// the console: used once, then wiped. NULL: none (and wiped)
void zip_set_password(const char *pw);

#endif // ZIP_H
