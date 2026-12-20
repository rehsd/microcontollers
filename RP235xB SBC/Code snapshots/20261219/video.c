#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/resets.h"
#include "hardware/vreg.h"
#include "hardware/structs/bus_ctrl.h"
#include "hardware/structs/hstx_ctrl.h"
#include "hardware/structs/hstx_fifo.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/structs/xip_aux.h"
#include "hardware/structs/nvic.h"
#include "hardware/structs/io_bank0.h"
#include "hardware/xip_cache.h"
#include "hardware/sync.h"
#include <malloc.h>
#include <unistd.h>
#include "hardware/psram.h"
#include "psramctl.h"
#include "console.h"
#include "gfx_assets.h"
#include "video.h"
#include "cpuload.h"
#include "vterm.h"
#include "hdmi_island.h"
#include "hdmi_audio.h"
#include "faultlog.h"
#include "usbdisk.h"
#include "song.h"

// Based on Raspberry Pi's pico-examples/hstx/dvi_out_hstx_encoder.

// ---------------------------------------------------------------------------
// Video timing: 640x480, standard VGA porches
// ---------------------------------------------------------------------------

#define H_FRONT_PORCH   16
#define H_SYNC_WIDTH    96
#define H_BACK_PORCH    48
#define H_ACTIVE        640
#define H_TOTAL         (H_FRONT_PORCH + H_SYNC_WIDTH + H_BACK_PORCH + H_ACTIVE)    // 800

#define V_FRONT_PORCH   10
#define V_SYNC_WIDTH    2
#define V_BACK_PORCH    33
#define V_ACTIVE        480
#define V_TOTAL         (V_FRONT_PORCH + V_SYNC_WIDTH + V_BACK_PORCH + V_ACTIVE)    // 525

// TMDS control symbols (sync is sent on lane 0; lanes 1 and 2 send CTRL_00)
#define TMDS_CTRL_00    0x354u
#define TMDS_CTRL_01    0x0abu
#define TMDS_CTRL_10    0x154u
#define TMDS_CTRL_11    0x2abu

#define SYNC_V0_H0      (TMDS_CTRL_00 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V0_H1      (TMDS_CTRL_01 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V1_H0      (TMDS_CTRL_10 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))
#define SYNC_V1_H1      (TMDS_CTRL_11 | (TMDS_CTRL_00 << 10) | (TMDS_CTRL_00 << 20))

// HSTX command expander commands
#define HSTX_CMD_RAW            (0x0u << 12)
#define HSTX_CMD_RAW_REPEAT     (0x1u << 12)
#define HSTX_CMD_TMDS           (0x2u << 12)
#define HSTX_CMD_NOP            (0xfu << 12)

// ---------------------------------------------------------------------------
// Pin map (HSTX output bits 0-7 = GPIO12-19). Pico DVI Sock layout:
//   GPIO12 D0+  GPIO13 D0-   GPIO14 CLK+  GPIO15 CLK-
//   GPIO16 D2+  GPIO17 D2-   GPIO18 D1+   GPIO19 D1-
// Change these to match other wiring; each pair is (bit, bit + 1) = (+, -).
// ---------------------------------------------------------------------------

#define HSTX_BIT_CLK    2                           // GPIO14/15
static const int lane_to_bit[3] = { 0, 6, 4 };      // D0 = GPIO12/13, D1 = GPIO18/19, D2 = GPIO16/17

// Layout scale for the boot screen and test pattern (designed for 320x240)
#define S   (VIDEO_WIDTH / 320)

#define VIDEO_FIRST_GPIO  12
#define VIDEO_LAST_GPIO   19

// ---------------------------------------------------------------------------
// Command lists for each kind of scanline
// ---------------------------------------------------------------------------

// Every blanking line ends with a "tail": its last 64 clocks sent as four
// short repeats instead of being part of the long one. The DMA fills the HSTX
// FIFO (8 words) ahead of the line being sent. A line of only 7 words is
// swallowed whole, within about a microsecond when it follows a picture line,
// and the interrupt has to set up the line after it in that time. If it ever
// loses that race, the DMA restarts on stale settings, the HSTX loses its
// place in the command stream, and the picture is gone until a reset. With
// the tail, a line's last word can't enter the FIFO until clock 736 of the
// line itself, so the interrupt always has most of a line's time.
#define TAIL_CLOCKS     64
#define BLANK_TAIL(w)   HSTX_CMD_RAW_REPEAT | 16, (w), HSTX_CMD_RAW_REPEAT | 16, (w), \
                        HSTX_CMD_RAW_REPEAT | 16, (w), HSTX_CMD_RAW_REPEAT | 16, (w)
#define TAIL_WORDS      8

static uint32_t vblank_line_vsync_off[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V1_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH + H_ACTIVE - TAIL_CLOCKS),
    SYNC_V1_H1,
    BLANK_TAIL(SYNC_V1_H1)
};

static uint32_t vblank_line_vsync_on[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V0_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V0_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH + H_ACTIVE - TAIL_CLOCKS),
    SYNC_V0_H1,
    BLANK_TAIL(SYNC_V0_H1)
};

// HDMI additions (see hdmi_island.h):
//   video preamble  8 clocks before each active line: CTL0 = 1 (lane 1 = CTRL_01)
//   video guard     2 clocks right before the pixels
//   island preamble 8 clocks before a data island: CTL0 = CTL2 = 1 (lanes 1 and 2 = CTRL_01)
#define PREAMBLE_VIDEO_V1H1  (TMDS_CTRL_11 | (TMDS_CTRL_01 << 10) | (TMDS_CTRL_00 << 20))
#define PREAMBLE_ISLAND_V1H1 (TMDS_CTRL_11 | (TMDS_CTRL_01 << 10) | (TMDS_CTRL_01 << 20))
#define VIDEO_GUARD          (HDMI_VIDEO_GUARD_CH0 | (HDMI_VIDEO_GUARD_CH1 << 10) | (HDMI_VIDEO_GUARD_CH0 << 20))

// Sync for an active line, ending with "640 TMDS pixels follow". Both versions
// are the same length (the line buffers hold one at the start).
static const uint32_t vactive_line_dvi[] = {
    HSTX_CMD_NOP,
    HSTX_CMD_NOP,
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V1_H0,
    HSTX_CMD_NOP,
    HSTX_CMD_NOP,
    HSTX_CMD_RAW_REPEAT | H_BACK_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_TMDS | H_ACTIVE
};

static const uint32_t vactive_line_hdmi[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH,
    SYNC_V1_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH - 10),
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | 8,
    PREAMBLE_VIDEO_V1H1,
    HSTX_CMD_RAW_REPEAT | 2,
    VIDEO_GUARD,
    HSTX_CMD_TMDS | H_ACTIVE
};

// HDMI: two blanking lines just after vsync each carry a data island: one
// with the AVI InfoFrame (picture format), one with the SPD InfoFrame (name).
// Built by build_islands() at startup.
#define ISLAND_LINE_AVI     (V_FRONT_PORCH + V_SYNC_WIDTH)          // first back-porch line
#define ISLAND_LINE_SPD     (ISLAND_LINE_AVI + 1)
#define ISLAND_LEAD         12                                      // control clocks before the preamble
#define ISLAND_REST         (H_TOTAL - H_FRONT_PORCH - H_SYNC_WIDTH - ISLAND_LEAD - 8 - HDMI_ISLAND_WORDS - TAIL_CLOCKS)
#define ISLAND_LINE_WORDS   (9 + HDMI_ISLAND_WORDS + 2 + TAIL_WORDS)
static uint32_t island_line[2][ISLAND_LINE_WORDS];

// HDMI with audio: every line carries a two-packet data island (hdmi_audio.c)
// inside the horizontal sync pulse, where the sync levels stay constant:
//   hsync: 4 control + 8 island preamble + 68 island + 16 control = 96 clocks
#define AUDIO_ISLAND_LEAD   4
#define AUDIO_SYNC_REST     (H_SYNC_WIDTH - AUDIO_ISLAND_LEAD - 8 - HDMI_AUDIO_ISLAND_WORDS)    // 16
#define AUDIO_ISLAND_OFS    7                                   // island words start here in a line header
#define PREAMBLE_ISLAND_V1H0 (TMDS_CTRL_10 | (TMDS_CTRL_01 << 10) | (TMDS_CTRL_01 << 20))
#define PREAMBLE_ISLAND_V0H0 (TMDS_CTRL_00 | (TMDS_CTRL_01 << 10) | (TMDS_CTRL_01 << 20))

// Active line header with audio (84 words; words 7-74 filled per line)
static const uint32_t vactive_line_audio_tmpl[] = {
    HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH,
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | AUDIO_ISLAND_LEAD,
    SYNC_V1_H0,
    HSTX_CMD_RAW_REPEAT | 8,
    PREAMBLE_ISLAND_V1H0,
    HSTX_CMD_RAW | HDMI_AUDIO_ISLAND_WORDS,
    [AUDIO_ISLAND_OFS + HDMI_AUDIO_ISLAND_WORDS] =
    HSTX_CMD_RAW_REPEAT | AUDIO_SYNC_REST,
    SYNC_V1_H0,
    HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH - 10),
    SYNC_V1_H1,
    HSTX_CMD_RAW_REPEAT | 8,
    PREAMBLE_VIDEO_V1H1,
    HSTX_CMD_RAW_REPEAT | 2,
    VIDEO_GUARD,
    HSTX_CMD_TMDS | H_ACTIVE
};
#define AUDIO_HDR_WORDS     count_of(vactive_line_audio_tmpl)   // 84

// Blanking line with audio, built per line (two, alternating)
#define AUDIO_BLANK_WORDS   (AUDIO_ISLAND_OFS + HDMI_AUDIO_ISLAND_WORDS + 4 + TAIL_WORDS)    // 87
static uint32_t blank_audio[2][AUDIO_BLANK_WORDS];

static volatile bool audio_on = false;         // audio islands being sent (HDMI only)
static volatile bool audio_want = false;

static volatile bool hdmi_on = false;          // signal type being sent
static volatile bool hdmi_want = false;        // requested; switched at the start of a frame

#define FB_BYTES    (VIDEO_WIDTH * VIDEO_HEIGHT)

#if VIDEO_FB_IN_PSRAM
// In PSRAM (linked at 0x11000000, the cached address). Not cleared at boot.
// Used only if video_init() finds rows can be read from it fast enough;
// otherwise a frame buffer is taken from the SRAM heap instead.
uint8_t __uninitialized_psram("video") __attribute__((aligned(8))) video_framebuffer[FB_BYTES];
#else
uint8_t __attribute__((aligned(4))) video_framebuffer[FB_BYTES];
#endif

// The frame buffer actually in use (set by video_init). NULL until then, and
// the drawing functions do nothing while it is NULL.
static uint8_t *fb = VIDEO_FB_IN_PSRAM ? NULL : video_framebuffer;
#define FB  fb
static const char *fb_where = "SRAM";

