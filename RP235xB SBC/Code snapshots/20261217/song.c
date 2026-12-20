#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "wm8960.h"
#include "song.h"

// ---------------------------------------------------------------------------
// Timing: 120 BPM, sequenced in 16th-note steps
// ---------------------------------------------------------------------------

#define SAMPLE_RATE     WM8960_SAMPLE_RATE
#define STEP_SAMPLES    (SAMPLE_RATE * 60 / 120 / 4)    // 6000 samples = one 16th note
#define PASS_STEPS      256                             // 16 bars of 16 steps
#define END_STEPS       32                              // final chord and ring-out
#define TOTAL_STEPS     (2 * PASS_STEPS + END_STEPS)    // 544 steps = 68 s

// ---------------------------------------------------------------------------
// The music
// ---------------------------------------------------------------------------

// Melody: MIDI note (60 = middle C, 0 = rest) and length in 16th steps
typedef struct { uint8_t note, len; } note_t;

static const note_t melody[] = {
    // A   (bars 1-4)
    {64,4},{64,4},{65,4},{67,4},  {67,4},{65,4},{64,4},{62,4},
    {60,4},{60,4},{62,4},{64,4},  {64,6},{62,2},{62,8},
    // A'  (bars 5-8)
    {64,4},{64,4},{65,4},{67,4},  {67,4},{65,4},{64,4},{62,4},
    {60,4},{60,4},{62,4},{64,4},  {62,6},{60,2},{60,8},
    // B   (bars 9-12)
    {62,4},{62,4},{64,4},{60,4},  {62,4},{64,2},{65,2},{64,4},{60,4},
    {62,4},{64,2},{65,2},{64,4},{62,4},  {60,4},{62,4},{55,8},
    // A'' (bars 13-16)
    {64,4},{64,4},{65,4},{67,4},  {67,4},{65,4},{64,4},{62,4},
    {60,4},{60,4},{62,4},{64,4},  {62,6},{60,2},{60,8},
};

// Harmony, one chord per half bar: 0 = C major, 1 = G major
static const uint8_t chords[32] = {
    0,0, 1,1, 0,0, 1,1,     // A
    0,0, 1,1, 0,0, 1,0,     // A'
    1,0, 1,0, 1,1, 0,1,     // B
    0,0, 1,1, 0,0, 1,0,     // A''
};

static const uint8_t bass_notes[2][2] = { {36, 43}, {43, 50} };      // root, fifth
static const uint8_t pad_notes[2][3]  = { {60, 64, 67}, {59, 62, 67} };
static const uint8_t arp_notes[2][4]  = { {72, 76, 79, 84}, {71, 74, 79, 83} };

// ---------------------------------------------------------------------------
// Synthesizer voices
// ---------------------------------------------------------------------------

typedef enum { W_SINE, W_TRI, W_SAW, W_PULSE, W_NOISE, W_HAT } wave_t;
typedef enum { ENV_OFF, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE } stage_t;

typedef struct {
    wave_t   wave;
    uint32_t phase, step;
    uint32_t duty;                  // pulse width (phase threshold)
    uint32_t step_min;              // pitch sweep floor (kick drum); 0 = no sweep
    int32_t  vib;                   // vibrato depth in phase-step units; 0 = none
    uint32_t noise;                 // noise generator state
    int32_t  prev;                  // last noise value (hi-hat high-pass)
    int32_t  env, att, dec, sus, rel;
    stage_t  stage;
    int32_t  vol;                   // 0-256
    int32_t  pan_l, pan_r;          // 0-256
} voice_t;

enum { V_LEAD, V_BASS, V_PAD0, V_PAD1, V_PAD2, V_ARP,
       V_KICK, V_SNARE_N, V_SNARE_T, V_HAT, V_CRASH, NUM_VOICES };

static voice_t  voices[NUM_VOICES];
static int16_t  sine_tab[256];
static uint32_t note_step[128];     // phase step per MIDI note
static uint32_t vib_phase, vib_step;
static bool     tables_ready = false;

