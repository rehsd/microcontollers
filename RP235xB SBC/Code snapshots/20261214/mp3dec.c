// minimp3 (public domain, https://github.com/lieff/minimp3), compiled here.
// MP3 (layer 3) only. The decoder's ~16 KB scratch buffer is supplied by
// player.c (mp3_scratch) instead of living on the 2 KB core-0 stack.

#include <stddef.h>
#include <string.h>

extern void *mp3_scratch;

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_EXTERNAL_SCRATCH mp3_scratch
#include "minimp3.h"

size_t mp3dec_scratch_size(void) { return sizeof(mp3dec_scratch_t); }
