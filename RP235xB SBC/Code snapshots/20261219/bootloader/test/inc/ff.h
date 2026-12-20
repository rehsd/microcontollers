#include "hoststub.h"
typedef enum { FR_OK = 0, FR_NO_FILE = 4 } FRESULT;
typedef uint64_t FSIZE_t;
typedef unsigned int UINT;
typedef struct { FILE *fp; FSIZE_t size; } FIL;
#define FA_READ 1
FRESULT f_open(FIL *f, const char *path, int mode);
FRESULT f_read(FIL *f, void *b, UINT n, UINT *got);
FRESULT f_close(FIL *f);
#define f_size(f) ((f)->size)
