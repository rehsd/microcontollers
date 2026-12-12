#include <string.h>
#include "console.h"
#include "song.h"
#include "hdmi_audio.h"
#include "faultlog.h"

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#include "pico.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "hardware/structs/nvic.h"
#define RAMFUNC(name) __not_in_flash_func(name)     // runs in the video interrupt
#define HAVE_IRQ 1
#else
#define RAMFUNC(name) name
#define HAVE_IRQ 0
#endif

// The video interrupt has only ~9 us to spare per line once audio is on, and
// encoding an island takes most of a line's time. Doing it there made lines go
// out late, and a late line wedged the video stream. So a low-priority
// interrupt (the "builder") encodes finished islands up to ISL_AHEAD lines
// ahead, and the video interrupt only copies one in (~1 us). If the builder
// ever falls behind, that line gets a null island: the picture is never at risk.
#define ISL_AHEAD           48              // ~1.5 ms of lines
static uint32_t isl[ISL_AHEAD][HDMI_AUDIO_ISLAND_WORDS];
static uint16_t isl_v[ISL_AHEAD];           // which scanline each slot was built for
static volatile uint32_t made;              // lines built so far (sequence numbers 0..made-1)
static volatile uint32_t taken;             // lines the video interrupt has asked for
static volatile uint16_t last_v;            // scanline of the most recent request
static volatile bool     primed;            // the first built island has gone out

static uint32_t null_isl[2][HDMI_AUDIO_ISLAND_WORDS];  // fallback, per vsync level

static unsigned v_total = 525, vs_first = 10, vs_lines = 2;
static bool null_only = false;              // diagnostic: null packets instead of samples
static int  build_irq = -1;

static volatile uint32_t underruns;         // lines that got a null island (after priming)
static volatile uint32_t build_us;          // time spent building (for the load figure)
static volatile uint32_t budget_hits;       // builder runs cut short by its time budget

// The builder is woken every WAKE_LINES lines (~0.5 ms) and works at most
// BUDGET_US each time: never more than ~60% of core 0, so the console and
// everything else keep running even if building can't keep up (those lines
// then go out with null islands: a gap in the sound, never in the picture).
#define WAKE_LINES          16
#define BUDGET_US           300

// Audio clock: fs = 25.2 MHz * N / (128 * CTS) = 48 kHz exactly
#define ACR_N               6144
#define ACR_CTS             25200
#define ACR_EVERY_LINES     32              // ~984 per second; the ideal is 128 * fs / N = 1000

// Blanking lines that carry the once-a-frame InfoFrames (just after vsync)
#define LINE_AVI            12
#define LINE_SPD            13
#define LINE_AIF            14

enum { SLOT_NULL, SLOT_ACR, SLOT_AVI, SLOT_SPD, SLOT_AIF, SLOT_COUNT };

// Second packet of each island, encoded once: [slot][vsync level]
static uint32_t second[SLOT_COUNT][2][HDMI_PACKET_WORDS];
static uint32_t guard[2];                   // guard band word per vsync level (hsync low)

// Each audio sample packet carries 4 samples (layout 0 has four sample
// subpackets), so only ~12,000 lines a second need an island encoded; the
// rest get islands assembled from pre-encoded pieces.
#define SAMPLES_PER_PACKET  4
#define PCM_BLOCK           64              // song samples rendered at a time
static uint32_t pcm[PCM_BLOCK];
static unsigned pcm_pos = PCM_BLOCK;
static unsigned pending;                    // samples due but not yet sent
static uint32_t null_first[2][HDMI_PACKET_WORDS];  // null packet as an island's first packet

static uint32_t acc;                        // sample-rate accumulator (48000 in, 31500 out per line)
static uint32_t frame;                      // IEC 60958 frame number of the next sample (0-191)
static uint32_t acr_count;
static volatile uint32_t sent;

