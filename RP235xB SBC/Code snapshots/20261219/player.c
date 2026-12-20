#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "fs.h"
#include "psramctl.h"
#include "ppool.h"
#include "wm8960.h"
#include "song.h"
#include "console.h"
#include "minimp3.h"
#include "player.h"

#define OUT_RATE        WM8960_SAMPLE_RATE      // 48000

// Ring of output frames (L << 16 | R, 48 kHz) and the file read buffer: in
// PSRAM, or smaller ones from the heap without PSRAM
#define RING_PSRAM      65536                   // frames: 256 KB, 1.37 s
#define READ_PSRAM      8192                    // bytes per file read
#define RING_HEAP       4096                    // frames: 16 KB, 85 ms
#define READ_HEAP       4096

// (the PSRAM ones borrowed from the PSRAM pool while something plays, ppool.c)
static uint8_t *psram_block;                    // the ring, the read buffer, then MP3's memory if wanted

// MP3 decoder memory (~27 KB): from the heap while an MP3 plays (fastest),
// or from PSRAM if the heap is short
typedef struct {
    mp3dec_t dec;
    int16_t  pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
} mp3_state_t;
#define MP3_SCRATCH_MAX 17408                   // >= sizeof(mp3dec_scratch_t), checked at play
#define PSRAM_BLOCK     (RING_PSRAM * 4 + READ_PSRAM + sizeof(mp3_state_t) + MP3_SCRATCH_MAX)
void *mp3_scratch;                              // used by mp3dec.c
size_t mp3dec_scratch_size(void);

static uint32_t *ring;
static uint32_t  ring_mask;
static uint8_t  *rbuf;
static uint32_t  rbuf_size;
static bool      heap_buffers;
static mp3_state_t *mp3;
static bool      mp3_heap;

static volatile uint32_t wr, rd;                // free-running frame counts
static volatile bool     paused;
static volatile uint32_t underruns;             // frames sent as silence while playing
static volatile uint32_t frames_out;            // output frames handed to the codec

// File and format
typedef enum { FMT_WAV, FMT_MP3 } file_fmt_t;
static file_fmt_t fmt;
static FIL      file;
static bool     active, eof, fail;
static char     name[64];
static bool     announce;       // say "finished" on the consoles (the 'play' command; not shredx's Media Player)
static uint32_t rate;                           // input sample rate
static uint16_t channels, bits, block;          // WAV: block = bytes per input frame
static bool     is_float;
static uint32_t data_left;                      // bytes still to read from the file
static uint32_t data_bytes;                     // total sample/stream bytes

// A stream instead of a file (radio.c): MP3 bytes from a function
static bool     streaming;
static size_t (*stream_read)(uint8_t *buf, size_t max);    // what's there now (0: nothing yet)
static bool   (*stream_ended)(void);                        // no more will come
static void   (*stream_poll)(void);                         // between frames: let it fetch more

// MP3 stream state
static uint32_t in_len, in_pos;                 // compressed bytes in rbuf, next to decode
static int      kbps;                           // bitrate of the first frame
static bool     vbr;                            // bitrate changed between frames
static uint32_t decode_us, decoded_frames;      // for the decoder load figure
static uint32_t bad_frames;
static uint32_t frame_bytes_total;              // compressed bytes of the decoded frames
static uint32_t pcm_frames_total;               // and the samples they gave

// Resampler: phase is the position between prev and cur, 16.16 fixed point
static uint32_t step;                           // input frames per output frame, 16.16
static uint32_t phase;
static int32_t  prev_l, prev_r, cur_l, cur_r;
static bool     primed;                         // cur holds a real frame

// ---------------------------------------------------------------------------
// Codec side (audio DMA interrupt)
// ---------------------------------------------------------------------------

static void __not_in_flash_func(player_render)(uint32_t *out, unsigned count) {
    unsigned i = 0;
    if (!paused) {
        uint32_t r = rd, avail = wr - r;
        unsigned n = avail < count ? avail : count;
        for (; i < n; i++) out[i] = ring[(r + i) & ring_mask];
        rd = r + n;
        frames_out += n;
        if (n < count && !eof) underruns += count - n;
    }
    for (; i < count; i++) out[i] = 0;
}

// ---------------------------------------------------------------------------
// Resampling into the ring (main loop)
// ---------------------------------------------------------------------------