static volatile bool     playing = false;
static bool              to_codec = true;    // rendering for the WM8960 (else for HDMI audio)
static volatile uint32_t step_no = 0;
static uint32_t sample_in_step = 0;
static uint     mel_idx = 0, mel_left = 0;
static int      last_chord = -1;

static uint32_t hz_to_step(float hz) {
    return (uint32_t)(hz * 4294967296.0f / SAMPLE_RATE);
}

static int32_t ms_to_rate(int ms) {
    int32_t samples = ms * (SAMPLE_RATE / 1000);
    return samples > 0 ? (65535 + samples - 1) / samples : 65535;
}

static void set_voice(int v, wave_t wave, int vol, int pan_l, int pan_r,
                      int att_ms, int dec_ms, int sus_pct, int rel_ms) {
    voice_t *x = &voices[v];
    x->wave = wave;
    x->vol = vol;
    x->pan_l = pan_l;
    x->pan_r = pan_r;
    x->att = ms_to_rate(att_ms);
    x->dec = ms_to_rate(dec_ms);
    x->sus = 65535 * sus_pct / 100;
    x->rel = ms_to_rate(rel_ms);
    x->duty = 0x80000000u;
    x->step_min = 0;
    x->vib = 0;
    if (!x->noise) x->noise = 0x12345u + (uint32_t)v * 7919u;
}

static void note_on(int v, int midi) {
    voice_t *x = &voices[v];
    if (midi <= 0 || midi > 127) { if (x->stage != ENV_OFF) x->stage = ENV_RELEASE; return; }
    x->step = note_step[midi];
    x->stage = ENV_ATTACK;
}

static void note_off(int v) {
    if (voices[v].stage != ENV_OFF) voices[v].stage = ENV_RELEASE;
}

// Drum and effect hits at a fixed pitch
static void hit(int v, float hz) {
    voices[v].step = hz_to_step(hz);
    voices[v].stage = ENV_ATTACK;
}

static inline int32_t wave_sample(voice_t *x) {
    uint32_t p = x->phase;
    switch (x->wave) {
        case W_SINE:  return sine_tab[p >> 24];
        case W_TRI: {
            int32_t t = (int32_t)(p >> 15);                     // 0-131071
            return (t < 65536 ? t : 131071 - t) - 32768;
        }
        case W_SAW:   return (int32_t)(p >> 16) - 32768;
        case W_PULSE: return (p < x->duty) ? 22000 : -22000;
        case W_NOISE:
        case W_HAT: {
            uint32_t n = x->noise;                              // xorshift32
            n ^= n << 13; n ^= n >> 17; n ^= n << 5;
            x->noise = n;
            int32_t s = (int16_t)(n >> 16);
            if (x->wave == W_HAT) {                             // brighter: high-pass
                int32_t d = (s - x->prev) / 2;
                x->prev = s;
                return d;
            }
            return s;
        }
    }
    return 0;
}