uint8_t *video_fb(void) { return fb; }

// Scanline timing, for 'video' and 'video bench'
static volatile uint32_t copy_us_max = 0;      // longest row copy/expand in the interrupt
static volatile uint32_t late_lines  = 0;      // rows not ready before the DMA needed them

static uint dma_ch_ping, dma_ch_pong;

// Streaming from PSRAM (full resolution, frame buffer in PSRAM): a third DMA
// channel copies each row from the XIP streaming FIFO into its line buffer,
// started two scanlines before the row is needed.
static bool use_stream = false;
static uint dma_ch_fetch;
static uint32_t stream_test_us = 0;            // row fetch time measured at startup

// Fetch queue (touched only by the two video interrupts, which share the top
// priority, so they never interrupt each other). Rows are fetched in order,
// one at a time; the next starts as soon as the last lands, up to two
// scanlines ahead. A slow row just eats into the lead instead of being cut off.
static volatile uint fetch_next = V_ACTIVE;    // next row to fetch (V_ACTIVE = none)
static volatile uint fetch_want = 0;           // rows below this may be fetched
static volatile uint fetch_done = 0;           // rows below this are in their buffers
static volatile uint fetch_row;                // row being fetched
static volatile bool fetch_busy = false;
static volatile uint32_t fetch_t0;
static volatile uint32_t fetch_us_max = 0;     // longest fetch while running (since last 'video')
static uint32_t late_reported = 0;             // late_lines at the last 'video' check
static volatile bool dma_pong = false;
static volatile uint v_scanline = 2;
static bool running = false;
static volatile uint32_t frame_count = 0;      // frames sent, for the 'video' status check

// Signal off (video_signal(false), for screen blanking): the HSTX is held in
// reset and its pins let go, so the monitor sees no signal and can sleep.
// Frames are still counted, by the clock, so anything pacing itself on them
// (video_wait_vsync, programs' gfx_frames) carries on at 60 a second.
static volatile bool sig_off = false;
static uint64_t off_t0;
static uint32_t off_f0;
#define FRAME_US 16683u                         // 525 lines x 31.78 us
static uint32_t frames_now(void) {
    if (!sig_off) return frame_count;
    return off_f0 + (uint32_t)((time_us_64() - off_t0) / FRAME_US);
}

// Two line buffers. Each holds a complete active scanline as one DMA
// transfer: the sync command list (copied in once at startup) followed by
// 640 pixels (160 words).
//   Doubled mode: a 320-pixel frame buffer row is expanded into a buffer with
//                 every pixel doubled across, then sent for two scanlines.
//   Full mode:    each 640-pixel row is copied into a buffer and sent once.
// The header sits right before the pixels, which start at word LINE_HDR_WORDS
// in every mode; shorter headers (DVI, HDMI without audio) are right-aligned
// and the DMA starts at line_hdr_start.
#define LINE_HDR_WORDS  AUDIO_HDR_WORDS                      // 84 (room for the audio header)
#define LINE_WORDS      (LINE_HDR_WORDS + H_ACTIVE / 4)      // 244
// Four buffers: the CPU-copy and doubled modes use two; streaming needs four
// (one sending, one queued, one fetched, one being fetched).
#define LINE_BUFS       4
static uint32_t __attribute__((aligned(4))) line_buf[LINE_BUFS][LINE_WORDS];
static volatile uint line_hdr_start = LINE_HDR_WORDS - count_of(vactive_line_dvi);   // first word sent

// Put the header for the current signal type into every line buffer
static void __attribute__((optimize("no-tree-loop-distribute-patterns")))
__not_in_flash_func(set_line_headers)(void) {
    const uint32_t *hdr;
    uint n;
    if (audio_on)     { hdr = vactive_line_audio_tmpl; n = AUDIO_HDR_WORDS; }
    else if (hdmi_on) { hdr = vactive_line_hdmi;       n = count_of(vactive_line_hdmi); }
    else              { hdr = vactive_line_dvi;        n = count_of(vactive_line_dvi); }
    uint start = LINE_HDR_WORDS - n;
    for (int i = 0; i < LINE_BUFS; i++)
        for (uint w = 0; w < n; w++) line_buf[i][start + w] = hdr[w];
    line_hdr_start = start;
}

#if VIDEO_PIXEL_DOUBLE
// Expand frame buffer row 'row' into line_buf[row & 1]: p0 p1 p2 p3 -> p0 p0 p1 p1 | p2 p2 p3 p3
static void __not_in_flash_func(expand_row)(uint row) {
    const uint32_t *src = (const uint32_t *)&FB[row * VIDEO_WIDTH];
    uint32_t *dst = &line_buf[row & 1][LINE_HDR_WORDS];
    for (uint i = 0; i < VIDEO_WIDTH / 4; i++) {
        uint32_t s = src[i];                                            // 4 pixels, p0 in the low byte
        dst[2 * i]     = ((s & 0xFFu) | ((s & 0xFF00u) << 8)) * 0x101u;           // p0 p0 p1 p1
        dst[2 * i + 1] = (((s >> 16) & 0xFFu) | ((s >> 8) & 0xFF0000u)) * 0x101u; // p2 p2 p3 p3
    }
}
#else
// Copy frame buffer row 'row' into line_buf[row & 1]. The attribute keeps
// GCC from turning the loop into a memcpy() call, which lives in flash: a
// cache miss there, every line, inside the video interrupt, is too slow.
static void __attribute__((optimize("no-tree-loop-distribute-patterns")))
__not_in_flash_func(copy_row)(uint row) {
    const uint32_t *src = (const uint32_t *)&FB[row * VIDEO_WIDTH];
    uint32_t *dst = &line_buf[row & 1][LINE_HDR_WORDS];
    for (uint i = 0; i < H_ACTIVE / 4; i += 4) {
        uint32_t a = src[i], b = src[i + 1], c = src[i + 2], d = src[i + 3];
        dst[i] = a; dst[i + 1] = b; dst[i + 2] = c; dst[i + 3] = d;
    }
}
#endif

// Start fetching frame buffer row 'line' from PSRAM into line_buf[line & 3].
//   VIDEO_FETCH_DIRECT 1: the DMA reads the row straight from the uncached
//     PSRAM address. DMA has bus priority over the CPU, so drawing waits for
//     scan-out rather than the other way round.
//   VIDEO_FETCH_DIRECT 0: the XIP streaming FIFO reads the row and the DMA
//     drains it. The stream only uses idle cycles, so heavy drawing starves it.
static void __not_in_flash_func(stream_start)(uint line) {
    dma_channel_hw_t *f = &dma_hw->ch[dma_ch_fetch];
    fetch_row  = line;
    fetch_busy = true;
    fetch_t0   = timer_hw->timerawl;
#if VIDEO_FB_IN_PSRAM == 1
    // The stream reads PSRAM, not the cache: write out any of this row's
    // drawing still sitting in the cache first (80 lines of 8 bytes; lines not
    // in the cache cost almost nothing, and the cache can only hold 16 KB)
    xip_cache_clean_range((uintptr_t)&video_framebuffer[line * VIDEO_WIDTH] - XIP_BASE, VIDEO_WIDTH);
#endif
#if VIDEO_FETCH_DIRECT
    f->read_addr  = (uintptr_t)&video_framebuffer[line * VIDEO_WIDTH] + (PSRAMCTL_UNCACHED_BASE - PSRAMCTL_CACHED_BASE);
    f->write_addr = (uintptr_t)&line_buf[line & 3][LINE_HDR_WORDS];
    f->al1_transfer_count_trig = H_ACTIVE / 4;
#else
    f->write_addr = (uintptr_t)&line_buf[line & 3][LINE_HDR_WORDS];
    f->al1_transfer_count_trig = H_ACTIVE / 4;
    xip_ctrl_hw->stream_addr = (uintptr_t)&video_framebuffer[line * VIDEO_WIDTH];
    xip_ctrl_hw->stream_ctr  = H_ACTIVE / 4;
#endif
}

// Start the next row if the fetcher is idle and one is allowed
static __force_inline void stream_kick(void) {
    if (!fetch_busy && fetch_next < fetch_want) {
        stream_start(fetch_next);
        fetch_next = fetch_next + 1;
    }
}

// Fetch finished (DMA_IRQ_2, top priority): note it, start the next one
static void __not_in_flash_func(fetch_done_irq)(void) {
    dma_hw->intr = 1u << dma_ch_fetch;
    uint32_t dt = timer_hw->timerawl - fetch_t0;
    if (dt > fetch_us_max) fetch_us_max = dt;
    fetch_done = fetch_row + 1;
    fetch_busy = false;
    stream_kick();
}

// Point a (finished) DMA channel at new data
// Video interrupt measurements (video test 3 reports them)
static volatile uint32_t isr_us_max = 0;      // longest single line's work
static volatile uint32_t isr_catchups = 0;    // lines serviced late (the next was already due)
// What held the interrupt up: the longest time from one line's interrupt to the
// next (normally one line, 31.7 us) and what core 0 was doing meanwhile; and the
// same for the first line found late since the last report
static volatile uint32_t gap_last, gap_max, late_gap;
static volatile uint8_t  gap_job, late_job, gap_line;
static volatile bool     late_seen, gap_armed;
static volatile bool     diag_live = false;   // copy the figures to faultlog (video test 3)

// 'video test 3 check': other ways to fill the island slot, to find out what
// makes the HSTX misread the audio lines.
//   0 = normal: RAW | 68, then the 68 island words
//   1 = no RAW command: RAW_REPEAT | 68 of the sync word, then 67 NOPs
//   2 = RAW | 68 as normal, but all 68 words are the plain sync word
static volatile uint audio_variant = 0;

static void __not_in_flash_func(apply_variant)(uint32_t *hdr6, uint32_t sync) {
    uint var = audio_variant;
    if (var == 1) {
        hdr6[0] = HSTX_CMD_RAW_REPEAT | HDMI_AUDIO_ISLAND_WORDS;
        hdr6[1] = sync;
        for (int i = 2; i <= HDMI_AUDIO_ISLAND_WORDS; i++) hdr6[i] = HSTX_CMD_NOP;
    } else if (var == 2) {
        hdr6[0] = HSTX_CMD_RAW | HDMI_AUDIO_ISLAND_WORDS;
        for (int i = 1; i <= HDMI_AUDIO_ISLAND_WORDS; i++) hdr6[i] = sync;
    }
}

static __force_inline void dma_post(dma_channel_hw_t *ch, const void *src, uint words) {
    ch->read_addr = (uintptr_t)src;
    ch->transfer_count = words;
}

// Line on which a change of signal type (DVI / HDMI / HDMI with audio) takes
// effect. The DMA fills the HSTX FIFO ahead of the line being sent. Just
// after the last picture line, line 0 (only 7 words without audio) is
// swallowed by the FIFO in about a microsecond, and the interrupt setting up
// line 1 must finish within that time or the DMA restarts on stale settings
// and the HSTX loses its place in the command stream for good. By the middle
// of the blanking lines the interrupt has a whole line's time again.
#define SWITCH_LINE     30