static inline uint32_t clamp_pack(int32_t l, int32_t r) {
    if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
    if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
    return (uint32_t)(uint16_t)l << 16 | (uint16_t)r;
}

static void set_rate(uint32_t hz) {
    rate = hz;
    step = (uint32_t)(((uint64_t)hz << 16) / OUT_RATE);
}

// One input frame in; the output frames that fall before it go to the ring.
// w is the caller's copy of wr, published when the caller is done.
static inline void push_in(int32_t l, int32_t r, uint32_t *w) {
    prev_l = cur_l; prev_r = cur_r;
    cur_l = l; cur_r = r;
    if (!primed) { prev_l = cur_l; prev_r = cur_r; primed = true; }
    while (phase < 0x10000) {
        int32_t f = (int32_t)(phase >> 1);                  // 15 bits: no overflow below
        int32_t ol = prev_l + (((cur_l - prev_l) * f) >> 15);
        int32_t orr = prev_r + (((cur_r - prev_r) * f) >> 15);
        ring[*w & ring_mask] = clamp_pack(ol, orr);
        (*w)++;
        phase += step;
    }
    phase -= 0x10000;
}

static inline uint32_t ring_free(void) { return (ring_mask + 1) - (wr - rd); }

// ---------------------------------------------------------------------------
// WAV
// ---------------------------------------------------------------------------

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// Find "fmt " and "data"; leaves the file at the first sample. Returns an
// error message, or NULL if the file can be played.
static const char *parse_wav(void) {
    uint8_t h[40];
    UINT got;
    if (f_read(&file, h, 12, &got) != FR_OK || got < 12) return "file too short";
    if (memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) return "not a WAV file";

    bool have_fmt = false;
    uint16_t format = 0;
    uint32_t hz = 0;
    for (;;) {
        if (f_read(&file, h, 8, &got) != FR_OK || got < 8) return "no sample data found";
        uint32_t size = le32(h + 4);
        FSIZE_t next = f_tell(&file) + size + (size & 1);       // chunks are padded to even sizes
        if (memcmp(h, "fmt ", 4) == 0) {
            UINT want = size < sizeof h ? size : sizeof h;
            if (want < 16 || f_read(&file, h, want, &got) != FR_OK || got < want) return "bad format chunk";
            format   = le16(h);
            channels = le16(h + 2);
            hz       = le32(h + 4);
            block    = le16(h + 12);
            bits     = le16(h + 14);
            if (format == 0xFFFE && want >= 26) format = le16(h + 24);  // EXTENSIBLE: sub-format
            have_fmt = true;
        } else if (memcmp(h, "data", 4) == 0) {
            if (!have_fmt) return "sample data before the format";
            FSIZE_t left = f_size(&file) - f_tell(&file);
            data_bytes = (size == 0 || size > left) ? (uint32_t)left : size;   // streamed WAVs: to the end
            data_left = data_bytes;
            break;
        }
        if (f_lseek(&file, next) != FR_OK) return "bad chunk";
    }

    is_float = (format == 3);
    if (format != 1 && format != 3) return "compressed WAVs aren't supported (PCM or float only)";
    if (is_float && bits != 32) return "only 32-bit float is supported";
    if (!is_float && bits != 8 && bits != 16 && bits != 24 && bits != 32) return "unsupported sample size";
    if (channels < 1 || channels > 8) return "unsupported channel count";
    if (block != channels * (bits / 8)) return "inconsistent block size";
    if (hz < 4000 || hz > 192000) return "unsupported sample rate";
    set_rate(hz);
    return NULL;
}

// One input sample (channel c of the frame at p) as 16-bit
static inline int32_t sample16(const uint8_t *p, int c) {
    switch (bits) {
        case 8:  return ((int32_t)p[c] - 128) << 8;
        case 16: return (int16_t)le16(p + 2 * c);
        case 24: return (int16_t)le16(p + 3 * c + 1);
        default:
            if (is_float) {
                float f;
                memcpy(&f, p + 4 * c, 4);
                if (f >= 1.0f) return 32767;
                if (f <= -1.0f) return -32768;
                return (int32_t)(f * 32767.0f);
            }
            return (int16_t)le16(p + 4 * c + 2);
    }
}

