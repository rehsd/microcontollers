#include <string.h>
#include "hdmi_island.h"

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#include "pico.h"
#define RAMFUNC(name) __not_in_flash_func(name)     // the audio path runs in the video interrupt
#else
#define RAMFUNC(name) name
#endif

// TERC4: 4-bit value -> 10-bit symbol (HDMI 1.4 spec, table 5-10)
static const uint16_t terc4[16] = {
    0x29C, 0x263, 0x2E4, 0x2E2, 0x171, 0x11E, 0x18E, 0x13C,
    0x2CC, 0x139, 0x19C, 0x2C6, 0x28E, 0x271, 0x163, 0x2C3,
};

static uint32_t lane0[16], lane1[16], lane2[16];    // TERC4 already shifted into each lane
static uint32_t spread4[256];                       // byte bit j -> bit 4j (8 clocks' nibble bit)
static uint8_t  bch_tab[256];                       // byte-at-a-time BCH (x^8 + x^7 + x^6 + 1)
static bool     tables_ready = false;

void hdmi_island_init(void) {
    if (tables_ready) return;
    for (int i = 0; i < 16; i++) {
        lane0[i] = terc4[i];
        lane1[i] = (uint32_t)terc4[i] << 10;
        lane2[i] = (uint32_t)terc4[i] << 20;
    }
    for (int b = 0; b < 256; b++) {
        uint32_t w = 0;
        for (int j = 0; j < 8; j++) if (b & (1 << j)) w |= 1u << (4 * j);
        spread4[b] = w;
        // Bits enter LSB first; the parity register shifts right, feedback 0x83
        uint8_t e = (uint8_t)b;
        for (int j = 0; j < 8; j++) e = (uint8_t)((e >> 1) ^ ((e & 1) ? 0x83 : 0));
        bch_tab[b] = e;
    }
    tables_ready = true;
}

uint32_t hdmi_terc4(uint8_t nibble) {
    return terc4[nibble & 0x0F];
}

uint32_t hdmi_guard_word(bool vsync, bool hsync) {
    // Channel 0: TERC4(1, 1, VSYNC, HSYNC); channels 1 and 2 fixed
    return terc4[0xC | (vsync ? 2 : 0) | (hsync ? 1 : 0)] |
           (HDMI_DATA_GUARD_CH12 << 10) | (HDMI_DATA_GUARD_CH12 << 20);
}

static inline uint8_t RAMFUNC(bch_bytes)(const uint8_t *d, int n) {
    uint8_t e = 0;
    for (int i = 0; i < n; i++) e = bch_tab[e ^ d[i]];
    return e;
}

// Even bits of a 64-bit value packed into 32 bits (bit 2i -> bit i)
static inline uint32_t RAMFUNC(even_bits)(uint64_t x) {
    x &= 0x5555555555555555ull;
    x = (x | (x >> 1))  & 0x3333333333333333ull;
    x = (x | (x >> 2))  & 0x0F0F0F0F0F0F0F0Full;
    x = (x | (x >> 4))  & 0x00FF00FF00FF00FFull;
    x = (x | (x >> 8))  & 0x0000FFFF0000FFFFull;
    x = (x | (x >> 16)) & 0x00000000FFFFFFFFull;
    return (uint32_t)x;
}