// Build the blanking line with an audio island for scanline v
static volatile bool blank1_ready = false;
static __force_inline void build_blank_audio(uint v) {
    bool vs = !(v >= V_FRONT_PORCH && v < V_FRONT_PORCH + V_SYNC_WIDTH);   // vsync level (active low)
    uint32_t *b = blank_audio[v & 1];
    uint32_t idle = vs ? SYNC_V1_H1 : SYNC_V0_H1, sync = vs ? SYNC_V1_H0 : SYNC_V0_H0;
    b[0] = HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH;  b[1] = idle;
    b[2] = HSTX_CMD_RAW_REPEAT | AUDIO_ISLAND_LEAD; b[3] = sync;
    b[4] = HSTX_CMD_RAW_REPEAT | 8;              b[5] = vs ? PREAMBLE_ISLAND_V1H0 : PREAMBLE_ISLAND_V0H0;
    b[6] = HSTX_CMD_RAW | HDMI_AUDIO_ISLAND_WORDS;
    hdmi_audio_line(&b[AUDIO_ISLAND_OFS], v, vs);
    if (audio_variant) apply_variant(&b[6], sync);
    uint32_t *t = &b[AUDIO_ISLAND_OFS + HDMI_AUDIO_ISLAND_WORDS];
    t[0] = HSTX_CMD_RAW_REPEAT | AUDIO_SYNC_REST; t[1] = sync;
    t[2] = HSTX_CMD_RAW_REPEAT | (H_BACK_PORCH + H_ACTIVE - TAIL_CLOCKS); t[3] = idle;
    for (int k = 0; k < TAIL_WORDS / 2; k++) {
        t[4 + 2 * k] = HSTX_CMD_RAW_REPEAT | 16;
        t[5 + 2 * k] = idle;
    }
}

// Two DMA channels take turns, each sending one whole scanline and chaining
// to the other. When one finishes, it is set up with the scanline after next
// while the other one runs, so there is a full line (~27 us) to do it.
//
// Doubled mode: buffers are filled one row ahead. When the second scanline of
// row r is posted, row r + 1 is expanded into the other buffer, which row
// r - 1 has just finished with.
// Full mode: line L is copied into line_buf[L & 1] as it is posted; that
// buffer's previous user, line L - 2, is the transfer that just finished.
static uint32_t gap_pc;                     // where core 0 was when the longest wait ended

// The interrupt's entry: passes on where the interrupted code's registers
// were stacked, so the longest wait can name the instruction it held up
void __attribute__((naked)) __not_in_flash_func(video_dma_irq_entry)(void) {
    __asm volatile(
        "tst lr, #4      \n"
        "ite eq          \n"
        "mrseq r0, msp   \n"
        "mrsne r0, psp   \n"
        "ldr r1, =video_dma_irq \n"
        "bx r1           \n");
}

void __attribute__((used)) __not_in_flash_func(video_dma_irq)(const uint32_t *frame) {
    for (int pass = 0; ; pass++) {
        // Only service the channel that is due; if it hasn't finished, stop
        uint ch_num = dma_pong ? dma_ch_pong : dma_ch_ping;
        if (!(dma_hw->ints0 & (1u << ch_num))) break;
        if (pass > 0) isr_catchups++;
        uint32_t isr_t0 = timer_hw->timerawl;
        if (pass == 0) {
            uint32_t gap = isr_t0 - gap_last;
            if (gap_armed && gap > gap_max) { gap_max = gap; gap_job = cpuload_now[0]; gap_pc = frame[6]; gap_line = (uint8_t)(v_scanline >> 2); }
            gap_last = isr_t0;
            gap_armed = true;
        } else if (!late_seen) {
            late_seen = true;
            late_gap = isr_t0 - gap_last;
            late_job = cpuload_now[0];
        }
        dma_hw->intr = 1u << ch_num;
        dma_pong = !dma_pong;
        dma_channel_hw_t *ch = &dma_hw->ch[ch_num];

        uint v = v_scanline;
        if (v == SWITCH_LINE && (hdmi_want != hdmi_on || (audio_want && hdmi_want) != audio_on)) {
            // Switch signal type in the middle of the blanking lines. There the
            // DMA runs a full line ahead of this interrupt, so there is time to
            // rewrite the headers; no line buffer is in use, and the active-line
            // headers aren't needed again until line 45. (Not at the top of the
            // frame: see the note at SWITCH_LINE.)
            hdmi_on = hdmi_want;
            audio_on = audio_want && hdmi_want;
            set_line_headers();
        }
        if (audio_on && v < V_TOTAL - V_ACTIVE) {
            // Blanking line with an audio island in the sync pulse. Line 1 was
            // built together with line 0: its deadline is only a few us.
            if (v == 0) {
                build_blank_audio(0);
                build_blank_audio(1);
                blank1_ready = true;
            } else if (v != 1 || !blank1_ready) {
                build_blank_audio(v);
            }
            if (v == 1) blank1_ready = false;
            dma_post(ch, blank_audio[v & 1], AUDIO_BLANK_WORDS);
        } else if (v >= V_FRONT_PORCH && v < V_FRONT_PORCH + V_SYNC_WIDTH) {
            dma_post(ch, vblank_line_vsync_on, count_of(vblank_line_vsync_on));
        } else if (hdmi_on && (v == ISLAND_LINE_AVI || v == ISLAND_LINE_SPD)) {
            dma_post(ch, island_line[v - ISLAND_LINE_AVI], ISLAND_LINE_WORDS);
        } else if (v < V_TOTAL - V_ACTIVE) {
            dma_post(ch, vblank_line_vsync_off, count_of(vblank_line_vsync_off));
#if VIDEO_PIXEL_DOUBLE
            if (v == V_TOTAL - V_ACTIVE - 1) {                        // ready for the first row
                uint32_t t0 = timer_hw->timerawl;
                expand_row(0);
                uint32_t dt = timer_hw->timerawl - t0;
                if (dt > copy_us_max) copy_us_max = dt;
            }
#endif
        } else {
            uint line = v - (V_TOTAL - V_ACTIVE);                     // 0-479
#if VIDEO_PIXEL_DOUBLE
            uint row  = line / 2;                                     // 0-239
            dma_post(ch, &line_buf[row & 1][line_hdr_start], LINE_WORDS - line_hdr_start);
            if ((line & 1) && row + 1 < VIDEO_HEIGHT) {
                uint32_t t0 = timer_hw->timerawl;
                expand_row(row + 1);
                uint32_t dt = timer_hw->timerawl - t0;
                if (dt > copy_us_max) copy_us_max = dt;
            }
#else
            if (use_stream) {
                dma_post(ch, &line_buf[line & 3][line_hdr_start], LINE_WORDS - line_hdr_start);
                // The other channel has just started sending the previous row; if
                // that row hadn't landed, it went out stale or half-fetched
                if (line > 0 && fetch_done < line) late_lines++;
            } else {
                uint32_t t0 = timer_hw->timerawl;
                copy_row(line);
                uint32_t dt = timer_hw->timerawl - t0;
                if (dt > copy_us_max) copy_us_max = dt;
                // This channel only restarts when the other one (sending the previous
                // line) finishes. If it is already running, the copy took too long
                // and it went out with stale data.
                if (ch->ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) late_lines++;
                if (audio_on) {
                    hdmi_audio_line(&line_buf[line & 1][AUDIO_ISLAND_OFS], v, true);
                    if (audio_variant) apply_variant(&line_buf[line & 1][6], SYNC_V1_H0);
                    else line_buf[line & 1][6] = HSTX_CMD_RAW | HDMI_AUDIO_ISLAND_WORDS;
                }
                dma_post(ch, &line_buf[line & 1][line_hdr_start], LINE_WORDS - line_hdr_start);
            }
#endif
        }

#if !VIDEO_PIXEL_DOUBLE
        if (use_stream) {
            // Allow fetching up to two scanlines ahead. That row's buffer was last
            // used by the line that just finished, so it is free. Rows 0 and 1 are
            // fetched during the last two blanking lines.
            uint t = v + 2;
            if (t >= V_TOTAL) t -= V_TOTAL;
            if (t == V_TOTAL - V_ACTIVE) {                  // new frame: restart the queue at row 0
                if (fetch_busy) late_lines++;               // last frame's fetch never finished
                fetch_next = 0;
                fetch_done = 0;
            }
            if (t >= V_TOTAL - V_ACTIVE) {
                fetch_want = t - (V_TOTAL - V_ACTIVE) + 1;
                stream_kick();
            }

        }
#endif

        v_scanline = (v + 1) % V_TOTAL;
        if (v_scanline == 0) frame_count++;
        uint32_t isr_dt = timer_hw->timerawl - isr_t0;
        if (isr_dt > isr_us_max) isr_us_max = isr_dt;
        if (diag_live) {                            // kept for the boot report if the test hangs
            faultlog.t_isr    = timer_hw->timerawl;
            uint32_t icsr = *(volatile uint32_t *)0xE000ED04u;     // SCB ICSR
            faultlog.icsr  = icsr;
            faultlog.iabr0 = nvic_hw->iabr[0];
            faultlog.iabr1 = nvic_hw->iabr[1];
            if (icsr & (1u << 11)) faultlog.base_seen++;           // RETTOBASE
            faultlog.flags    = (audio_want ? 1 : 0) | (audio_on ? 2 : 0) | (hdmi_on ? 4 : 0);
            faultlog.isr_max  = isr_us_max;
            faultlog.isr_late = isr_catchups;
            faultlog.frames   = frame_count;
            faultlog.line     = v;
        }
    }
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void video_clock_init(void) {
#if VIDEO_SYS_CLOCK_MHZ == 252
    // Overclock: raise the core voltage first, let it settle, then speed up.
    // 252 MHz = PLL VCO 1512 MHz / 6 / 1.
    vreg_set_voltage(VREG_VOLTAGE_1_20);
    busy_wait_us(10000);
    set_sys_clock_khz(252000, true);
    uint32_t hz = clock_get_hz(clk_sys);

    // clk_peri (SPI for the LCD and SD card) at clk_sys / 2 = 126 MHz, the same
    // SPI speeds as at 126 MHz. set_sys_clock_khz() had moved it to 48 MHz.
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz / 2);

    // HSTX at clk_sys / 2 = 126 MHz: 252 Mbit/s per lane = 640x480 @ 60.0 Hz
    clock_configure(clk_hstx, 0, CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz / 2);

#elif VIDEO_SYS_CLOCK_MHZ == 126
    // 126 MHz = PLL VCO 1512 MHz / 6 / 2. HSTX sends 2 bits per clock, so
    // 252 Mbit/s per lane = 25.2 MHz pixel clock = 640x480 @ 60.0 Hz.
    set_sys_clock_khz(126000, true);
    uint32_t hz = clock_get_hz(clk_sys);

    // set_sys_clock_khz() moves clk_peri to the 48 MHz USB clock; put it back
    // on clk_sys so SPI (LCD, SD card) keeps running fast
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz);

    // HSTX runs straight from clk_sys
    clock_configure(clk_hstx, 0, CLOCKS_CLK_HSTX_CTRL_AUXSRC_VALUE_CLK_SYS, hz, hz);