void hdmi_audio_init(unsigned lines_per_frame, unsigned vsync_first, unsigned vsync_lines) {
    v_total = lines_per_frame;
    vs_first = vsync_first;
    vs_lines = vsync_lines;

    hdmi_island_init();
    hdmi_packet_t p[SLOT_COUNT];
    hdmi_null_packet(&p[SLOT_NULL]);
    hdmi_acr_packet(&p[SLOT_ACR], ACR_N, ACR_CTS);
    hdmi_avi_infoframe(&p[SLOT_AVI]);
    hdmi_spd_infoframe(&p[SLOT_SPD], "shred", "shred OS " CURRENT_BUILD_VERSION);
    hdmi_audio_infoframe(&p[SLOT_AIF]);
    for (int vs = 0; vs < 2; vs++) {
        guard[vs] = hdmi_guard_word(vs, false);
        for (int s = 0; s < SLOT_COUNT; s++)
            hdmi_encode_packet(second[s][vs], &p[s], vs, false, false);    // not the island's first packet
        hdmi_encode_packet(null_first[vs], &p[SLOT_NULL], vs, false, true);
        uint32_t *n = null_isl[vs];                 // two null packets
        n[0] = n[1] = guard[vs];
        memcpy(&n[2], null_first[vs], sizeof null_first[vs]);
        memcpy(&n[2 + HDMI_PACKET_WORDS], second[SLOT_NULL][vs], sizeof second[SLOT_NULL][vs]);
        n[HDMI_AUDIO_ISLAND_WORDS - 2] = n[HDMI_AUDIO_ISLAND_WORDS - 1] = guard[vs];
    }
}

static uint32_t next_sample(void) {
    if (pcm_pos >= PCM_BLOCK) {
        if (!song_playing()) song_play_external();  // loop the song
        song_render_samples(pcm, PCM_BLOCK);
        pcm_pos = 0;
    }
    return pcm[pcm_pos++];
}

// Build the island for scanline v into out
static void build_island(uint32_t *out, unsigned v) {
    bool vsl = !(v >= vs_first && v < vs_first + vs_lines);    // vsync level (active low)
    int vs = vsl ? 1 : 0;

    // 48,000 samples due every 31,500 lines; send them 4 at a time
    acc += HDMI_AUDIO_RATE;
    while (acc >= HDMI_LINE_RATE) {
        acc -= HDMI_LINE_RATE;
        pending++;
    }

    out[0] = out[1] = guard[vs];
    if (pending >= SAMPLES_PER_PACKET) {
        uint32_t smp[SAMPLES_PER_PACKET];
        for (int k = 0; k < SAMPLES_PER_PACKET; k++) smp[k] = next_sample();
        pending -= SAMPLES_PER_PACKET;
        hdmi_packet_t p;
        int n = null_only ? 0 : SAMPLES_PER_PACKET;
        hdmi_audio_sample_packet(&p, smp, n, (int)frame);
        if (null_only) p.header[0] = 0;             // a null packet instead
        frame = (frame + (uint32_t)n) % 192;
        sent += (uint32_t)n;
        hdmi_encode_packet(&out[2], &p, vsl, false, true);
    } else {
        memcpy(&out[2], null_first[vs], sizeof null_first[vs]);
    }

    int slot;
    if (v == LINE_AVI)      slot = SLOT_AVI;
    else if (v == LINE_SPD) slot = SLOT_SPD;
    else if (v == LINE_AIF) slot = SLOT_AIF;
    else if (++acr_count >= ACR_EVERY_LINES) {
        acr_count = 0;
        slot = SLOT_ACR;
    } else {
        slot = SLOT_NULL;
    }
    memcpy(&out[2 + HDMI_PACKET_WORDS], second[slot][vs], sizeof second[slot][vs]);
    out[HDMI_AUDIO_ISLAND_WORDS - 2] = out[HDMI_AUDIO_ISLAND_WORDS - 1] = guard[vs];
}

// The builder (low-priority interrupt): keep ISL_AHEAD lines built
static void builder(void) {
#if HAVE_IRQ
    // Never busy more than half the time: rest at least as long as the last run
    static uint32_t last_end, last_len;
    uint32_t t0 = time_us_32();
    if (t0 - last_end < last_len) return;
#endif
    for (;;) {
        // Where the video interrupt is now (read together)
#if HAVE_IRQ
        uint32_t irq = save_and_disable_interrupts();
#endif
        uint32_t t = taken, m = made;
        unsigned v_now = last_v;
#if HAVE_IRQ
        restore_interrupts(irq);
#endif
        if (t == 0) break;                          // video hasn't asked yet: we don't know the line
        if (m < t + 1) {                            // fell behind (or first time): start just ahead
            m = t + 1;
            made = m;
        }
        if (m >= t + ISL_AHEAD) break;              // far enough ahead
#if HAVE_IRQ
        if (time_us_32() - t0 > BUDGET_US) { budget_hits++; break; }
#endif
        // Request t - 1 was for scanline v_now, so sequence m is m - t + 1 lines later
        unsigned v = (v_now + (m - t) + 1) % v_total;
        uint slot = m % ISL_AHEAD;
        build_island(isl[slot], v);
        isl_v[slot] = (uint16_t)v;
        __asm__ volatile("" ::: "memory");          // built before it is published
        made = m + 1;
    }
#if HAVE_IRQ
    uint32_t t1 = time_us_32();
    build_us += t1 - t0;
    last_end = t1;
    last_len = t1 - t0;
    faultlog.t_build = t1;                          // for the boot report if the test hangs
    faultlog.n_build++;
    faultlog.taken = taken;
    faultlog.made = made;
#endif
}