// Read one chunk and convert it. False when there's nothing more to read.
static bool wav_fill(void) {
    if (data_left == 0) return false;
    uint32_t want = rbuf_size - rbuf_size % block;
    if (want > data_left) want = data_left - data_left % block;
    if (want == 0) { data_left = 0; return false; }
    UINT got;
    FRESULT r = f_read(&file, rbuf, want, &got);
    if (r != FR_OK || got == 0) {
        if (r != FR_OK) fail = true;
        data_left = 0;
        return false;
    }
    data_left -= got;
    unsigned frames = got / block;
    int c2 = channels > 1 ? 1 : 0;
    uint32_t w = wr;
    for (unsigned i = 0; i < frames; i++) {
        const uint8_t *p = rbuf + i * block;
        push_in(sample16(p, 0), sample16(p, c2), &w);
    }
    wr = w;
    return true;
}

static uint32_t wav_need(void) {
    return (uint32_t)((uint64_t)(rbuf_size / block) * OUT_RATE / rate) + 4;
}

// ---------------------------------------------------------------------------
// MP3
// ---------------------------------------------------------------------------

// Skip an ID3v2 tag (it can hold album art: hundreds of KB) and leave off an
// ID3v1 tag at the end. Sets data_left to the audio stream's length.
static void mp3_skip_tags(void) {
    uint8_t h[10];
    UINT got;
    FSIZE_t start = 0, end = f_size(&file);
    if (f_read(&file, h, 10, &got) == FR_OK && got == 10 && memcmp(h, "ID3", 3) == 0) {
        uint32_t size = (uint32_t)(h[6] & 0x7F) << 21 | (uint32_t)(h[7] & 0x7F) << 14 |
                        (uint32_t)(h[8] & 0x7F) << 7 | (h[9] & 0x7F);
        start = 10 + size + ((h[5] & 0x10) ? 10 : 0);        // footer flag
    }
    if (end >= 128 && f_lseek(&file, end - 128) == FR_OK &&
        f_read(&file, h, 3, &got) == FR_OK && got == 3 && memcmp(h, "TAG", 3) == 0) {
        end -= 128;
    }
    if (start > end) start = end;
    f_lseek(&file, start);
    data_bytes = data_left = (uint32_t)(end - start);
}

// Keep the compressed buffer topped up (at least one maximum-size frame)
static void mp3_refill(void) {
    if (in_pos > 0) {
        memmove(rbuf, rbuf + in_pos, in_len - in_pos);
        in_len -= in_pos;
        in_pos = 0;
    }
    uint32_t want = rbuf_size - in_len;
    if (want > data_left) want = data_left;
    if (want == 0) return;
    if (streaming) {
        size_t got = stream_read(rbuf + in_len, want);
        in_len += (uint32_t)got;
        if (!got && stream_ended()) data_left = 0;
        return;
    }
    UINT got;
    FRESULT r = f_read(&file, rbuf + in_len, want, &got);
    if (r != FR_OK) { fail = true; data_left = 0; return; }
    if (got == 0) { data_left = 0; return; }
    in_len += got;
    data_left -= got;
}

// Decode one frame into the ring. False at the end of the stream.
static bool mp3_fill(void) {
    for (int tries = 0; tries < 8; tries++) {
        if (in_len - in_pos < 4096 && data_left) mp3_refill();
        uint32_t avail = in_len - in_pos;
        if (avail == 0) return streaming && data_left;      // a stream that's slow: not the end

        mp3dec_frame_info_t info;
        uint32_t t0 = time_us_32();
        int samples = mp3dec_decode_frame(&mp3->dec, rbuf + in_pos, (int)avail, mp3->pcm, &info);
        decode_us += time_us_32() - t0;

        if (info.frame_bytes == 0) {                // no frame found in what's left
            if (data_left == 0) return false;
            if (streaming && avail < 4096) return true;     // maybe half a frame: wait for the rest
            in_pos = in_len;                        // drop it and read more
            continue;
        }
        in_pos += (uint32_t)info.frame_bytes;
        if (samples == 0) { bad_frames++; continue; }   // skipped junk or a bad frame

        decoded_frames++;
        frame_bytes_total += (uint32_t)info.frame_bytes;
        pcm_frames_total  += (uint32_t)samples;
        if (kbps == 0) kbps = info.bitrate_kbps;
        else if (info.bitrate_kbps != kbps) vbr = true;
        if ((uint32_t)info.hz != rate) set_rate((uint32_t)info.hz);
        channels = (uint16_t)info.channels;

        uint32_t w = wr;
        const int16_t *p = mp3->pcm;
        if (info.channels == 2) {
            for (int i = 0; i < samples; i++, p += 2) push_in(p[0], p[1], &w);
        } else {
            for (int i = 0; i < samples; i++, p++) push_in(p[0], p[0], &w);
        }
        wr = w;
        return true;
    }
    return data_left > 0 || in_len > in_pos;        // only junk so far: try again next call
}