static inline void envelope(voice_t *x) {
    switch (x->stage) {
        case ENV_ATTACK:
            x->env += x->att;
            if (x->env >= 65535) { x->env = 65535; x->stage = ENV_DECAY; }
            break;
        case ENV_DECAY:
            x->env -= x->dec;
            if (x->env <= x->sus) {
                x->env = x->sus;
                x->stage = (x->sus > 0) ? ENV_SUSTAIN : ENV_OFF;
            }
            break;
        case ENV_RELEASE:
            x->env -= x->rel;
            if (x->env <= 0) { x->env = 0; x->stage = ENV_OFF; }
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Arrangement
// ---------------------------------------------------------------------------

static void setup_verse(int verse) {
    // Chord pad across the stereo field: left, centre, right
    set_voice(V_PAD0, W_SINE, 16, 230,  80, 300, 400, 70, 500);
    set_voice(V_PAD1, W_SINE, 16, 160, 160, 300, 400, 70, 500);
    set_voice(V_PAD2, W_SINE, 16,  80, 230, 300, 400, 70, 500);

    if (verse == 0) {
        set_voice(V_LEAD, W_TRI, 80, 180, 180, 8, 120, 70, 80);
        set_voice(V_BASS, W_TRI, 75, 190, 170, 3, 200, 45, 60);
        voices[V_ARP].stage = ENV_OFF;
    } else {
        set_voice(V_LEAD, W_PULSE, 62, 180, 180, 10, 150, 65, 100);
        voices[V_LEAD].duty = 0x40000000u;                      // 25% pulse
        set_voice(V_BASS, W_SAW, 58, 190, 170, 3, 180, 45, 60);
        set_voice(V_ARP,  W_SAW, 26,  70, 230, 2, 90, 0, 40);   // panned right

        set_voice(V_KICK,    W_SINE,  140, 200, 200, 1, 220, 0, 10);
        voices[V_KICK].step_min = hz_to_step(45.0f);            // pitch drops 150 -> 45 Hz
        set_voice(V_SNARE_N, W_NOISE,  38, 180, 200, 1, 130, 0, 20);
        set_voice(V_SNARE_T, W_SINE,   28, 180, 200, 1,  90, 0, 10);
        set_voice(V_HAT,     W_HAT,    40, 230, 110, 1,  35, 0, 10);   // panned left
        set_voice(V_CRASH,   W_NOISE,  34, 190, 210, 2, 1400, 0, 200);
    }
}

// Called at the start of every 16th-note step
static void sequencer_step(uint32_t s) {
    if (s < 2 * PASS_STEPS) {
        uint32_t verse = s / PASS_STEPS;
        uint32_t ps = s % PASS_STEPS;
        int tr = verse ? 2 : 0;                                 // verse 2: up a whole step

        if (ps == 0) {
            setup_verse((int)verse);
            mel_idx = 0;
            mel_left = 0;
            last_chord = -1;
            if (verse == 1) hit(V_CRASH, 1000.0f);              // crash into verse 2
        }

        // Melody
        if (mel_left == 0 && mel_idx < count_of(melody)) {
            const note_t *n = &melody[mel_idx++];
            note_on(V_LEAD, n->note ? n->note + tr : 0);
            mel_left = n->len;
            voices[V_LEAD].vib = verse ? (int32_t)(voices[V_LEAD].step / 160) : 0;
        }
        if (mel_left) mel_left--;

        // Harmony
        int ch = chords[ps / 8];
        if (ps % 8 == 0 && ch != last_chord) {
            for (int i = 0; i < 3; i++) note_on(V_PAD0 + i, pad_notes[ch][i] + tr);
            last_chord = ch;
        }
        if (ps % 4 == 0) note_on(V_BASS, bass_notes[ch][(ps / 4) % 2] + tr);

        // Verse 2 extras: arpeggio and drums
        if (verse == 1) {
            note_on(V_ARP, arp_notes[ch][ps % 4] + tr);
            uint32_t beat = ps % 16;
            if (beat == 0 || beat == 8) hit(V_KICK, 150.0f);
            if (beat == 4 || beat == 12) { hit(V_SNARE_N, 1000.0f); hit(V_SNARE_T, 185.0f); }
            if (beat % 2 == 0) hit(V_HAT, 1000.0f);
        }
    } else {
        // Ending: D major chord with a crash, then let everything ring out
        uint32_t e = s - 2 * PASS_STEPS;
        if (e == 0) {
            note_on(V_LEAD, 74);
            note_on(V_BASS, 38);
            note_on(V_PAD0, 62); note_on(V_PAD1, 66); note_on(V_PAD2, 69);
            note_off(V_ARP);
            hit(V_KICK, 150.0f);
            hit(V_CRASH, 1000.0f);
        }
        if (e == 16) {
            for (int v = 0; v < NUM_VOICES; v++) note_off(v);
        }
    }
}

// ---------------------------------------------------------------------------
// Rendering (called from the WM8960 DMA interrupt)
// ---------------------------------------------------------------------------

static void song_render(uint32_t *out, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        if (sample_in_step == 0) {
            if (step_no >= TOTAL_STEPS) {               // finished
                memset(&out[i], 0, (count - i) * sizeof(uint32_t));
                playing = false;
                if (to_codec) wm8960_set_source(NULL);
                return;
            }
            sequencer_step(step_no);
        }
        // Short gap before the next melody note, so repeated notes articulate
        if (sample_in_step == STEP_SAMPLES * 3 / 4 && mel_left == 0 &&
            step_no < 2 * PASS_STEPS) {
            note_off(V_LEAD);
        }

        vib_phase += vib_step;
        int32_t vib_lfo = sine_tab[vib_phase >> 24];            // +/-32767

        int32_t acc_l = 0, acc_r = 0;
        for (int v = 0; v < NUM_VOICES; v++) {
            voice_t *x = &voices[v];
            if (x->stage == ENV_OFF) continue;

            int32_t s = wave_sample(x);
            envelope(x);
            s = (int32_t)(((int64_t)s * x->env) >> 16) * x->vol >> 8;
            acc_l += s * x->pan_l >> 8;
            acc_r += s * x->pan_r >> 8;

            uint32_t st = x->step;
            if (x->vib) st += (uint32_t)((x->vib * vib_lfo) >> 15);
            x->phase += st;
            if (x->step_min && x->step > x->step_min) x->step -= x->step >> 11;  // kick pitch drop
        }

        if (acc_l > 32767) acc_l = 32767; else if (acc_l < -32768) acc_l = -32768;
        if (acc_r > 32767) acc_r = 32767; else if (acc_r < -32768) acc_r = -32768;
        out[i] = ((uint32_t)(uint16_t)acc_l << 16) | (uint16_t)acc_r;

        if (++sample_in_step == STEP_SAMPLES) {
            sample_in_step = 0;
            step_no++;
        }
    }
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

// Reset the song to its start (tables built on first use)
static void song_reset(void) {

    if (!tables_ready) {
        for (int i = 0; i < 256; i++) {
            sine_tab[i] = (int16_t)(32767.0f * sinf(2.0f * 3.14159265f * i / 256.0f));
        }
        for (int n = 0; n < 128; n++) {
            note_step[n] = hz_to_step(440.0f * powf(2.0f, (n - 69) / 12.0f));
        }
        vib_step = hz_to_step(5.5f);            // vibrato rate
        tables_ready = true;
    }

    memset(voices, 0, sizeof(voices));
    step_no = 0;
    sample_in_step = 0;
    mel_idx = 0;
    mel_left = 0;
    last_chord = -1;
    vib_phase = 0;
}

void song_play(void) {
    wm8960_set_source(NULL);                    // stop rendering while resetting
    song_reset();
    to_codec = true;
    playing = true;
    wm8960_set_source(song_render);
}

void song_play_external(void) {
    wm8960_silence();                           // the WM8960 stops: one song at a time
    song_reset();
    to_codec = false;
    playing = true;
}

void song_render_samples(uint32_t *out, unsigned count) {
    song_render(out, count);
}

void song_stop(void) {
    if (playing) {
        if (to_codec) wm8960_set_source(NULL);
        playing = false;
    }
}

bool song_playing(void) { return playing; }

uint32_t song_elapsed_ms(void) {
    return (uint32_t)((uint64_t)step_no * STEP_SAMPLES * 1000 / SAMPLE_RATE);
}

uint32_t song_length_ms(void) {
    return (uint32_t)((uint64_t)TOTAL_STEPS * STEP_SAMPLES * 1000 / SAMPLE_RATE);
}

const char *song_title(void) { return "Ode to Joy (Beethoven, 1824)"; }
