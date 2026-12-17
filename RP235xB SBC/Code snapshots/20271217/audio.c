#include <stdint.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/pwm.h"
#include <stdio.h>
#include "audio.h"


void audio_init(void) {
    gpio_set_function(BUZZER_PIN, GPIO_FUNC_PWM);
}

static void buzzer_set_tone(uint pin, uint32_t freq_hz, uint16_t duty_percent) {
    uint slice = pwm_gpio_to_slice_num(pin);
    uint chan  = pwm_gpio_to_channel(pin);

    if (freq_hz == 0 || duty_percent == 0) {
        pwm_set_chan_level(slice, chan, 0);
        pwm_set_enabled(slice, false);
        gpio_put(pin, 0); // Ensure Q1 stays off when silent
        return;
    }

    // RP2350 default system clock is 150 MHz; divide down so 16-bit wrap fits low audio frequencies
    const uint32_t sys_clk = clock_get_hz(clk_sys);
    float clkdiv = 16.0f;
    uint32_t top = (uint32_t)((float)sys_clk / (clkdiv * (float)freq_hz)) - 1u;

    if (top > 65535u) {
        clkdiv = 256.0f;
        top = (uint32_t)((float)sys_clk / (clkdiv * (float)freq_hz)) - 1u;
        if (top > 65535u) {
            top = 65535u;
        }
    }

    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv(&cfg, clkdiv);
    pwm_config_set_wrap(&cfg, (uint16_t)top);
    pwm_init(slice, &cfg, false);

    uint32_t level = ((uint32_t)(top + 1u) * duty_percent) / 100u;
    pwm_set_chan_level(slice, chan, (uint16_t)level);
    pwm_set_enabled(slice, true);
}

typedef struct {
    uint32_t freq_hz;
    uint32_t duration_ms;
    uint32_t pause_ms;
} mario_note_t;

// Wait 'ms', asking should_stop() every millisecond. Returns true if it said stop.
// (Calling it often also lets the caller do small jobs meanwhile; core 1 runs
// the USB keyboard from it.)
static bool wait_ms(uint32_t ms, audio_stop_fn should_stop) {
    for (uint32_t i = 0; i < ms; i++) {
        if (should_stop && should_stop()) return true;
        sleep_ms(1);
    }
    return false;
}

void audio_beep(uint pin, uint32_t freq_hz, uint32_t duration_ms, audio_stop_fn should_stop) {
    buzzer_set_tone(pin, freq_hz, 50);
    wait_ms(duration_ms, should_stop);
    buzzer_set_tone(pin, 0, 0);
}

void play_mario_song(uint pin, audio_stop_fn should_stop) {
    // Main overworld melody (intro + descending cadence + ascending phrase + bridge)
    static const mario_note_t song[] = {
        // Phrase 1: E5, E5, E5, C5, E5, G5, G4
        { 659, 105, 45 },  // E5
        { 659, 105, 145 }, // E5
        { 659, 105, 145 }, // E5
        { 523, 105, 45 },  // C5
        { 659, 105, 145 }, // E5
        { 784, 140, 350 }, // G5
        { 392, 140, 350 }, // G4

        // Phrase 2: C5, G4, E4, A4, B4, Bb4, A4
        { 523, 120, 260 }, // C5
        { 392, 120, 260 }, // G4
        { 330, 120, 260 }, // E4
        { 440, 110, 140 }, // A4
        { 494, 110, 140 }, // B4
        { 466, 100, 45 },  // Bb4
        { 440, 120, 160 }, // A4

        // Phrase 3: G4, E5, G5, A5, F5, G5, E5, C5, D5, B4
        { 392, 110, 80 },  // G4
        { 659, 110, 80 },  // E5
        { 784, 110, 80 },  // G5
        { 880, 120, 140 }, // A5
        { 698, 100, 50 },  // F5
        { 784, 105, 140 }, // G5
        { 659, 110, 140 }, // E5
        { 523, 100, 45 },  // C5
        { 587, 100, 45 },  // D5
        { 494, 130, 280 }, // B4

        // Repeat Phrase 2
        { 523, 120, 260 }, // C5
        { 392, 120, 260 }, // G4
        { 330, 120, 260 }, // E4
        { 440, 110, 140 }, // A4
        { 494, 110, 140 }, // B4
        { 466, 100, 45 },  // Bb4
        { 440, 120, 160 }, // A4

        // Repeat Phrase 3
        { 392, 110, 80 },  // G4
        { 659, 110, 80 },  // E5
        { 784, 110, 80 },  // G5
        { 880, 120, 140 }, // A5
        { 698, 100, 50 },  // F5
        { 784, 105, 140 }, // G5
        { 659, 110, 140 }, // E5
        { 523, 100, 45 },  // C5
        { 587, 100, 45 },  // D5
        { 494, 130, 320 }, // B4

        // Bridge: G5, F#5, F5, D#5, E5 -> G#4, A4, C5 -> A4, C5, D5
        { 784, 105, 40 },  // G5
        { 740, 105, 40 },  // F#5
        { 698, 105, 40 },  // F5
        { 622, 115, 140 }, // D#5
        { 659, 115, 240 }, // E5

        { 415, 105, 45 },  // G#4
        { 440, 105, 45 },  // A4
        { 523, 115, 220 }, // C5

        { 440, 105, 45 },  // A4
        { 523, 105, 45 },  // C5
        { 587, 130, 260 }, // D5

        // Second half of bridge: G5, F#5, F5, D#5, E5 -> C6, C6, C6
        { 784, 105, 40 },  // G5
        { 740, 105, 40 },  // F#5
        { 698, 105, 40 },  // F5
        { 622, 115, 140 }, // D#5
        { 659, 115, 240 }, // E5

        { 1047, 110, 150 }, // C6
        { 1047, 110, 150 }, // C6
        { 1047, 150, 350 }, // C6        
    };

    const size_t len = sizeof(song) / sizeof(song[0]);

    for (size_t i = 0; i < len; i++) {
        if (should_stop && should_stop()) {     // stop mid-song when asked
            buzzer_set_tone(pin, 0, 0);
            return;
        }
        
        buzzer_set_tone(pin, song[i].freq_hz, 50);
        if (wait_ms(song[i].duration_ms, should_stop)) {
            buzzer_set_tone(pin, 0, 0);
            return;
        }

        buzzer_set_tone(pin, 0, 0);
        if (song[i].pause_ms > 0) {
            if (wait_ms(song[i].pause_ms, should_stop)) return;
        }
    }
}