#elif VIDEO_SYS_CLOCK_MHZ != 0
#error "VIDEO_SYS_CLOCK_MHZ must be 252, 126 or 0"
#endif
}

#if VIDEO_FB_IN_PSRAM && VIDEO_PIXEL_DOUBLE
// Longest time to copy one row out of 'src' (the same loop the scanline
// interrupt uses), measured over 32 rows with interrupts off
static uint32_t time_row_copy(const uint8_t *src) {
    // volatile: otherwise the compiler sees the copy is never used and drops it
    static volatile uint32_t scratch[VIDEO_WIDTH / 4];
    uint32_t worst = 0;
    uint32_t irq = save_and_disable_interrupts();
    for (uint row = 0; row < 32; row++) {
        const volatile uint32_t *s = (const volatile uint32_t *)&src[row * 7 * VIDEO_WIDTH];  // spread over the frame
        uint32_t t0 = timer_hw->timerawl;
        for (uint i = 0; i < VIDEO_WIDTH / 4; i++) scratch[i] = s[i];
        uint32_t dt = timer_hw->timerawl - t0;
        if (dt > worst) worst = dt;
    }
    restore_interrupts(irq);
    return worst;
}
#endif

#if VIDEO_FB_IN_PSRAM
// Largest block malloc() can give right now (measured first, so a large request fits)
extern char __HeapLimit;
static uint32_t heap_free_top(void) {
    struct mallinfo mi = mallinfo();
    uint32_t brk = (uint32_t)sbrk(0), top = (uint32_t)&__HeapLimit;
    return (top > brk ? top - brk : 0) + (uint32_t)mi.keepcost;
}

#if !VIDEO_PIXEL_DOUBLE
// Fetch 32 rows with the streaming DMA (as the scanline interrupt does) and
// return the longest, in microseconds; 0xFFFFFFFF if a fetch never finished
static uint32_t time_stream_fetch(void) {
    uint32_t worst = 0;
    for (uint i = 0; i < 32; i++) {
        uint line = i * 15;                                   // spread over the frame
        uint32_t t0 = timer_hw->timerawl;
        stream_start(line);
        while (dma_hw->ch[dma_ch_fetch].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) {
            if (timer_hw->timerawl - t0 > 1000) return 0xFFFFFFFFu;
        }
        uint32_t dt = timer_hw->timerawl - t0;
        if (dt > worst) worst = dt;
    }
    fetch_busy = false;
    return worst;
}

#endif

// Pick the frame buffer:
//   Full resolution: PSRAM with streaming DMA, if a row arrives fast enough
//   Doubled:         PSRAM with the CPU copy, if a row copies fast enough
// otherwise SRAM from the heap (the interrupt can't wait on a slow PSRAM).
static bool choose_framebuffer(void) {
    const float line_us = H_TOTAL * 10.0f / (clock_get_hz(clk_hstx) * 2.0f) * 1e6f;
    if (psram_is_available()) {
        uint8_t *p = (VIDEO_FB_IN_PSRAM == 2)
            ? (uint8_t *)((uintptr_t)video_framebuffer + (PSRAMCTL_UNCACHED_BASE - PSRAMCTL_CACHED_BASE))
            : video_framebuffer;
        memset(p, 0, FB_BYTES);
#if !VIDEO_PIXEL_DOUBLE
        // A fetch must be done before the next one starts, a scanline later
        dma_ch_fetch = (uint)dma_claim_unused_channel(true);
        dma_channel_config fc = dma_channel_get_default_config(dma_ch_fetch);
        channel_config_set_transfer_data_size(&fc, DMA_SIZE_32);
        channel_config_set_write_increment(&fc, true);
#if VIDEO_FETCH_DIRECT
        channel_config_set_read_increment(&fc, true);            // straight from PSRAM, unpaced
        dma_channel_configure(dma_ch_fetch, &fc, line_buf[0] + LINE_HDR_WORDS,
                              (const void *)PSRAMCTL_UNCACHED_BASE, H_ACTIVE / 4, false);
#else
        channel_config_set_read_increment(&fc, false);           // the FIFO
        channel_config_set_dreq(&fc, DREQ_XIP_STREAM);
        dma_channel_configure(dma_ch_fetch, &fc, line_buf[0] + LINE_HDR_WORDS,
                              (const void *)&xip_aux_hw->stream, H_ACTIVE / 4, false);
#endif
        if (VIDEO_FB_IN_PSRAM == 1) xip_cache_clean_range((uintptr_t)video_framebuffer - XIP_BASE, FB_BYTES);
        const float budget_us = line_us * VIDEO_STREAM_BUDGET;
        stream_test_us = time_stream_fetch();
        printf("\x1b[38;5;244mVideo: PSRAM row fetch (%s) %lu us (limit %.1f us)\x1b[0m\n",
               VIDEO_FETCH_DIRECT ? "direct DMA" : "XIP stream DMA",
               (unsigned long)stream_test_us, budget_us);
        if (stream_test_us <= budget_us) {
            dma_hw->intr = 1u << dma_ch_fetch;
            dma_irqn_set_channel_enabled(2, dma_ch_fetch, true);       // fetch done -> DMA_IRQ_2
            irq_set_exclusive_handler(DMA_IRQ_2, fetch_done_irq);
            irq_set_priority(DMA_IRQ_2, PICO_HIGHEST_IRQ_PRIORITY);
            irq_set_enabled(DMA_IRQ_2, true);
            use_stream = true;
            fb = p;
            fb_where = (VIDEO_FB_IN_PSRAM == 2)
                ? (VIDEO_FETCH_DIRECT ? "PSRAM, uncached, DMA" : "PSRAM, uncached, XIP stream")
                : (VIDEO_FETCH_DIRECT ? "PSRAM, cached, DMA"   : "PSRAM, cached, XIP stream");
            return true;
        }
        xip_ctrl_hw->stream_ctr = 0;                             // stop any unfinished fetch
        dma_channel_abort(dma_ch_fetch);
        while (!(xip_ctrl_hw->stat & XIP_STAT_FIFO_EMPTY_BITS)) (void)xip_aux_hw->stream;
        dma_channel_unclaim(dma_ch_fetch);
        printf(ANSI_YELLOW "Video: PSRAM streaming is too slow; using SRAM instead" ANSI_RESET "\n");
#else
        const float budget_us = 2.0f * line_us * VIDEO_PSRAM_ROW_BUDGET;   // a row lasts two lines
        uint32_t us = time_row_copy(p);
        printf("\x1b[38;5;244mVideo: PSRAM row copy %lu us (limit %.1f us)\x1b[0m\n",
               (unsigned long)us, budget_us);
        if (us <= budget_us) {
            fb = p;
            fb_where = (VIDEO_FB_IN_PSRAM == 2) ? "PSRAM, uncached" : "PSRAM, cached";
            return true;
        }
        printf(ANSI_YELLOW "Video: PSRAM is too slow for the scanline copy; using SRAM instead" ANSI_RESET "\n");
#endif
    } else {
        printf(ANSI_YELLOW "Video: no PSRAM detected; using SRAM for the frame buffer" ANSI_RESET "\n");
    }
    if (heap_free_top() < FB_BYTES + 8 * 1024) {
        printf(ANSI_RED "Video: not enough SRAM for a frame buffer either; video not started" ANSI_RESET "\n");
        return false;
    }
    fb = malloc(FB_BYTES);
    fb_where = "SRAM (heap fallback)";
    return true;
}
#endif

// The two HDMI data island lines (blanking, vsync inactive)
static void build_islands(void) {
    hdmi_packet_t pkt[2];
    hdmi_avi_infoframe(&pkt[0]);
    hdmi_spd_infoframe(&pkt[1], "shred", "shred OS " CURRENT_BUILD_VERSION);
    for (int i = 0; i < 2; i++) {
        uint32_t *w = island_line[i];
        *w++ = HSTX_CMD_RAW_REPEAT | H_FRONT_PORCH;
        *w++ = SYNC_V1_H1;
        *w++ = HSTX_CMD_RAW_REPEAT | H_SYNC_WIDTH;
        *w++ = SYNC_V1_H0;
        *w++ = HSTX_CMD_RAW_REPEAT | ISLAND_LEAD;
        *w++ = SYNC_V1_H1;
        *w++ = HSTX_CMD_RAW_REPEAT | 8;
        *w++ = PREAMBLE_ISLAND_V1H1;
        *w++ = HSTX_CMD_RAW | HDMI_ISLAND_WORDS;
        hdmi_encode_island(w, &pkt[i], true, true);     // sync levels: both inactive (high)
        w += HDMI_ISLAND_WORDS;
        *w++ = HSTX_CMD_RAW_REPEAT | ISLAND_REST;
        *w++ = SYNC_V1_H1;
        for (int k = 0; k < TAIL_WORDS / 2; k++) {
            *w++ = HSTX_CMD_RAW_REPEAT | 16;
            *w++ = SYNC_V1_H1;
        }
    }
}

void video_set_hdmi(bool hdmi) {
    hdmi_want = hdmi;
    if (!running) {                             // not started yet: takes effect at video_init
        hdmi_on = hdmi;
        return;
    }
    if (sig_off) return;                        // video_signal(true) starts with hdmi_want
    // Wait (up to two frames) for the switch to happen at the start of a frame
    absolute_time_t limit = make_timeout_time_ms(40);
    while (hdmi_on != hdmi && !time_reached(limit)) tight_loop_contents();
}

bool video_hdmi(void) { return hdmi_on; }

bool video_set_audio(bool on) {
#if VIDEO_PIXEL_DOUBLE
    if (on) return false;                       // a doubled row's buffer is sent twice: no per-line island
#endif
    if (on && (!running || sig_off || !hdmi_on || use_stream)) return false;
    if (on && !audio_on) {
        faultlog_stage(10);
        hdmi_audio_init(V_TOTAL, V_FRONT_PORCH, V_SYNC_WIDTH);
        faultlog_stage(11);
        hdmi_audio_start();
        faultlog_stage(12);
    }
    audio_want = on;
    absolute_time_t limit = make_timeout_time_ms(40);
    while (audio_on != on && !time_reached(limit))
        *(volatile uint32_t *)&faultlog.t_thread = timer_hw->timerawl;
    if (on) faultlog_stage(13);
    if (!on && !audio_on) hdmi_audio_stop();
    return audio_on == on;
}

bool video_audio(void) { return audio_on; }

static char startup_line[128];             // video_init's summary, printed by video_report()

void video_report(void) {
    printf("%s", startup_line);
}