// Measure the builder's costs on this board (call with audio off; it
// disturbs the song, which hdmi_audio_start() then resets)
void hdmi_audio_bench(float *us_per_packet, float *us_per_sample) {
#if HAVE_IRQ
    static uint32_t scratch[HDMI_AUDIO_ISLAND_WORDS];
    song_play_external();
    uint32_t smp[SAMPLES_PER_PACKET] = { 0x12345678, 0x0F0F1234, 0x7FFF8000, 0x00010002 };
    hdmi_packet_t p;
    uint32_t t0 = time_us_32();
    for (int i = 0; i < 200; i++) {
        hdmi_audio_sample_packet(&p, smp, SAMPLES_PER_PACKET, i % 192);
        hdmi_encode_packet(&scratch[2], &p, true, false, true);
        smp[0] += 0x00010003;
    }
    uint32_t t1 = time_us_32();
    for (int i = 0; i < 4800 / PCM_BLOCK; i++) song_render_samples(pcm, PCM_BLOCK);
    uint32_t t2 = time_us_32();
    *us_per_packet = (t1 - t0) / 200.0f;
    *us_per_sample = (t2 - t1) / 4800.0f;
    song_stop();
#else
    *us_per_packet = *us_per_sample = 0;
#endif
}

void hdmi_audio_start(void) {
    pcm_pos = PCM_BLOCK;
    pending = 0;
    acc = 0;
    frame = 0;
    acr_count = 0;
    sent = 0;
    underruns = 0;
    build_us = 0;
    budget_hits = 0;
    made = taken = 0;
    primed = false;
    song_play_external();
#if HAVE_IRQ
    if (build_irq < 0) {
        build_irq = user_irq_claim_unused(true);
        irq_set_exclusive_handler((uint)build_irq, builder);
        irq_set_priority((uint)build_irq, PICO_LOWEST_IRQ_PRIORITY);
    }
    irq_set_enabled((uint)build_irq, true);
#endif
}

void hdmi_audio_stop(void) {
#if HAVE_IRQ
    if (build_irq >= 0) irq_set_enabled((uint)build_irq, false);
#endif
    song_stop();
}

uint32_t hdmi_audio_samples_sent(void) { return sent; }
uint32_t hdmi_audio_underruns(void)    { return underruns; }
uint32_t hdmi_audio_build_us(void)     { return build_us; }
uint32_t hdmi_audio_budget_hits(void)  { return budget_hits; }
void     hdmi_audio_null_only(bool on) { null_only = on; }

// Video interrupt: copy in this line's island (built ahead), or a null island
void __attribute__((optimize("no-tree-loop-distribute-patterns")))
RAMFUNC(hdmi_audio_line)(uint32_t island[HDMI_AUDIO_ISLAND_WORDS], unsigned v, bool vsync_level) {
    uint32_t t = taken;
    uint slot = t % ISL_AHEAD;
    const uint32_t *src;
    if (made > t && isl_v[slot] == v) {
        src = isl[slot];
        primed = true;
    } else {
        src = null_isl[vsync_level ? 1 : 0];
        if (primed) underruns++;
    }
    for (int i = 0; i < HDMI_AUDIO_ISLAND_WORDS; i++) island[i] = src[i];
    last_v = (uint16_t)v;
    taken = t + 1;
#if HAVE_IRQ
    // Wake the builder every WAKE_LINES lines (set the NVIC directly:
    // irq_set_pending() is in flash)
    if ((t % WAKE_LINES) == 0) nvic_hw->ispr[build_irq / 32] = 1u << (build_irq % 32);
#endif
}
