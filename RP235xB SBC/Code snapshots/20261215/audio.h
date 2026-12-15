#ifndef AUDIO_H
#define AUDIO_H

#include "pico/stdlib.h"

#define BUZZER_PIN 20

typedef bool (*audio_stop_fn)(void);

void audio_init(void);

// Plays the song once. Checks should_stop() about every millisecond and returns
// early (buzzer silenced) when it returns true. Pass NULL to always play through.
void play_mario_song(uint pin, audio_stop_fn should_stop);

// One beep (the end-of-start-up "POST" beep uses this)
void audio_beep(uint pin, uint32_t freq_hz, uint32_t duration_ms, audio_stop_fn should_stop);

#endif // AUDIO_H