// HSTX serializer and command expander settings
static void hstx_setup(void) {
    // Serial output: 10 bits per TMDS symbol, 2 bits per HSTX clock (DDR),
    // so 5 HSTX clocks per pixel. The clock pins toggle every 5 cycles.
    hstx_ctrl_hw->csr = 0;
    hstx_ctrl_hw->csr =
        HSTX_CTRL_CSR_EXPAND_EN_BITS |
        5u << HSTX_CTRL_CSR_CLKDIV_LSB |
        5u << HSTX_CTRL_CSR_N_SHIFTS_LSB |
        2u << HSTX_CTRL_CSR_SHIFT_LSB |
        HSTX_CTRL_CSR_EN_BITS;

    // TMDS encoder for RGB332: lane 2 = red (3 bits), lane 1 = green (3), lane 0 = blue (2)
    hstx_ctrl_hw->expand_tmds =
        2  << HSTX_CTRL_EXPAND_TMDS_L2_NBITS_LSB |
        0  << HSTX_CTRL_EXPAND_TMDS_L2_ROT_LSB   |
        2  << HSTX_CTRL_EXPAND_TMDS_L1_NBITS_LSB |
        29 << HSTX_CTRL_EXPAND_TMDS_L1_ROT_LSB   |
        1  << HSTX_CTRL_EXPAND_TMDS_L0_NBITS_LSB |
        26 << HSTX_CTRL_EXPAND_TMDS_L0_ROT_LSB;

    // Pixels: 4 per FIFO word, 8 bits each. Control words: one per FIFO word.
    hstx_ctrl_hw->expand_shift =
        4 << HSTX_CTRL_EXPAND_SHIFT_ENC_N_SHIFTS_LSB |
        8 << HSTX_CTRL_EXPAND_SHIFT_ENC_SHIFT_LSB |
        1 << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB |
        0 << HSTX_CTRL_EXPAND_SHIFT_RAW_SHIFT_LSB;

    // Pin mapping: clock pair, then the three data lanes. Each pair's minus
    // pin carries the same data inverted.
    hstx_ctrl_hw->bit[HSTX_BIT_CLK]     = HSTX_CTRL_BIT0_CLK_BITS;
    hstx_ctrl_hw->bit[HSTX_BIT_CLK + 1] = HSTX_CTRL_BIT0_CLK_BITS | HSTX_CTRL_BIT0_INV_BITS;
    for (uint lane = 0; lane < 3; lane++) {
        int bit = lane_to_bit[lane];
        uint32_t sel = (lane * 10)     << HSTX_CTRL_BIT0_SEL_P_LSB |     // even bits, first half-cycle
                       (lane * 10 + 1) << HSTX_CTRL_BIT0_SEL_N_LSB;      // odd bits, second half
        hstx_ctrl_hw->bit[bit]     = sel;
        hstx_ctrl_hw->bit[bit + 1] = sel | HSTX_CTRL_BIT0_INV_BITS;
    }
}

// Restart the video output from scratch: reset the HSTX and both DMA
// channels and begin again at the top of the blanking lines, without audio.
// Recovers the picture if the HSTX has lost its place in the command stream.
static uint32_t dma_errors_seen = 0;           // restarts that found a channel stopped by a bus error
static bool dma_clear_error(uint ch_num) {
    // A channel that hit a bus error stays stopped until the error is cleared
    // (write 1 to clear, through the alias that doesn't start the channel)
    dma_channel_hw_t *ch = &dma_hw->ch[ch_num];
    uint32_t c = ch->al1_ctrl;
    const uint32_t err = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    if (!(c & err)) return false;
    ch->al1_ctrl = c | err | DMA_CH0_CTRL_TRIG_EN_BITS;
    return true;
}

void video_resync(void) {
    if (!running || sig_off) return;
    uint32_t irq = save_and_disable_interrupts();
    hw_clear_bits(&dma_hw->inte0, (1u << dma_ch_ping) | (1u << dma_ch_pong));
    dma_hw->abort = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    while (dma_hw->abort & ((1u << dma_ch_ping) | (1u << dma_ch_pong))) tight_loop_contents();
    bool e1 = dma_clear_error(dma_ch_ping), e2 = dma_clear_error(dma_ch_pong);
    if (e1 || e2) dma_errors_seen++;
    reset_block(RESETS_RESET_HSTX_BITS);
    unreset_block_wait(RESETS_RESET_HSTX_BITS);
    hstx_setup();

    audio_want = audio_on = false;
    blank1_ready = false;
    hdmi_on = hdmi_want;
    set_line_headers();
    dma_pong = false;
    v_scanline = 2;                             // as at start-up: two blanking lines are queued
    dma_hw->ch[dma_ch_ping].read_addr = (uintptr_t)vblank_line_vsync_off;
    dma_hw->ch[dma_ch_ping].transfer_count = count_of(vblank_line_vsync_off);
    dma_hw->ch[dma_ch_pong].read_addr = (uintptr_t)vblank_line_vsync_off;
    dma_hw->ch[dma_ch_pong].transfer_count = count_of(vblank_line_vsync_off);
    dma_hw->ints0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    hw_set_bits(&dma_hw->inte0, (1u << dma_ch_ping) | (1u << dma_ch_pong));
    restore_interrupts(irq);
    dma_channel_start(dma_ch_ping);
}

// Turn the signal off and on again (screen blanking with the monitor asleep).
// Off: stop both DMA channels, hold the HSTX in reset and let go of its pins
// (the monitor's termination then holds every pair at the same level: no
// clock, no signal). On: hand the pins back and start again as video_resync()
// does; the monitor takes a second or two to show the picture. Not while HDMI
// audio is playing (it rides in the signal).
static void video_gap_reset(void);
bool video_signal(bool on) {
    if (!running) return false;
    if (on) {
        if (!sig_off) return true;
        frame_count = frames_now();             // the count carries on from where the clock got to
        for (int pin = VIDEO_FIRST_GPIO; pin <= VIDEO_LAST_GPIO; pin++) gpio_set_function(pin, 0);   // HSTX
        sig_off = false;
        video_resync();
        video_gap_reset();
        return true;
    }
    if (sig_off) return true;
    if (audio_on) return false;
    uint32_t irq = save_and_disable_interrupts();
    hw_clear_bits(&dma_hw->inte0, (1u << dma_ch_ping) | (1u << dma_ch_pong));
    dma_hw->abort = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    while (dma_hw->abort & ((1u << dma_ch_ping) | (1u << dma_ch_pong))) tight_loop_contents();
    dma_hw->ints0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    off_f0 = frame_count;
    off_t0 = time_us_64();
    sig_off = true;
    restore_interrupts(irq);
    reset_block(RESETS_RESET_HSTX_BITS);
    for (int pin = VIDEO_FIRST_GPIO; pin <= VIDEO_LAST_GPIO; pin++) gpio_set_function(pin, GPIO_FUNC_NULL);
    return true;
}

bool video_signal_on(void) { return !sig_off; }

// Frames per second over 200 ms (60 when the output is healthy)
static float measure_fps(void) {
    uint32_t f0 = frames_now();
    uint64_t t0 = time_us_64();
    sleep_ms(200);
    uint32_t f1 = frames_now();
    return (f1 - f0) / ((float)(time_us_64() - t0) / 1e6f);
}

// What the output hardware is doing right now (for finding out why a picture
// was lost): clocks, the HSTX, both DMA channels, the interrupt, the pins
void video_diag(void) {
    if (!running) { printf("  video: not running\n"); return; }
    uint32_t f0 = frame_count;
    busy_wait_ms(100);
    uint32_t f1 = frame_count;
    printf("  video: %lu frames in 100 ms, signal %s, clk_sys %lu kHz, clk_hstx %lu kHz (ctrl %08lX)\n",
           (unsigned long)(f1 - f0), sig_off ? "off" : "on",
           (unsigned long)frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_SYS),
           (unsigned long)frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_HSTX),
           (unsigned long)clocks_hw->clk[clk_hstx].ctrl);
    printf("  hstx: csr %08lX, fifo stat %08lX\n", (unsigned long)hstx_ctrl_hw->csr, (unsigned long)hstx_fifo_hw->stat);
    for (int i = 0; i < 2; i++) {
        uint n = i ? dma_ch_pong : dma_ch_ping;
        dma_channel_hw_t *ch = &dma_hw->ch[n];
        printf("  dma %s (ch %u): ctrl %08lX, read %08lX, write %08lX, count %lu\n", i ? "pong" : "ping", n,
               (unsigned long)ch->al1_ctrl, (unsigned long)ch->read_addr, (unsigned long)ch->write_addr,
               (unsigned long)ch->transfer_count);
    }
    printf("  irq: inte0 %08lX, ints0 %08lX, DMA_IRQ_0 %s, v_scanline %u\n", (unsigned long)dma_hw->inte0,
           (unsigned long)dma_hw->ints0, irq_is_enabled(DMA_IRQ_0) ? "on" : "OFF", (unsigned)v_scanline);
    printf("  pins:");
    for (int pin = VIDEO_FIRST_GPIO; pin <= VIDEO_LAST_GPIO; pin++)
        printf(" %d=%lu", pin, (unsigned long)(io_bank0_hw->io[pin].ctrl & IO_BANK0_GPIO0_CTRL_FUNCSEL_BITS));
    printf("\n");
}

// The interrupt-wait figures start afresh (after a report, or a restart of the output)
static void video_gap_reset(void) {
    gap_armed = false;
    gap_max = 0;
    late_seen = false;
}

// Background check (call often): every 2 s, make sure frames are going out
// at about 60 a second. If the HSTX has lost its place, lines run several
// times too fast and the monitor shows nothing; restart the output.
static uint32_t resync_count = 0;
void video_task(void) {
    static uint64_t t_last;
    static uint32_t f_last;
    if (!running) return;
    uint64_t now = time_us_64();
    if (sig_off) { t_last = now; f_last = frames_now(); return; }   // nothing going out to check
    if (now - t_last < 2000000) return;
    uint32_t f = frame_count;
    float fps = (f - f_last) / ((float)(now - t_last) / 1e6f);
    bool first = (t_last == 0);
    t_last = now;
    f_last = f;
    uint32_t isr_max = isr_us_max, late = isr_catchups;     // (for the warning; from now on afresh)
    isr_us_max = 0;
    isr_catchups = 0;
    char usb[96];
    usbdisk_diag(usb, sizeof usb);
    if (first || (fps > 50.0f && fps < 70.0f)) return;
    uint32_t gmax = gap_max, lgap = late_gap, gpc = gap_pc;
    int gjob = gap_job, ljob = late_job;
    bool lseen = late_seen;
    video_resync();
    resync_count++;
    t_last = time_us_64();
    f_last = frame_count;
    static uint32_t errs_reported = 0;
    printf(ANSI_YELLOW "Video output was out of step (%.0f frames/s); restarted it%s" ANSI_RESET "\n", fps,
           dma_errors_seen != errs_reported ? " (its DMA had stopped on a bus error)" : "");
    errs_reported = dma_errors_seen;
    printf("  (video interrupt: longest line %lu us, %lu late; %s)\n", (unsigned long)isr_max, (unsigned long)late, usb);
    printf("  (longest wait between line interrupts %lu us, core 0 then: %s at PC %08lX", (unsigned long)gmax, cpuload_name(gjob),
           (unsigned long)gpc);
    if (lseen) printf("; first late line after %lu us, core 0: %s", (unsigned long)lgap, cpuload_name(ljob));
    printf(")\n");
    static uint32_t diag_shown = 0;             // the register dump: the first few times only
    if (diag_shown < 2) { diag_shown++; video_diag(); }
    video_gap_reset();
}