void RAMFUNC(hdmi_encode_packet)(uint32_t out[HDMI_PACKET_WORDS], const hdmi_packet_t *p,
                                  bool vsync, bool hsync, bool first) {
    if (!tables_ready) hdmi_island_init();
    uint8_t hv = (uint8_t)((vsync ? 2 : 0) | (hsync ? 1 : 0));

    // Header + parity: 32 bits, one per clock on channel 0 (bit 2)
    uint32_t hdr = p->header[0] | ((uint32_t)p->header[1] << 8) | ((uint32_t)p->header[2] << 16);
    hdr |= (uint32_t)bch_bytes(p->header, 3) << 24;

    // Subpackets: 7 body bytes + parity = 64 bits; even bits go on channel 1,
    // odd bits on channel 2, subpacket k in nibble bit k
    uint32_t ev[4], od[4];
    for (int k = 0; k < 4; k++) {
        const uint8_t *b = &p->body[k * 7];
        uint64_t s = 0;
        for (int i = 6; i >= 0; i--) s = (s << 8) | b[i];
        s |= (uint64_t)bch_bytes(b, 7) << 56;
        ev[k] = even_bits(s);
        od[k] = even_bits(s >> 1);
    }

    for (int g = 0; g < 4; g++) {                   // 8 clocks at a time
        int sh = 8 * g;
        uint32_t n1 = spread4[(ev[0] >> sh) & 0xFF]        | spread4[(ev[1] >> sh) & 0xFF] << 1 |
                      spread4[(ev[2] >> sh) & 0xFF] << 2   | spread4[(ev[3] >> sh) & 0xFF] << 3;
        uint32_t n2 = spread4[(od[0] >> sh) & 0xFF]        | spread4[(od[1] >> sh) & 0xFF] << 1 |
                      spread4[(od[2] >> sh) & 0xFF] << 2   | spread4[(od[3] >> sh) & 0xFF] << 3;
        for (int j = 0; j < 8; j++) {
            int i = sh + j;
            uint8_t c0 = (uint8_t)(hv | ((hdr >> i) & 1) << 2 | ((first && i == 0) ? 0 : 8));
            out[i] = lane0[c0] | lane1[(n1 >> (4 * j)) & 15] | lane2[(n2 >> (4 * j)) & 15];
        }
    }
}

void hdmi_encode_island(uint32_t out[HDMI_ISLAND_WORDS], const hdmi_packet_t *p, bool vsync, bool hsync) {
    uint32_t guard = hdmi_guard_word(vsync, hsync);
    out[0] = out[1] = guard;
    hdmi_encode_packet(&out[2], p, vsync, hsync, true);
    out[HDMI_ISLAND_WORDS - 2] = out[HDMI_ISLAND_WORDS - 1] = guard;
}

// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------

// InfoFrame checksum: header + PB1..PBlen + checksum add up to 0
static void infoframe_checksum(hdmi_packet_t *p) {
    uint8_t sum = 0;
    for (int i = 0; i < 3; i++) sum += p->header[i];
    for (int i = 1; i <= p->header[2]; i++) sum += p->body[i];
    p->body[0] = (uint8_t)(0x100 - sum);
}

void hdmi_avi_infoframe(hdmi_packet_t *p) {
    memset(p, 0, sizeof *p);
    p->header[0] = 0x82;            // InfoFrame type: AVI
    p->header[1] = 0x02;            // version 2
    p->header[2] = 13;              // length (PB1-PB13)
    uint8_t *pb = p->body;
    pb[1] = 0x00 << 5 |             // Y: RGB
            1 << 4 |                // A0: active format information present
            0 << 2 |                // B: no bar data
            2;                      // S: underscanned (computer picture: show it all)
    pb[2] = 0 << 6 |                // C: no colorimetry data
            1 << 4 |                // M: 4:3 picture
            8;                      // R: active format = same as picture
    pb[3] = 1 << 7 |                // ITC: IT content (a TV should use its PC/game mode, no processing)
            2 << 2;                 // Q: full-range RGB (0-255), as we send
    pb[4] = 1;                      // VIC 1: 640x480p 59.94/60 Hz
    pb[5] = 0;                      // CN: graphics; no pixel repetition
    // PB6-PB13: bar data, unused
    infoframe_checksum(p);
}

void hdmi_spd_infoframe(hdmi_packet_t *p, const char *vendor, const char *product) {
    memset(p, 0, sizeof *p);
    p->header[0] = 0x83;            // InfoFrame type: Source Product Description
    p->header[1] = 0x01;            // version 1
    p->header[2] = 25;              // length (PB1-PB25)
    uint8_t *pb = p->body;
    for (int i = 0; i < 8 && vendor[i]; i++) pb[1 + i] = (uint8_t)vendor[i];      // PB1-PB8
    for (int i = 0; i < 16 && product[i]; i++) pb[9 + i] = (uint8_t)product[i];   // PB9-PB24
    pb[25] = 0x09;                  // source: PC general
    infoframe_checksum(p);
}

