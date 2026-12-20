#ifndef PPOOL_H
#define PPOOL_H

// The PSRAM pool: everything in the 8 MB PSRAM above shred OS's own
// variables (about 4.6 MB), handed out in blocks. Each block has an owner,
// so all of one owner's blocks can be given back at once:
//   PP_GUI     shredx (window pictures, apps' buffers; gui_alloc)
//   PP_SYS     shred OS itself for a while (chkdsk's map, zip's buffers)
//   PP_TASK+n  program n (its code, data, heap and stack; app.c)
// Programs need their memory in 64 KB steps (ppool_alloc_aligned), and an
// old program built for one fixed address gets exactly that (ppool_alloc_at).

#include <stdbool.h>
#include <stdint.h>

enum { PP_FREE = -1, PP_GUI = 0, PP_SYS = 1, PP_TASK = 2 };

void     ppool_init(void);                              // (done by the first allocation too)
void    *ppool_alloc(uint32_t bytes, int owner);        // NULL if there's no room
void    *ppool_alloc_aligned(uint32_t bytes, uint32_t align, int owner);
void    *ppool_alloc_at(uintptr_t at, uint32_t bytes, int owner);  // NULL if any of it is taken
void     ppool_free(void *p);
void     ppool_free_owner(int owner);                   // all of that owner's blocks
uint32_t ppool_used(void);
uint32_t ppool_peak(void);                              // the most ever in use
uint32_t ppool_size(void);
uint32_t ppool_used_by(int owner);
uint32_t ppool_largest_free(void);

// What the blocks are for (System monitor's PSRAM map)
#define PPOOL_LABEL_LEN 20
#define PPOOL_BLOCKS_MAX 96
typedef struct { uintptr_t addr; uint32_t size; int owner; char what[PPOOL_LABEL_LEN]; } ppool_block_t;
void      ppool_label(void *p, const char *what);  // a block's name ("zip", "Notepad", a program's)
int       ppool_blocks(ppool_block_t *out, int max); // all of them, free ones too (owner PP_FREE), in address order
uintptr_t ppool_start(void);

#endif // PPOOL_H