// Check the output is at 60 frames/s; restart it if not. True if it was fine.
static bool video_check_resync(void) {
    float fps = measure_fps();
    if (fps > 55.0f && fps < 65.0f) return true;
    video_resync();
    printf(ANSI_YELLOW "Video output was out of step (%.0f frames/s); restarted it" ANSI_RESET "\n", fps);
    return false;
}

void video_init(void) {
    build_islands();
#if VIDEO_FB_IN_PSRAM
    if (!choose_framebuffer()) return;          // no frame buffer at all: don't start
#endif
    hstx_setup();

    for (int pin = VIDEO_FIRST_GPIO; pin <= VIDEO_LAST_GPIO; pin++) {
        gpio_set_function(pin, 0);                  // function 0 = HSTX on GPIO12-19
        gpio_set_slew_rate(pin, GPIO_SLEW_RATE_FAST);           // sharp edges at ~300 Mbit/s
        gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_12MA); // into series R + monitor's 50 ohm
    }

    // DMA ping-pong, paced by the HSTX FIFO
    dma_ch_ping = (uint)dma_claim_unused_channel(true);
    dma_ch_pong = (uint)dma_claim_unused_channel(true);

    dma_channel_config c = dma_channel_get_default_config(dma_ch_ping);
    channel_config_set_chain_to(&c, dma_ch_pong);
    channel_config_set_dreq(&c, DREQ_HSTX);
    dma_channel_configure(dma_ch_ping, &c, &hstx_fifo_hw->fifo,
                          vblank_line_vsync_off, count_of(vblank_line_vsync_off), false);

    c = dma_channel_get_default_config(dma_ch_pong);
    channel_config_set_chain_to(&c, dma_ch_ping);
    channel_config_set_dreq(&c, DREQ_HSTX);
    dma_channel_configure(dma_ch_pong, &c, &hstx_fifo_hw->fifo,
                          vblank_line_vsync_off, count_of(vblank_line_vsync_off), false);

    // Each line buffer starts with the active-line sync commands
    set_line_headers();

    dma_hw->ints0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    dma_hw->inte0 = (1u << dma_ch_ping) | (1u << dma_ch_pong);
    irq_set_exclusive_handler(DMA_IRQ_0, video_dma_irq_entry);
    irq_set_priority(DMA_IRQ_0, PICO_HIGHEST_IRQ_PRIORITY);     // never delayed by USB, timers etc.
    irq_set_enabled(DMA_IRQ_0, true);

    // Give DMA priority on the bus so the video never starves
    bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS;

    // Start with a black screen; video_boot_screen() draws the splash later
    video_clear(VIDEO_BLACK);

    dma_channel_start(dma_ch_ping);
    running = true;

    uint32_t hstx_hz = clock_get_hz(clk_hstx);
    float refresh = hstx_hz * 2.0f / 10.0f / (H_TOTAL * V_TOTAL);
    snprintf(startup_line, sizeof startup_line,
           "\x1b[38;5;244mVideo: %s %dx%d RGB332 on GPIO%d-%d, HSTX %.1f MHz (640x480 @ %.1f Hz)\x1b[0m\n",
           hdmi_on ? "HDMI" : "DVI", VIDEO_WIDTH, VIDEO_HEIGHT, VIDEO_FIRST_GPIO, VIDEO_LAST_GPIO, hstx_hz / 1e6f, refresh);
}

bool video_running(void) { return running; }

uint32_t video_frames(void) { return frames_now(); }

// Boot screen options. Some monitors won't show a nearly all-black frame after
// locking on, so the splash can carry a white edge border and/or a non-black background.
#ifndef VIDEO_BOOT_BORDER
#define VIDEO_BOOT_BORDER   0       // 1 = 1-pixel white border at the screen edges
#endif
#ifndef VIDEO_BOOT_BG
#define VIDEO_BOOT_BG       VIDEO_RGB(64, 64, 64)   // dark gray (0x49, about 73/73/85); VIDEO_BLACK for black
#endif