void hdmi_audio_infoframe(hdmi_packet_t *p) {
    memset(p, 0, sizeof *p);
    p->header[0] = 0x84;            // InfoFrame type: Audio
    p->header[1] = 0x01;            // version 1
    p->header[2] = 10;              // length (PB1-PB10)
    p->body[1] = 0x01;              // coding type: from the stream; 2 channels (count - 1)
    p->body[2] = 0x00;              // sample rate and size: from the stream
    p->body[4] = 0x00;              // speaker placement: front left / front right
    infoframe_checksum(p);
}

void hdmi_acr_packet(hdmi_packet_t *p, uint32_t n, uint32_t cts) {
    memset(p, 0, sizeof *p);
    p->header[0] = 0x01;            // Audio Clock Regeneration
    for (int k = 0; k < 4; k++) {   // all four subpackets carry the same values
        uint8_t *sb = &p->body[k * 7];
        sb[1] = (uint8_t)((cts >> 16) & 0x0F);
        sb[2] = (uint8_t)(cts >> 8);
        sb[3] = (uint8_t)cts;
        sb[4] = (uint8_t)((n >> 16) & 0x0F);
        sb[5] = (uint8_t)(n >> 8);
        sb[6] = (uint8_t)n;
    }
}

void hdmi_null_packet(hdmi_packet_t *p) {
    memset(p, 0, sizeof *p);
}

// IEC 60958 consumer channel status (bit n of the 192-frame block, LSB of
// byte 0 first): bit 2 = no copyright asserted, bits 24-27 = 0010 (48 kHz),
// bits 32-35 = word length 16 bits
static inline int RAMFUNC(cstatus_bit)(int frame) {
    return frame == 2 || frame == 25 || frame == 33;
}

static inline uint32_t RAMFUNC(parity24)(uint32_t x) {
    x &= 0xFFFFFF;
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return x & 1;
}

void RAMFUNC(hdmi_audio_sample_packet)(hdmi_packet_t *p, const uint32_t *samples, int n, int frame) {
    for (unsigned i = 0; i < sizeof p->body; i++) p->body[i] = 0;     // not memset: it lives in flash
    p->header[0] = p->header[1] = p->header[2] = 0;
    p->header[0] = 0x02;                            // audio sample packet
    p->header[1] = (uint8_t)((1u << n) - 1);        // layout 0 (2 channels); sample_present bits
    uint8_t bflags = 0;
    for (int k = 0; k < n; k++) {
        int f = (frame + k) % 192;
        if (f == 0) bflags |= (uint8_t)(1u << k);   // B: this sample starts a channel-status block
        uint32_t l = ((uint32_t)(samples[k] >> 16) << 8) & 0xFFFFFF;       // 16-bit left-justified in 24
        uint32_t r = ((uint32_t)(samples[k] & 0xFFFF) << 8) & 0xFFFFFF;
        uint32_t c = (uint32_t)cstatus_bit(f);
        uint8_t *sb = &p->body[k * 7];
        sb[0] = (uint8_t)l; sb[1] = (uint8_t)(l >> 8); sb[2] = (uint8_t)(l >> 16);
        sb[3] = (uint8_t)r; sb[4] = (uint8_t)(r >> 8); sb[5] = (uint8_t)(r >> 16);
        // V = 0 (valid), U = 0, C, P = even parity over sample + V + U + C
        uint32_t pl = parity24(l) ^ c, pr = parity24(r) ^ c;
        sb[6] = (uint8_t)(c << 2 | pl << 3 | c << 6 | pr << 7);
    }
    p->header[2] = (uint8_t)(bflags << 4);          // sample_flat bits stay 0
}