static uint32_t mp3_need(void) {
    uint32_t hz = rate ? rate : 8000;               // before the first frame: assume the worst
    return (uint32_t)(1152ull * OUT_RATE / hz) + 4;
}

// Decode until the first real frame, to learn the format (and fill a little)
static const char *mp3_start(void) {
    if (!streaming) mp3_skip_tags();
    in_len = in_pos = 0;
    kbps = 0;
    vbr = false;
    decode_us = decoded_frames = bad_frames = 0;
    frame_bytes_total = pcm_frames_total = 0;
    rate = 0;
    for (int i = 0; i < 64 && decoded_frames == 0; i++) {
        if (!mp3_fill()) break;
    }
    if (decoded_frames == 0) return fail ? "read error" : "no MP3 audio found";
    return NULL;
}

// ---------------------------------------------------------------------------
// Background work (main loop)
// ---------------------------------------------------------------------------

static bool fill_one(void) { return fmt == FMT_MP3 ? mp3_fill() : wav_fill(); }
static uint32_t need_one(void) { return fmt == FMT_MP3 ? mp3_need() : wav_need(); }

void player_task(void) {
    if (!active) return;

    // Another sound took the codec (audio song/tone, HDMI audio test)
    if (wm8960_get_source() != player_render) {
        player_stop();
        printf("play: stopped (another sound started)\n");
        return;
    }

    // Top up, a few chunks/frames per call so the console stays responsive
    for (int n = 0; n < 4 && !eof; n++) {
        if (ring_free() < need_one()) break;
        uint32_t was = wr;
        if (streaming && stream_poll) stream_poll();
        if (!fill_one()) eof = true;
        if (streaming && wr == was) break;          // waiting on the network
    }

    if (eof && rd == wr) {
        bool failed = fail;
        char done[64];
        strcpy(done, name);
        player_stop();
        if (streaming) return;                      // radio.c says what happened
        if (failed) printf(ANSI_RED "play: read error in %s" ANSI_RESET "\n", done);
        else if (announce) printf("play: finished %s\n", done);
    }
}

// ---------------------------------------------------------------------------
// Control
// ---------------------------------------------------------------------------

static void release_buffers(void) {
    if (heap_buffers) { free(ring); free(rbuf); }
    if (mp3_heap) free(mp3);
    ring = NULL;
    rbuf = NULL;
    mp3 = NULL;
    mp3_scratch = NULL;
    heap_buffers = mp3_heap = false;
    if (psram_block) { ppool_free(psram_block); psram_block = NULL; }
}

void player_stop(void) {
    if (!active) return;
    if (wm8960_get_source() == player_render) wm8960_set_source(NULL);
    active = false;
    paused = false;
    if (!streaming) f_close(&file);
    streaming = false;
    release_buffers();
}

bool player_active(void) { return active; }

