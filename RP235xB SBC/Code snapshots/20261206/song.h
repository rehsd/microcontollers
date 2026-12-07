#ifndef SONG_H
#define SONG_H

// Demo song for the WM8960 audio HAT: a small multi-voice synthesizer
// (sine, triangle, sawtooth, pulse and noise voices with envelopes, vibrato
// and stereo panning) playing "Ode to Joy" (Beethoven, 1824, public domain).
//   Verse 1: triangle lead, bass and a chord pad
//   Verse 2: up a whole step, pulse lead with vibrato, sawtooth arpeggio,
//            drums (kick, snare, hi-hat), ending with a crash
// Rendered sample by sample at 48 kHz inside the WM8960 DMA interrupt.

#include <stdint.h>
#include <stdbool.h>

void     song_play(void);           // start from the beginning
void     song_stop(void);
bool     song_playing(void);
uint32_t song_elapsed_ms(void);
uint32_t song_length_ms(void);
const char *song_title(void);

#endif // SONG_H
