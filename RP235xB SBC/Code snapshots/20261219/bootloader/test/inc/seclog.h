#include "hoststub.h"
#define SEC_FIRMWARE "FIRMWARE"
#define seclog(k, ...) ((void)(k), (void)printf(__VA_ARGS__))
static inline bool seclog_flush(void) { return true; }
