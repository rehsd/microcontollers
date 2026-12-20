#ifndef HDMI_AUDIO_H
#define HDMI_AUDIO_H

// Audio over HDMI: 48 kHz, 16-bit stereo LPCM in the video signal's blanking.
//
// Every scanline carries one data island with two packets:
//   1. an audio sample packet with 4 samples, on the lines where 4 are due
//      (12,000 a second; 800 samples per frame), otherwise a null packet
//   2. one of: AVI / SPD / Audio InfoFrame (once a frame each), Audio Clock
//      Regeneration (about every millisecond: N = 6144, CTS = 25200 for the
//      25.2 MHz pixel clock), or a null packet
// video.c places the island in the horizontal sync pulse and calls
// hdmi_audio_line() from its interrupt for every line. Samples come from the
// demo song (song.c), restarted when it ends. A low-priority interrupt
// builds the islands up to ~1.5 ms ahead, within a time budget (at most ~60%
// of core 0); the video interrupt only copies each line's island in.

#include <stdbool.h>
#include <stdint.h>
#include "hdmi_island.h"

#define HDMI_AUDIO_ISLAND_WORDS  (2 + 2 * HDMI_PACKET_WORDS + 2)   // 68

#define HDMI_AUDIO_RATE     48000
#define HDMI_LINE_RATE      31500           // 25.2 MHz / 800 clocks per line

// Prepare the fixed packets (call before the video interrupt needs them).
// The frame's line count and vsync lines let islands be built ahead of time.
void hdmi_audio_init(unsigned lines_per_frame, unsigned vsync_first, unsigned vsync_lines);

// Measure the cost of one 4-sample packet and of one song sample (audio off)
void hdmi_audio_bench(float *us_per_packet, float *us_per_sample);
#define HDMI_AUDIO_PACKETS_PER_SEC  (HDMI_AUDIO_RATE / 4)

// Start the song from the beginning and reset the stream counters
void hdmi_audio_start(void);

// Island for scanline v (0 = first front-porch line of the frame), placed in
// the horizontal sync pulse: hsync level low, vsync level as given
void hdmi_audio_line(uint32_t island[HDMI_AUDIO_ISLAND_WORDS], unsigned v, bool vsync_level);

// Stop rendering (after video.c has stopped sending audio islands)
void hdmi_audio_stop(void);

uint32_t hdmi_audio_samples_sent(void);    // since hdmi_audio_start (for the test's report)
uint32_t hdmi_audio_underruns(void);       // lines sent with a null island (builder behind)
uint32_t hdmi_audio_build_us(void);        // microseconds spent building islands
uint32_t hdmi_audio_budget_hits(void);     // builder runs cut short by its time budget
// Diagnostic: send null packets in place of audio samples (same islands, no sound)
void hdmi_audio_null_only(bool on);       // samples sent as silence because the ring was empty

#endif // HDMI_AUDIO_H
