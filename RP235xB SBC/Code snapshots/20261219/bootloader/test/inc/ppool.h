#include "hoststub.h"
enum { PP_SYS = 1 };
void *ppool_alloc(uint32_t bytes, int owner);
static inline void ppool_free(void *p) { (void)p; }
static inline void ppool_label(void *p, const char *w) { (void)p; (void)w; }