static void print_time(uint32_t s) {
    printf("%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

void player_print_status(void) {
    if (!active) { printf("Player: stopped\n"); return; }
    uint32_t pos = frames_out / OUT_RATE;
    uint32_t len;
    if (fmt == FMT_MP3)                 // average bitrate so far (exact for CBR)
        len = frame_bytes_total ? (uint32_t)((uint64_t)data_bytes * pcm_frames_total /
                                             frame_bytes_total / (rate ? rate : 1)) : 0;
    else                len = (uint32_t)((uint64_t)data_bytes / block / rate);
    printf("Player: %s %s, ", paused ? "paused on" : "playing", name);
    print_time(pos);
    if (!streaming) {
        printf(" of %s", (fmt == FMT_MP3 && vbr) ? "about " : "");
        print_time(len);
    }
    printf("\n");
    const char *chs = channels == 1 ? "mono" : channels == 2 ? "stereo" : "multichannel";
    if (fmt == FMT_MP3) {
        float audio_s = (float)pcm_frames_total / (rate ? rate : 1);
        int avg = audio_s > 0 ? (int)(frame_bytes_total * 8.0f / audio_s / 1000.0f + 0.5f) : kbps;
        printf("  MP3 %d kbps%s %lu Hz %s -> 48 kHz; decoder %.0f%% of core 0 (%s)\n",
               vbr ? avg : kbps, vbr ? " VBR" : "", (unsigned long)rate, chs,
               audio_s > 0 ? decode_us / (audio_s * 1e4f) : 0.0f, mp3_heap ? "SRAM" : "PSRAM");
    } else {
        printf("  WAV %lu Hz %u-bit%s %s -> 48 kHz\n",
               (unsigned long)rate, bits, is_float ? " float" : "", chs);
    }
    printf("  Buffer %lu%% (%s), underruns %lu%s\n",
           (unsigned long)((wr - rd) * 100u / (ring_mask + 1)), heap_buffers ? "SRAM" : "PSRAM",
           (unsigned long)underruns, bad_frames ? ", some damaged frames skipped" : "");
}

static bool ends_with(const char *s, const char *ext) {
    size_t n = strlen(s), e = strlen(ext);
    if (n < e) return false;
    for (size_t i = 0; i < e; i++) {
        char a = s[n - e + i], b = ext[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (a != b) return false;
    }
    return true;
}

static bool get_buffers(void) {
    if (psramctl_ready() && !psram_block) { psram_block = ppool_alloc(PSRAM_BLOCK, PP_SYS); ppool_label(psram_block, "music player"); }
    if (psram_block) {
        ring = (uint32_t *)psram_block;                     ring_mask = RING_PSRAM - 1;
        rbuf = psram_block + RING_PSRAM * 4;                rbuf_size = READ_PSRAM;
    } else {                                    // (no PSRAM, or the pool's full: small ones from the heap)
        ring = malloc(RING_HEAP * sizeof(uint32_t));
        rbuf = malloc(READ_HEAP);
        heap_buffers = true;
        if (!ring || !rbuf) return false;
        ring_mask = RING_HEAP - 1;
        rbuf_size = READ_HEAP;
    }
    if (fmt == FMT_MP3) {
        size_t scratch = mp3dec_scratch_size();
        if (scratch > MP3_SCRATCH_MAX) return false;            // can't happen; see MP3_SCRATCH_MAX
        // From the heap only if that leaves some to spare (shredx and its
        // programs need it too); otherwise PSRAM, a little slower
        void *probe = malloc(sizeof(mp3_state_t) + scratch + 24 * 1024);
        free(probe);
        mp3 = probe ? malloc(sizeof(mp3_state_t) + scratch) : NULL;
        if (mp3) {
            mp3_heap = true;
        } else if (psram_block) {
            mp3 = (mp3_state_t *)(psram_block + RING_PSRAM * 4 + READ_PSRAM);
        } else {
            return false;
        }
        mp3_scratch = (uint8_t *)mp3 + sizeof(mp3_state_t);
        mp3dec_init(&mp3->dec);
    }
    return true;
}

// Start playing a .wav or .mp3 file (stopping whatever plays now). NULL if it
// started, else what's wrong.
const char *player_play_file(const char *fn) {
    if (!wm8960_present()) return "there's no WM8960 codec";
    if (ends_with(fn, ".wav"))      fmt = FMT_WAV;
    else if (ends_with(fn, ".mp3")) fmt = FMT_MP3;
    else return ".wav and .mp3 files only";
    if (!fs_mounted()) return "no file system mounted (SD card in?)";

    player_stop();
    song_stop();                                // one sound at a time
    wm8960_tone(0);

    FRESULT r = f_open(&file, fn, FA_READ);
    if (r != FR_OK) return "can't open it";
    if (!get_buffers()) {
        release_buffers();
        f_close(&file);
        return "not enough memory";
    }

    wr = rd = 0;
    underruns = 0;
    frames_out = 0;
    eof = fail = false;
    paused = false;
    phase = 0;
    primed = false;
    cur_l = cur_r = prev_l = prev_r = 0;
    channels = 2;

    const char *err = (fmt == FMT_WAV) ? parse_wav() : mp3_start();
    if (err) {
        release_buffers();
        f_close(&file);
        return err;
    }
    if (fmt == FMT_WAV && rbuf_size < block) rbuf_size = block;

    strncpy(name, fn, sizeof name - 1);
    name[sizeof name - 1] = '\0';
    active = true;

    // Fill the buffer before starting, so playback begins without a gap
    while (!eof && ring_free() >= need_one()) {
        if (!fill_one()) eof = true;
    }
    wm8960_set_source(player_render);
    announce = false;
    return NULL;
}

static void cmd_play(const char *arg) {
    // File name: the rest of the line, quotes optional
    char fn[256];
    size_t n = 0;
    if (*arg == '"') arg++;
    while (*arg && *arg != '"' && n < sizeof fn - 1) fn[n++] = *arg++;
    while (n && fn[n - 1] == ' ') n--;
    fn[n] = '\0';
    const char *err = player_play_file(fn);
    if (err) { printf(ANSI_RED "play %s: %s" ANSI_RESET "\n", fn, err); return; }
    announce = true;
    player_print_status();
}

// ---------------------------------------------------------------------------
// Streams (radio.c)
// ---------------------------------------------------------------------------

const char *player_stream_start(const char *label, size_t (*read)(uint8_t *, size_t), bool (*ended)(void),
                                void (*poll)(void)) {
    if (!wm8960_present()) return "no WM8960 codec";
    player_stop();
    song_stop();
    wm8960_tone(0);
    fmt = FMT_MP3;
    if (!get_buffers()) { release_buffers(); return "not enough memory"; }
    streaming = true;
    stream_read = read;
    stream_ended = ended;
    stream_poll = poll;
    wr = rd = 0;
    underruns = 0;
    frames_out = 0;
    eof = fail = false;
    paused = false;
    phase = 0;
    primed = false;
    cur_l = cur_r = prev_l = prev_r = 0;
    channels = 2;
    data_bytes = data_left = 0xFFFFFFFFu;           // (no end that we know of)
    const char *err = mp3_start();
    if (err) { streaming = false; release_buffers(); return err; }
    strncpy(name, label, sizeof name - 1);
    name[sizeof name - 1] = '\0';
    active = true;
    wm8960_set_source(player_render);
    announce = false;
    return NULL;
}

bool player_streaming(void) { return active && streaming; }

void player_set_paused(bool p) { if (active) paused = p; }

void player_stream_info(player_info_t *in) {
    memset(in, 0, sizeof *in);
    if (!active) return;
    in->kbps = kbps;
    in->hz = rate;
    in->channels = channels;
    in->buffer_pct = (int)((wr - rd) * 100u / (ring_mask + 1));
    in->buffered_ms = (uint32_t)((uint64_t)(wr - rd) * 1000u / OUT_RATE);
    in->underruns = underruns;
    in->played_s = frames_out / OUT_RATE;
    in->paused = paused;
    in->file = !streaming;
    in->name = name;
    if (!streaming) {
        if (fmt == FMT_MP3)
            in->length_s = frame_bytes_total ? (uint32_t)((uint64_t)data_bytes * pcm_frames_total /
                                                          frame_bytes_total / (rate ? rate : 1)) : 0;
        else
            in->length_s = (uint32_t)((uint64_t)data_bytes / block / (rate ? rate : 1));
        in->mp3 = fmt == FMT_MP3;
    }
}

bool player_handle(const char *line) {
    if (strcmp(line, "play") == 0) {
        player_print_status();
    } else if (strncmp(line, "play ", 5) == 0) {
        const char *a = line + 5;
        while (*a == ' ') a++;
        if (*a) cmd_play(a);
        else    player_print_status();
    } else if (strcmp(line, "stop") == 0) {
        if (active) { player_stop(); printf("Stopped\n"); }
        else printf("Nothing playing\n");
    } else if (strcmp(line, "pause") == 0) {
        if (!active) { printf("Nothing playing\n"); return true; }
        paused = !paused;
        printf("%s\n", paused ? "Paused ('pause' again resumes)" : "Resumed");
    } else {
        return false;
    }
    return true;
}