// Startup splash: "shred OS" and the version, centered. Safe to call any time
// after video_init(); does nothing if video isn't running.
void video_boot_screen(void) {
    if (!running) return;
    video_wait_vsync();                     // draw between frames, so it appears all at once
    video_clear(VIDEO_BOOT_BG);
    video_draw_string(88 * S, 100 * S, "shred OS", VIDEO_YELLOW, VIDEO_BOOT_BG, 3 * S);
    video_draw_string(136 * S, 130 * S, CURRENT_BUILD_VERSION, VIDEO_WHITE, VIDEO_BOOT_BG, 2 * S);

#if VIDEO_BOOT_BORDER
    // 1-pixel white border at the very edges, like the test pattern
    video_fill_rect(0, 0, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, VIDEO_HEIGHT - 1, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
    video_fill_rect(VIDEO_WIDTH - 1, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
#endif
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void video_clear(uint8_t color) {
    if (!fb) return;
    memset(FB, color, FB_BYTES);
}

void video_pixel(int x, int y, uint8_t color) {
    if (!fb) return;
    if (x < 0 || y < 0 || x >= VIDEO_WIDTH || y >= VIDEO_HEIGHT) return;
    FB[y * VIDEO_WIDTH + x] = color;
}

void video_fill_rect(int x, int y, int w, int h, uint8_t color) {
    if (!fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > VIDEO_WIDTH)  w = VIDEO_WIDTH - x;
    if (y + h > VIDEO_HEIGHT) h = VIDEO_HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    for (int row = y; row < y + h; row++) {
        memset(&FB[row * VIDEO_WIDTH + x], color, (size_t)w);
    }
}

void video_draw_line(int x0, int y0, int x1, int y1, uint8_t color) {
    int dx = abs(x1 - x0), sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0), sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {                                      // Bresenham
        video_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void video_wait_vsync(void) {
    uint32_t f = frames_now();                      // advances as the blanking starts
    while (frames_now() == f) {
        tight_loop_contents();
    }
}

#define CHAR_W      6
#define CHAR_H      8
#define MAX_SCALE   8

void video_draw_char(int x, int y, char c, uint8_t fg, uint8_t bg, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    unsigned char uc = (unsigned char)c;
    if (uc < 0x20 || uc > 0x7E) uc = '?';
    const uint8_t *glyph = gfx_font5x7[uc - 0x20];

    for (int col = 0; col < CHAR_W; col++) {
        uint8_t bits = (col < 5) ? glyph[col] : 0;
        for (int row = 0; row < CHAR_H; row++) {
            bool on = (row < 7) && ((bits >> row) & 1);
            video_fill_rect(x + col * scale, y + row * scale, scale, scale, on ? fg : bg);
        }
    }
}

void video_draw_string(int x, int y, const char *s, uint8_t fg, uint8_t bg, uint8_t scale) {
    if (scale < 1) scale = 1;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    int start_x = x;
    for (; *s; s++) {
        if (*s == '\n') {
            x = start_x;
            y += CHAR_H * scale;
            continue;
        }
        if (x + CHAR_W * scale > VIDEO_WIDTH) {       // wrap at the right edge
            x = start_x;
            y += CHAR_H * scale;
        }
        if (y + CHAR_H * scale > VIDEO_HEIGHT) break;
        video_draw_char(x, y, *s, fg, bg, scale);
        x += CHAR_W * scale;
    }
}

void video_test_pattern(void) {
    static const uint8_t bars[8] = {
        VIDEO_WHITE, VIDEO_YELLOW, VIDEO_CYAN, VIDEO_GREEN, VIDEO_MAGENTA, VIDEO_RED, VIDEO_BLUE, VIDEO_BLACK,
    };
    char res[24];
    snprintf(res, sizeof(res), "%dx%d RGB332", VIDEO_WIDTH, VIDEO_HEIGHT);

    video_clear(VIDEO_BLACK);

    // Color bars across the top
    for (int i = 0; i < 8; i++) {
        video_fill_rect(i * 40 * S, 0, 40 * S, 60 * S, bars[i]);
    }

    // All 256 colors: 16 x 16 grid, color = row * 16 + column
    for (int i = 0; i < 256; i++) {
        video_fill_rect((8 + (i % 16) * 10) * S, (72 + (i / 16) * 7) * S, 10 * S, 7 * S, (uint8_t)i);
    }

    video_draw_string(184 * S, 76 * S,  "shred OS",    VIDEO_YELLOW, VIDEO_BLACK, 2 * S);
    video_draw_string(184 * S, 100 * S, res,           VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(184 * S, 112 * S, "256 colors",  VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(184 * S, 124 * S, "640x480 DVI", VIDEO_WHITE,  VIDEO_BLACK, S);
    video_draw_string(8 * S,   200 * S, "RED",   VIDEO_RED,   VIDEO_BLACK, 2 * S);
    video_draw_string(56 * S,  200 * S, "GREEN", VIDEO_GREEN, VIDEO_BLACK, 2 * S);
    video_draw_string(128 * S, 200 * S, "BLUE",  VIDEO_BLUE,  VIDEO_BLACK, 2 * S);

#if !VIDEO_PIXEL_DOUBLE
    // Fine detail only full resolution can show: 1-pixel checkerboard and stripes
    for (int y = 0; y < 48; y++) {
        for (int x = 0; x < 96; x++) {
            video_pixel(400 + x, 300 + y, ((x ^ y) & 1) ? VIDEO_WHITE : VIDEO_BLACK);
            video_pixel(512 + x, 300 + y, (x & 1) ? VIDEO_WHITE : VIDEO_BLACK);
        }
    }
    video_draw_string(400, 356, "1-pixel detail", VIDEO_WHITE, VIDEO_BLACK, 1);
#endif

    // 1-pixel border to check the edges are visible
    video_fill_rect(0, 0, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, VIDEO_HEIGHT - 1, VIDEO_WIDTH, 1, VIDEO_WHITE);
    video_fill_rect(0, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
    video_fill_rect(VIDEO_WIDTH - 1, 0, 1, VIDEO_HEIGHT, VIDEO_WHITE);
}

// ---------------------------------------------------------------------------
// Motion test
// ---------------------------------------------------------------------------

static video_tick_fn tick_fn = NULL;

void video_set_tick(video_tick_fn fn) { tick_fn = fn; }

#define BOX_COUNT       24
#define TOP_BAR_H       (12 * S)                    // title and frame rate

typedef struct {
    int x, y, dx, dy, size;
    uint8_t color;
} box_t;

// Thicker lines at full resolution so the cube is as visible as at 320x240
static void thick_line(int x0, int y0, int x1, int y1, uint8_t color) {
    for (int t = 0; t < S; t++) {
        video_draw_line(x0 + t, y0, x1 + t, y1, color);
        video_draw_line(x0, y0 + t, x1, y1 + t, color);
    }
}

void video_demo_motion(video_stop_fn should_stop) {
    static box_t boxes[BOX_COUNT];
    static const int8_t verts[8][3] = {
        {-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
        {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1},
    };
    static const uint8_t edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0}, {4,5},{5,6},{6,7},{7,4}, {0,4},{1,5},{2,6},{3,7},
    };

    const int W = VIDEO_WIDTH, H = VIDEO_HEIGHT;
    srand(time_us_32());
    for (int i = 0; i < BOX_COUNT; i++) {
        box_t *b = &boxes[i];
        b->size  = (8 + rand() % 13) * S;
        b->x     = rand() % (W - b->size);
        b->y     = TOP_BAR_H + rand() % (H - TOP_BAR_H - b->size);
        b->dx    = (1 + rand() % 3) * S * ((rand() & 1) ? 1 : -1);
        b->dy    = (1 + rand() % 3) * S * ((rand() & 1) ? 1 : -1);
        b->color = VIDEO_RGB(64 + rand() % 192, 64 + rand() % 192, 64 + rand() % 192);
    }

    video_clear(VIDEO_BLACK);
    video_fill_rect(0, 0, W, TOP_BAR_H, VIDEO_RGB(0, 40, 110));
    video_draw_string(4 * S, 2 * S, "shred OS motion test - any key stops",
                      VIDEO_YELLOW, VIDEO_RGB(0, 40, 110), S);

    int px[8], py[8];                               // cube as last drawn
    bool cube_drawn = false;
    float ax = 0.0f, ay = 0.0f;
    const int cx = W / 2, cy = (H + TOP_BAR_H) / 2;
    const float scale = H * 0.9f;

    uint32_t frames = 0, missed = 0, fps_frames = 0;
    uint64_t start = time_us_64(), fps_time = start;
    video_wait_vsync();
    uint32_t last = frames_now();

    while (!(should_stop && should_stop())) {
        video_wait_vsync();
        uint32_t now = frames_now();
        if (now - last > 1) missed += now - last - 1;   // drawing took longer than a frame
        last = now;

        // Erase everything at its old position first, then draw at the new one
        if (cube_drawn) {
            for (int e = 0; e < 12; e++) {
                thick_line(px[edges[e][0]], py[edges[e][0]],
                           px[edges[e][1]], py[edges[e][1]], VIDEO_BLACK);
            }
        }
        for (int i = 0; i < BOX_COUNT; i++) {
            box_t *b = &boxes[i];
            video_fill_rect(b->x, b->y, b->size, b->size, VIDEO_BLACK);
            b->x += b->dx;
            b->y += b->dy;
            if (b->x < 0)                   { b->x = 0;                       b->dx = -b->dx; }
            if (b->x > W - b->size)         { b->x = W - b->size;             b->dx = -b->dx; }
            if (b->y < TOP_BAR_H)           { b->y = TOP_BAR_H;               b->dy = -b->dy; }
            if (b->y > H - b->size)         { b->y = H - b->size;             b->dy = -b->dy; }
        }
        for (int i = 0; i < BOX_COUNT; i++) {
            video_fill_rect(boxes[i].x, boxes[i].y, boxes[i].size, boxes[i].size, boxes[i].color);
        }

        // Spinning cube: rotate about X and Y, then perspective projection
        float sx = sinf(ax), cxr = cosf(ax), sy = sinf(ay), cyr = cosf(ay);
        for (int v = 0; v < 8; v++) {
            float x = verts[v][0], y = verts[v][1], z = verts[v][2];
            float y1 = y * cxr - z * sx,  z1 = y * sx + z * cxr;     // about X
            float x2 = x * cyr + z1 * sy, z2 = -x * sy + z1 * cyr;   // about Y
            float d  = scale / (z2 + 5.0f);
            px[v] = cx + (int)(x2 * d);
            py[v] = cy + (int)(y1 * d);
        }
        for (int e = 0; e < 12; e++) {
            thick_line(px[edges[e][0]], py[edges[e][0]],
                       px[edges[e][1]], py[edges[e][1]], VIDEO_WHITE);
        }
        cube_drawn = true;
        ax += 0.021f;
        ay += 0.033f;

        // Frame rate, updated once a second in the title bar
        frames++;
        fps_frames++;
        uint64_t t = time_us_64();
        if (t - fps_time >= 1000000) {
            char buf[24];
            snprintf(buf, sizeof(buf), "%5.1f fps", fps_frames * 1e6f / (float)(t - fps_time));
            video_draw_string(W - 60 * S, 2 * S, buf, VIDEO_WHITE, VIDEO_RGB(0, 40, 110), S);
            fps_frames = 0;
            fps_time = t;
            if (tick_fn) tick_fn();                 // e.g. LCD status refresh, once a second
        }
    }

    float secs = (time_us_64() - start) / 1e6f;
    printf("Motion test: %lu frames in %.1f s (%.1f fps), %lu missed frames\n",
           (unsigned long)frames, secs, secs > 0 ? frames / secs : 0.0f, (unsigned long)missed);
    video_clear(VIDEO_BLACK);
}

// ---------------------------------------------------------------------------
// Benchmark
// ---------------------------------------------------------------------------

static const char *fb_location(void) { return fb ? fb_where : "none"; }

static float line_time_us(void) {
    return H_TOTAL * 10.0f / (clock_get_hz(clk_hstx) * 2.0f) * 1e6f;   // 5 HSTX clocks per pixel, DDR
}

// MB/s from bytes and microseconds (bytes per microsecond = MB/s)
static float rate(uint64_t bytes, uint64_t us) { return us ? (float)bytes / (float)us : 0.0f; }

void video_bench(void) {
    if (!running) {
        printf("Video is not running\n");
        return;
    }
    printf("\nVideo drawing benchmark: %dx%d frame buffer in %s at %08lX\n",
           VIDEO_WIDTH, VIDEO_HEIGHT, fb_location(), (unsigned long)(uintptr_t)FB);

    uint32_t late0 = late_lines;
    copy_us_max = 0;
    fetch_us_max = 0;
    uint32_t acc0 = xip_ctrl_hw->ctr_acc, hit0 = xip_ctrl_hw->ctr_hit;
    uint64_t t, us;

    // Full-screen clears (memset)
    t = time_us_64();
    for (int i = 0; i < 10; i++) video_clear((uint8_t)(i * 37));
    us = time_us_64() - t;
    printf("  Clear screen      : %7.2f ms each   %6.1f MB/s\n", us / 10000.0f, rate(10ull * FB_BYTES, us));

    // 32x32 filled rectangles
    srand(1);
    t = time_us_64();
    for (int i = 0; i < 2000; i++) {
        video_fill_rect(rand() % (VIDEO_WIDTH - 32), rand() % (VIDEO_HEIGHT - 32), 32, 32, (uint8_t)rand());
    }
    us = time_us_64() - t;
    printf("  32x32 rectangles  : %7.2f us each   %6.1f MB/s\n", us / 2000.0f, rate(2000ull * 32 * 32, us));

    // Single pixels at random positions
    t = time_us_64();
    for (int i = 0; i < 100000; i++) {
        video_pixel(rand() % VIDEO_WIDTH, rand() % VIDEO_HEIGHT, (uint8_t)i);
    }
    us = time_us_64() - t;
    printf("  Random pixels     : %7.3f us each   %6.2f Mpixel/s\n", us / 100000.0f, rate(100000, us));

    // Text at scale 1 (each character is 48 one-pixel rectangles)
    static const char msg[] = "shred OS benchmark 0123456789";
    t = time_us_64();
    for (int i = 0; i < 300; i++) {
        video_draw_string(rand() % (VIDEO_WIDTH - 180), rand() % (VIDEO_HEIGHT - 8), msg,
                          VIDEO_WHITE, VIDEO_BLACK, 1);
    }
    us = time_us_64() - t;
    printf("  Text (scale 1)    : %7.2f us/char   %6.0f chars/s\n",
           us / (300.0f * (sizeof(msg) - 1)), rate(300ull * (sizeof(msg) - 1) * 1000000ull, us));

    // Reading the whole frame buffer (32-bit words)
    const volatile uint32_t *src = (const volatile uint32_t *)FB;
    uint32_t sum = 0;
    t = time_us_64();
    for (int pass = 0; pass < 5; pass++) {
        for (uint i = 0; i < FB_BYTES / 4; i++) sum += src[i];
    }
    us = time_us_64() - t;
    printf("  Read frame buffer : %7.2f ms each   %6.1f MB/s  (checksum %08lX)\n",
           us / 5000.0f, rate(5ull * FB_BYTES, us), (unsigned long)sum);

    // Scrolling: move the whole screen up 8 rows (memmove)
    t = time_us_64();
    for (int i = 0; i < 10; i++) {
        memmove(FB, FB + 8 * VIDEO_WIDTH, FB_BYTES - 8 * VIDEO_WIDTH);
    }
    us = time_us_64() - t;
    printf("  Scroll 8 rows     : %7.2f ms each   %6.1f MB/s\n",
           us / 10000.0f, rate(10ull * (FB_BYTES - 8 * VIDEO_WIDTH), us));

    uint32_t acc = xip_ctrl_hw->ctr_acc - acc0, hit = xip_ctrl_hw->ctr_hit - hit0;
    if (use_stream) {
        printf("  Row fetch (DMA)   : longest %lu us of a %.1f us line; %lu late row%s\n",
               (unsigned long)fetch_us_max, line_time_us(), (unsigned long)(late_lines - late0),
               late_lines - late0 == 1 ? "" : "s");
    } else {
        printf("  Scanline copy     : longest %lu us of a %.1f us line; %lu late line%s\n",
               (unsigned long)copy_us_max, line_time_us(), (unsigned long)(late_lines - late0),
               late_lines - late0 == 1 ? "" : "s");
    }
    printf("  XIP cache         : %.1f%% hits during the test (%lu accesses)\n\n",
           acc ? 100.0f * hit / acc : 0.0f, (unsigned long)acc);

    video_clear(VIDEO_BLACK);
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  video          Status and this help\n");
    printf("  video test [N] Test N (default 1): 1 = test pattern, 2 = motion,\n");
    printf("                 3 = motion with Ode to Joy as HDMI audio (any key stops 2, 3)\n");
    printf("  video clear    Clear the screen to black\n");
    printf("  video reset    Restart the video output (if the picture is lost)\n");
    printf("  video bench    Drawing speed test (clears the screen)\n");
    printf("\n");
    printf("  %dx%d RGB332 frame buffer, %u KB in %s\n",
           VIDEO_WIDTH, VIDEO_HEIGHT, (unsigned)(FB_BYTES / 1024), fb_location());
    printf("  Sent as 640x480 on GPIO%d-%d.\n", VIDEO_FIRST_GPIO, VIDEO_LAST_GPIO);
    printf("\n");
}

// 'video test 3': the motion test with the demo song as HDMI audio
// Turn audio on with the given variant, measure the frame rate for 200 ms,
// and turn it off again. Returns frames per second (0 if audio didn't start).
static float audio_fps_probe(uint variant) {
    audio_variant = variant;
    if (!video_set_audio(true)) { audio_variant = 0; return 0.0f; }
    faultlog_watch_feed();
    sleep_ms(30);
    float fps = measure_fps();
    video_set_audio(false);
    audio_variant = 0;
    faultlog_watch_feed();
    hdmi_audio_stop();
    video_check_resync();                           // make sure normal video is back
    faultlog_watch_feed();
    return fps;
}

static void video_test_audio_check(void) {
    bool was_hdmi = video_hdmi();
    if (!was_hdmi) video_set_hdmi(true);
    faultlog_watch_start("video test 3 check", 3000);
    static const char *const names[] = {
        "normal islands (RAW + 68 island words)",
        "no RAW command (RAW_REPEAT + NOPs)",
        "RAW + 68 plain sync words",
    };
    for (uint var = 0; var < 3; var++) {
        faultlog_stage(20 + var);
        float fps = audio_fps_probe(var);
        sleep_ms(100);                              // the monitor gets normal video in between
        printf("  %-40s %6.1f frames/s%s\n", names[var], fps,
               (fps > 55.0f && fps < 65.0f) ? "" : ANSI_RED "  wrong" ANSI_RESET);
        faultlog_watch_feed();
    }
    faultlog_watch_stop();
    if (!was_hdmi) video_set_hdmi(false);
    printf("  (60.0 is right: each line must still last 800 pixel clocks)\n");
}

static bool test3_should_stop(void) {
    faultlog_watch_feed();
    faultlog_stage(4);
    return console_key_pressed();
}

static void video_test_hdmi_audio(bool null_only) {
#if VIDEO_PIXEL_DOUBLE
    printf(ANSI_RED "HDMI audio needs the full-resolution frame buffer (VIDEO_PIXEL_DOUBLE 0)" ANSI_RESET "\n");
    return;
#endif
    if (use_stream) {
        printf(ANSI_RED "HDMI audio doesn't work with the PSRAM streaming frame buffer" ANSI_RESET "\n");
        return;
    }
    // Check the cost first: island building must leave core 0 time to spare
    float us_pkt, us_smp;
    hdmi_audio_bench(&us_pkt, &us_smp);
    float load = (HDMI_AUDIO_PACKETS_PER_SEC * us_pkt + HDMI_AUDIO_RATE * us_smp) / 1e4f;
    printf("Audio cost: %.1f us per packet, %.2f us per sample: about %.0f%% of core 0\n",
           us_pkt, us_smp, load);
    if (load > 70.0f) {
        printf(ANSI_RED "Too slow for HDMI audio on this build; not starting" ANSI_RESET "\n");
        return;
    }

    // If the board hangs or crashes, it restarts and reports what it saw
    faultlog_watch_start("video test 3", 3000);
    faultlog.frames0 = frame_count;
    faultlog.pkt_ns = (uint32_t)(us_pkt * 1000.0f);
    faultlog.smp_ns = (uint32_t)(us_smp * 1000.0f);
    diag_live = true;
    faultlog_stage(1);
    bool was_hdmi = video_hdmi();
    if (!was_hdmi) {
        printf("Switching to HDMI signaling for the test (DVI can't carry audio)\n");
        video_set_hdmi(true);
    }
    hdmi_audio_null_only(null_only);
    faultlog_stage(2);
    // Safety: check the audio lines keep the right timing before running the test
    float fps = audio_fps_probe(0);
    if (fps < 55.0f || fps > 65.0f) {
        diag_live = false;
        faultlog_watch_stop();
        hdmi_audio_null_only(false);
        if (!was_hdmi) video_set_hdmi(false);
        printf(ANSI_RED "Audio lines run at %.1f frames/s instead of 60: not starting" ANSI_RESET "\n", fps);
        printf("('video test 3 check' tries other island formats)\n");
        return;
    }
    if (!video_set_audio(true)) {
        diag_live = false;
        faultlog_watch_stop();
        printf(ANSI_RED "HDMI audio didn't start" ANSI_RESET "\n");
        if (!was_hdmi) video_set_hdmi(false);
        return;
    }
    faultlog_stage(3);
    if (null_only) printf("Motion test, audio islands with null packets only (no sound). Any key stops.\n");
    else           printf("Motion test with HDMI audio: %s, 48 kHz stereo. Any key stops.\n", song_title());
    uint32_t f0 = frame_count, late0 = late_lines;
    sleep_ms(200);                                  // let the counters settle, then measure
    isr_us_max = 0;
    isr_catchups = 0;
    uint64_t t0 = time_us_64();
    vterm_pause();
    video_demo_motion(test3_should_stop);
    faultlog_stage(5);
    vterm_resume();
    uint32_t isr_max = isr_us_max, catchups = isr_catchups;
    uint32_t frames = frame_count - f0, late = late_lines - late0;
    video_set_audio(false);
    hdmi_audio_null_only(false);
    diag_live = false;
    video_check_resync();
    faultlog_watch_stop();
    uint32_t sent = hdmi_audio_samples_sent();
    float secs = (float)(time_us_64() - t0) / 1e6f;
    if (!was_hdmi) video_set_hdmi(false);
    printf("HDMI audio: %lu samples in %.1f s (%.0f per second; 48000 expected)\n",
           (unsigned long)sent, secs, secs > 0 ? sent / secs : 0.0f);
    printf("  Frames %lu (%.1f/s), late lines %lu, null islands %lu\n",
           (unsigned long)frames, secs > 0 ? frames / (secs + 0.2f) : 0.0f,
           (unsigned long)late, (unsigned long)hdmi_audio_underruns());
    printf("  Island building: %.0f%% of core 0, cut short by its budget %lu times\n",
           secs > 0 ? hdmi_audio_build_us() / (secs * 1e4f) : 0.0f,
           (unsigned long)hdmi_audio_budget_hits());
    printf("  Video interrupt: longest line %lu us (budget %.1f), %lu lines serviced late\n",
           (unsigned long)isr_max, line_time_us(), (unsigned long)catchups);
}

bool video_handle(const char *line) {
    if (strncmp(line, "video", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;

    const char *args = line + 5;
    while (*args == ' ') args++;

    if (*args == '\0') {
        uint32_t hstx_hz = clock_get_hz(clk_hstx);
        printf("Video: %s, %s, HSTX %.1f MHz, refresh %.1f Hz (calculated)\n",
               hdmi_on ? "HDMI" : "DVI", running ? "running" : "not started",
               hstx_hz / 1e6f, hstx_hz * 2.0f / 10.0f / (H_TOTAL * V_TOTAL));
        if (running) {
            // Count frames for half a second to confirm video is really going out
            if (sig_off) printf("  Signal      : off (the screen is blanked and the monitor may sleep; a key brings it back)\n");
            uint32_t f0 = frames_now();
            sleep_ms(500);
            uint32_t frames = frames_now() - f0;
            printf("  Frames      : %lu total, %.1f per second (%s)\n",
                   (unsigned long)frames_now(), frames * 2.0f, sig_off ? "counted by the clock" : "measured");
            printf("  Frame buf   : %s at %08lX\n", fb_location(), (unsigned long)(uintptr_t)FB);
            printf("  Restarts    : %lu (output found out of step and restarted)\n", (unsigned long)resync_count);
            if (use_stream) {
                uint32_t late = late_lines;
                printf("  Row fetch   : streaming DMA, longest %lu us of %.1f (%lu at startup)\n",
                       (unsigned long)fetch_us_max, line_time_us(), (unsigned long)stream_test_us);
                printf("  Late rows   : %lu since the last 'video', %lu total\n",
                       (unsigned long)(late - late_reported), (unsigned long)late);
                late_reported = late;
                fetch_us_max = 0;
            } else {
                printf("  Row copy    : longest %lu us of a %.1f us line; %lu late lines total\n",
                       (unsigned long)copy_us_max, line_time_us(), (unsigned long)late_lines);
                printf("  Waits       : longest %lu us between line interrupts (core 0: %s, at PC %08lX)\n",
                       (unsigned long)gap_max, cpuload_name(gap_job), (unsigned long)gap_pc);
                video_gap_reset();
            }
            copy_us_max = 0;
            const uint ch[2] = { dma_ch_ping, dma_ch_pong };
            for (int i = 0; i < 2; i++) {
                uint32_t ctrl = dma_hw->ch[ch[i]].ctrl_trig;
                printf("  DMA ch %-2u   : %s%s%s\n", ch[i],
                       (ctrl & DMA_CH0_CTRL_TRIG_BUSY_BITS) ? "busy" : "idle",
                       (ctrl & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS)  ? ", " ANSI_RED "READ ERROR" ANSI_RESET  : "",
                       (ctrl & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS) ? ", " ANSI_RED "WRITE ERROR" ANSI_RESET : "");
            }
        }
        print_usage();
    } else if (strcmp(args, "test") == 0 || strcmp(args, "test 1") == 0) {
        if (vterm_active()) {
            // The HDMI console owns the screen: show the pattern until a key
            printf("Video test pattern: press any key to return to the console\n");
            vterm_pause();
            video_test_pattern();
            while (!console_key_pressed()) sleep_ms(20);
            vterm_resume();
        } else {
            video_test_pattern();
            printf("Video test pattern drawn\n");
        }
    } else if (strcmp(args, "test 2") == 0) {
        printf("Motion test running, press any key to stop\n");
        vterm_pause();
        video_demo_motion(console_key_pressed);
        vterm_resume();
    } else if (strcmp(args, "test 3") == 0) {
        video_test_hdmi_audio(false);
    } else if (strcmp(args, "test 3 null") == 0) {
        video_test_hdmi_audio(true);
    } else if (strcmp(args, "test 3 check") == 0) {
        video_test_audio_check();
    } else if (strcmp(args, "reset") == 0) {
        video_resync();
        printf("Video output restarted\n");
    } else if (strcmp(args, "bench") == 0) {
        vterm_pause();
        video_bench();
        vterm_resume();
    } else if (strcmp(args, "clear") == 0) {
        if (vterm_active()) vterm_clear();      // the console owns the screen: clear its text
        else                video_clear(VIDEO_BLACK);
    } else {
        printf(ANSI_RED "Unknown video command: %s" ANSI_RESET " (type 'video')\n", args);
    }
    return true;
}
