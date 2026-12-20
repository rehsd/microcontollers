#ifndef HDMI_ISLAND_H
#define HDMI_ISLAND_H

// HDMI data island encoding for the HSTX video output (video.c).
//
// DVI sends only pixels and sync. HDMI adds "data islands" in the blanking
// time: small packets (InfoFrames, audio) sent with TERC4 coding, framed by a
// preamble and guard bands. Seeing them is what tells a monitor or TV the
// signal is HDMI. Active lines also gain a video preamble and guard band.
//
// A packet is a 3-byte header plus 28 body bytes, sent over 32 pixel clocks:
// channel 0 carries the header (one bit per clock) along with HSYNC/VSYNC,
// channels 1 and 2 carry the body as four 7-byte subpackets. Each part gets a
// BCH error-correcting byte. An island = guard band (2 clocks) + packets
// (32 each) + guard band (2); one HSTX raw word per clock, lane 0 in bits
// 0-9, lane 1 in 10-19, lane 2 in 20-29.
//
// The encoder is table-driven (about 1 us per packet at 252 MHz). Audio
// islands are built ahead of time by a low-priority interrupt (hdmi_audio.c),
// and the video interrupt only copies each line's island.

#include <stdbool.h>
#include <stdint.h>

#define HDMI_PACKET_WORDS   32
#define HDMI_ISLAND_WORDS   (2 + HDMI_PACKET_WORDS + 2)    // one-packet island: 36

// 10-bit symbols (bit 0 is sent first), as in video.c's TMDS_CTRL_xx
#define HDMI_VIDEO_GUARD_CH0    0x2CCu      // video guard band: ch0 and ch2
#define HDMI_VIDEO_GUARD_CH1    0x133u      //                   ch1
#define HDMI_DATA_GUARD_CH12    0x133u      // data island guard band: ch1 and ch2

// Packet: header[3] (HB0-HB2) and body[28] (PB0-PB27, or four 7-byte subpackets)
typedef struct {
    uint8_t header[3];
    uint8_t body[28];
} hdmi_packet_t;

// Build the lookup tables (called automatically by the functions below the
// first time; call it once at start-up to keep that out of an interrupt)
void hdmi_island_init(void);

// TERC4 code for a 4-bit value
uint32_t hdmi_terc4(uint8_t nibble);

// Guard band word for the given sync levels (two of them start and end every island)
uint32_t hdmi_guard_word(bool vsync, bool hsync);

// Encode one packet: 32 raw words. first = it's the island's first packet
// (channel 0 bit 3 is 0 on that packet's first clock only).
void hdmi_encode_packet(uint32_t out[HDMI_PACKET_WORDS], const hdmi_packet_t *p,
                        bool vsync, bool hsync, bool first);

// Encode one packet as a complete one-packet island (36 words)
void hdmi_encode_island(uint32_t out[HDMI_ISLAND_WORDS], const hdmi_packet_t *p, bool vsync, bool hsync);

// --- Packets ----------------------------------------------------------------

// AVI InfoFrame for 640x480 at 59.94/60 Hz (CTA-861 VIC 1): RGB, full range,
// 4:3, IT content (graphics), no pixel repetition
void hdmi_avi_infoframe(hdmi_packet_t *p);

// Source Product Description InfoFrame: vendor (up to 8 characters) and
// product (up to 16); some TVs show these as the input's name
void hdmi_spd_infoframe(hdmi_packet_t *p, const char *vendor, const char *product);

// Audio InfoFrame: 2-channel LPCM, sample rate and size taken from the stream
void hdmi_audio_infoframe(hdmi_packet_t *p);

// Audio Clock Regeneration: lets the sink rebuild the audio clock from the
// pixel clock (fs = f_pixel * N / (128 * CTS))
void hdmi_acr_packet(hdmi_packet_t *p, uint32_t n, uint32_t cts);

// Null packet (header type 0): fills a slot when nothing else is due
void hdmi_null_packet(hdmi_packet_t *p);

// Audio sample packet, 2-channel layout: n = 1-4 stereo samples, each packed
// as (left << 16) | right (16-bit signed). frame = IEC 60958 frame number
// (0-191) of the first sample; frame 0 starts a channel-status block.
void hdmi_audio_sample_packet(hdmi_packet_t *p, const uint32_t *samples, int n, int frame);

#endif // HDMI_ISLAND_H
