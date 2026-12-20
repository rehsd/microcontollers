#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "console.h"
#include "player.h"
#include "i2cbus.h"
#include "eeprom.h"
#include "i2s_slave.pio.h"
#include "song.h"
#include "wm8960.h"

// ---------------------------------------------------------------------------
// WM8960 registers used here (9-bit values)
// ---------------------------------------------------------------------------

#define R_LINVOL        0x00    // left input PGA volume
#define R_RINVOL        0x01    // right input PGA volume
#define R_LOUT1_VOL     0x02    // headphone left volume
#define R_ROUT1_VOL     0x03    // headphone right volume
#define R_CLOCKING1     0x04    // ADCDIV, DACDIV, SYSCLKDIV, CLKSEL
#define R_DAC_CTRL1     0x05    // DAC soft mute
#define R_AUDIO_IF      0x07    // master/slave, word length, format
#define R_CLOCKING2     0x08    // BCLK divider
#define R_LDAC_VOL      0x0A
#define R_RDAC_VOL      0x0B
#define R_RESET         0x0F
#define R_POWER1        0x19    // VMID, VREF
#define R_POWER2        0x1A    // DACs, outputs, PLL
#define R_ADCL_PATH     0x20    // left input signal path (mic boost)
#define R_ADCR_PATH     0x21    // right input signal path
#define R_LOUT_MIX      0x22    // left output mixer
#define R_ROUT_MIX      0x25    // right output mixer
#define R_LOUT2_VOL     0x28    // speaker left volume
#define R_LBYPASS       0x2D    // left boost mixer -> left output mixer
#define R_RBYPASS       0x2E    // right boost mixer -> right output mixer
#define R_ROUT2_VOL     0x29    // speaker right volume
#define R_POWER3        0x2F    // output mixers
#define R_CLASSD1       0x31    // speaker amplifier enables
#define R_PLL_N         0x34
#define R_PLL_K1        0x35
#define R_PLL_K2        0x36
#define R_PLL_K3        0x37

#define VOL_UPDATE      0x100   // OUT1VU / SPKVU / DACVU: latch both channels
#define VOL_MIN         0x30    // -73 dB; lower values mute
#define VOL_MAX         0x79    // 0 dB (0x7F would be +6 dB)

#define VOLUME_DEFAULT  40

// ---------------------------------------------------------------------------
// I2S stream
// ---------------------------------------------------------------------------

#define BUF_FRAMES      256                         // 5.3 ms per buffer at 48 kHz
#define TONE_AMPLITUDE  16000                       // about -6 dBFS
#define SINE_SIZE       256

static uint32_t __attribute__((aligned(4))) buf[2][BUF_FRAMES];    // L << 16 | R
static int16_t  sine[SINE_SIZE];

static PIO      pio;
static uint     sm;
static uint     dma_ch[2];
static volatile uint32_t frames_sent = 0;
static volatile uint32_t phase = 0, phase_step = 0;     // tone generator
static uint32_t tone_hz = 0;
static volatile wm8960_source_fn source = NULL;         // e.g. the demo song

static bool     present = false;
static int      volume = VOLUME_DEFAULT;
static uint16_t reg_cache[56];                  // the codec is write-only: remember what was written
static uint32_t writes_ok = 0, writes_failed = 0;

// ---------------------------------------------------------------------------
// Codec control (I2C, write-only)
// ---------------------------------------------------------------------------

// Register write: 7-bit address and 9-bit data packed into two bytes
static bool write_reg(uint8_t reg, uint16_t value) {
    uint8_t b[2] = { (uint8_t)((reg << 1) | ((value >> 8) & 1)), (uint8_t)(value & 0xFF) };
    bool ok = i2cbus_write(WM8960_ADDR, b, 2);
    if (ok) {
        writes_ok++;
        if (reg < count_of(reg_cache)) reg_cache[reg] = value & 0x1FF;
    } else {
        writes_failed++;
    }
    return ok;
}

// 100% = 0 dB, each 2.5% below that = 1 dB quieter (1% = about -40 dB); 0 = mute
static uint16_t percent_to_reg(int percent) {
    if (percent <= 0) return 0;                     // below VOL_MIN = mute
    if (percent > 100) percent = 100;
    return (uint16_t)(VOL_MAX - (100 - percent) * 40 / 100);
}

void wm8960_set_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    volume = percent;
    if (!present) return;
    uint16_t v = percent_to_reg(percent);
    write_reg(R_LOUT1_VOL, v);
    write_reg(R_ROUT1_VOL, v | VOL_UPDATE);         // headphones
    write_reg(R_LOUT2_VOL, v);
    write_reg(R_ROUT2_VOL, v | VOL_UPDATE);         // speakers
}

int wm8960_get_volume(void) { return volume; }

// ---- The volume is kept in the EEPROM ----
// Four bytes: 'A' 'V', the volume (0-100), and that byte inverted as a check.
// Anything else there (a blank EEPROM reads 0xFF) means "nothing saved".
static bool volume_load(void) {
    uint8_t r[4];
    if (!eeprom_present() || !eeprom_read(WM8960_EEPROM_ADDR, r, sizeof r)) return false;
    if (r[0] != 'A' || r[1] != 'V' || r[2] > 100 || r[3] != (uint8_t)~r[2]) return false;
    volume = r[2];
    return true;
}

static bool volume_save(void) {
    uint8_t want[4] = { 'A', 'V', (uint8_t)volume, (uint8_t)~(uint8_t)volume }, have[4];
    if (!eeprom_present()) return false;
    if (eeprom_read(WM8960_EEPROM_ADDR, have, sizeof have) && memcmp(have, want, sizeof want) == 0) return true;
    return eeprom_write(WM8960_EEPROM_ADDR, want, sizeof want) &&
           eeprom_read(WM8960_EEPROM_ADDR, have, sizeof have) && memcmp(have, want, sizeof want) == 0;
}

bool wm8960_save_volume(void) { return volume_save(); }

static bool codec_setup(void) {
    if (!write_reg(R_RESET, 0x000)) return false;   // no ACK: codec not there
    sleep_ms(10);

    // Power: VMID (2 x 50k) and the reference first, then let them settle
    write_reg(R_POWER1, 0x0C0);
    sleep_ms(100);

    // PLL: 24 MHz crystal / 2 = 12 MHz, x 8.192 = 98.304 MHz (fractional mode).
    // The PLL's fixed /4 and SYSCLKDIV /2 then give SYSCLK = 12.288 MHz = 256 x 48 kHz.
    write_reg(R_PLL_N,  0x020 | 0x010 | 8);         // SDM (fractional), prescale /2, N = 8
    write_reg(R_PLL_K1, 0x31);                      // K = 0x3126E9
    write_reg(R_PLL_K2, 0x26);
    write_reg(R_PLL_K3, 0xE9);

    // DACs, headphone (OUT1) and speaker (SPK) outputs, PLL
    write_reg(R_POWER2, 0x100 | 0x080 | 0x040 | 0x020 | 0x010 | 0x008 | 0x001);
    sleep_ms(5);                                    // PLL lock

    // SYSCLK from the PLL, SYSCLKDIV /2, DACDIV /1 (LRCK = SYSCLK / 256 = 48 kHz)
    write_reg(R_CLOCKING1, 0x004 | 0x001);
    // BCLK = SYSCLK / 8 = 1.536 MHz = 32 x 48 kHz (16 bits per channel)
    write_reg(R_CLOCKING2, 0x1C0 | 0x007);

    // Codec is the I2S master, 16-bit words, I2S format
    write_reg(R_AUDIO_IF, 0x040 | 0x002);

    // DAC to the output mixers, mixers powered
    write_reg(R_LOUT_MIX, 0x100);
    write_reg(R_ROUT_MIX, 0x100);
    write_reg(R_POWER3, 0x008 | 0x004);

    // DAC digital volume 0 dB, both speaker amplifier channels on
    write_reg(R_LDAC_VOL, 0x0FF);
    write_reg(R_RDAC_VOL, 0x0FF | VOL_UPDATE);
    write_reg(R_CLASSD1, 0x0F7);

    present = true;
    wm8960_set_volume(volume);

    write_reg(R_DAC_CTRL1, 0x000);                  // unmute the DAC
    return true;
}

// Analog test path that doesn't use I2S at all: the HAT's microphones go
// through the input PGAs and boost mixers straight into the output mixers.
// If you hear the microphones, the outputs, amplifiers and analog setup work.
static void mic_loopback(bool on) {
    if (on) {
        write_reg(R_POWER1, reg_cache[R_POWER1] | 0x020 | 0x010 | 0x002);  // AINL, AINR, mic bias
        write_reg(R_POWER3, reg_cache[R_POWER3] | 0x020 | 0x010);          // LMIC, RMIC
        write_reg(R_ADCL_PATH, 0x100 | 0x020 | 0x008);  // LINPUT1 to PGA, +20 dB boost, boost on
        write_reg(R_ADCR_PATH, 0x100 | 0x020 | 0x008);
        write_reg(R_LINVOL, 0x017);                     // input PGA 0 dB, unmuted
        write_reg(R_RINVOL, 0x017 | VOL_UPDATE);
        write_reg(R_LBYPASS, 0x080);                    // boost mixer -> output mixer, 0 dB
        write_reg(R_RBYPASS, 0x080);
    } else {
        write_reg(R_LBYPASS, 0x000);
        write_reg(R_RBYPASS, 0x000);
        write_reg(R_POWER3, reg_cache[R_POWER3] & ~(0x020 | 0x010));
        write_reg(R_POWER1, reg_cache[R_POWER1] & ~(0x020 | 0x010 | 0x002));
    }
}

// ---------------------------------------------------------------------------
// Sample generation and DMA
// ---------------------------------------------------------------------------

static void fill_buffer(uint32_t *dst) {
    wm8960_source_fn fn = source;
    if (fn) {
        fn(dst, BUF_FRAMES);
        return;
    }
    uint32_t step = phase_step;
    if (step == 0) {
        memset(dst, 0, BUF_FRAMES * sizeof(uint32_t));
        return;
    }
    uint32_t p = phase;
    for (int i = 0; i < BUF_FRAMES; i++) {
        uint16_t s = (uint16_t)sine[p >> 24];
        dst[i] = ((uint32_t)s << 16) | s;           // same sample left and right
        p += step;
    }
    phase = p;
}

// A buffer finished: refill it and re-arm its channel. The other channel is
// already playing, so there is a whole buffer (5.3 ms) to do this.
static void audio_dma_irq(void) {
    for (int i = 0; i < 2; i++) {
        uint ch = dma_ch[i];
        if (dma_hw->ints1 & (1u << ch)) {
            dma_hw->ints1 = 1u << ch;
            fill_buffer(buf[i]);
            dma_hw->ch[ch].read_addr = (uintptr_t)buf[i];
            dma_hw->ch[ch].transfer_count = BUF_FRAMES;
            frames_sent += BUF_FRAMES;
        }
    }
}

static void stream_start(void) {
    for (int i = 0; i < SINE_SIZE; i++) {
        sine[i] = (int16_t)(TONE_AMPLITUDE * sinf(2.0f * 3.14159265f * i / SINE_SIZE));
    }
    memset(buf, 0, sizeof(buf));

    // PIO2: PIO0 and PIO1 belong to the USB host (Pico-PIO-USB only supports
    // those two), and the USB host starts later on core 1 with fixed choices
    pio = pio2;
    sm  = (uint)pio_claim_unused_sm(pio, true);
    uint offset = pio_add_program(pio, &i2s_slave_tx_program);
    i2s_slave_tx_program_init(pio, sm, offset, WM8960_PIN_DIN, WM8960_PIN_BCK);

    // Two DMA channels take turns feeding the PIO, each chaining to the other
    dma_ch[0] = (uint)dma_claim_unused_channel(true);
    dma_ch[1] = (uint)dma_claim_unused_channel(true);
    for (int i = 0; i < 2; i++) {
        dma_channel_config c = dma_channel_get_default_config(dma_ch[i]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_dreq(&c, pio_get_dreq(pio, sm, true));
        channel_config_set_chain_to(&c, dma_ch[i ^ 1]);
        dma_channel_configure(dma_ch[i], &c, &pio->txf[sm], buf[i], BUF_FRAMES, false);
        dma_channel_set_irq1_enabled(dma_ch[i], true);
    }
    irq_set_exclusive_handler(DMA_IRQ_1, audio_dma_irq);
    irq_set_enabled(DMA_IRQ_1, true);       // default priority: below the video interrupt

    pio_sm_set_enabled(pio, sm, true);
    dma_channel_start(dma_ch[0]);
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

bool wm8960_init(void) {
    bool saved = volume_load();         // before the codec is set up, so it starts at this volume
    if (!codec_setup()) {
        printf("\x1b[38;5;244mAudio: no WM8960 at 0x%02X\x1b[0m\n", WM8960_ADDR);
        return false;
    }
    stream_start();
    printf("\x1b[38;5;244mAudio: WM8960 at 0x%02X, I2S %d kHz 16-bit, GPIO BCK %d LRCK %d DIN %d\x1b[0m\n",
           WM8960_ADDR, WM8960_SAMPLE_RATE / 1000, WM8960_PIN_BCK, WM8960_PIN_LRCK, WM8960_PIN_DIN);
    printf("\x1b[38;5;244mAudio: volume %d%% (%s)\x1b[0m\n", volume, saved ? "saved setting" : "default");
    if (writes_failed) {
        printf(ANSI_YELLOW "Audio: %lu of %lu codec register writes were not acknowledged" ANSI_RESET "\n",
               (unsigned long)writes_failed, (unsigned long)(writes_ok + writes_failed));
    } else {
        printf("\x1b[38;5;244mAudio: all %lu codec register writes acknowledged\x1b[0m\n",
               (unsigned long)writes_ok);
    }
    return true;
}

bool wm8960_present(void) { return present; }

void wm8960_set_source(wm8960_source_fn fn) { source = fn; }
wm8960_source_fn wm8960_get_source(void) { return source; }

// No song, no tone, and both DMA buffers zeroed: silent even if the refill
// interrupt is held off for a while (the DMA then replays the buffers as they are)
void wm8960_silence(void) {
    source = NULL;
    phase_step = 0;
    memset(buf, 0, sizeof buf);
}

void wm8960_tone(uint32_t hz) {
    tone_hz = hz;
    // Phase step for a 32-bit accumulator: hz * 2^32 / sample rate
    phase_step = (uint32_t)(((uint64_t)hz << 32) / WM8960_SAMPLE_RATE);
}

uint32_t wm8960_frames(void) { return frames_sent; }

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  audio              Status and this help\n");
    printf("  audio tone [HZ]    Play a sine tone (default 1000 Hz, 20-20000)\n");
    printf("  audio song         Play the demo song: %s\n", song_title());
    printf("  audio off          Silence\n");
    printf("  audio vol N        Volume 0-100 (headphones and speakers); kept in the EEPROM\n");
    printf("  audio regs         Codec register values written (the codec is write-only)\n");
    printf("  audio loop on|off  Test: HAT microphones straight to the outputs (no I2S)\n");
    printf("\n");
    printf("  WM8960 at 0x%02X: 48 kHz, 16-bit stereo over I2S; the codec drives the clocks\n",
           WM8960_ADDR);
    printf("\n");
}

bool wm8960_handle(const char *line) {
    if (strncmp(line, "audio", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;

    if (!present) {
        printf(ANSI_RED "No WM8960 codec" ANSI_RESET " (expected at 0x%02X; check the I2C wiring and 5 V)\n",
               WM8960_ADDR);
        return true;
    }

    const char *args = line + 5;
    while (*args == ' ') args++;

    if (*args == '\0') {
        uint32_t f0 = frames_sent;
        sleep_ms(500);
        float rate = (frames_sent - f0) * 2.0f;
        printf("Audio: WM8960, volume %d%%, ", volume);
        if (player_active()) {
            printf("file player\n");
            player_print_status();
        } else if (song_playing()) {
            uint32_t e = song_elapsed_ms() / 1000, l = song_length_ms() / 1000;
            printf("playing %s, %lu:%02lu / %lu:%02lu\n", song_title(),
                   (unsigned long)(e / 60), (unsigned long)(e % 60),
                   (unsigned long)(l / 60), (unsigned long)(l % 60));
        } else if (tone_hz) {
            printf("tone %lu Hz\n", (unsigned long)tone_hz);
        } else {
            printf("silence\n");
        }
        printf("  Stream      : %.0f frames per second (measured; expect about %d)\n",
               rate, WM8960_SAMPLE_RATE);
        if (rate < WM8960_SAMPLE_RATE / 2) {
            printf("  " ANSI_YELLOW "The stream isn't running: no clocks from the HAT on GPIO%d/%d?"
                   ANSI_RESET "\n", WM8960_PIN_BCK, WM8960_PIN_LRCK);
        }
        print_usage();
    } else if (strncmp(args, "tone", 4) == 0 && (args[4] == '\0' || args[4] == ' ')) {
        int hz = (args[4] == ' ') ? atoi(args + 5) : 1000;
        if (hz < 20 || hz > 20000) {
            printf(ANSI_RED "Frequency must be 20-20000 Hz" ANSI_RESET "\n");
        } else {
            player_stop();
            song_stop();
            wm8960_tone((uint32_t)hz);
            printf("Playing %d Hz\n", hz);
        }
    } else if (strcmp(args, "song") == 0) {
        player_stop();
        wm8960_tone(0);
        song_play();
        uint32_t l = song_length_ms() / 1000;
        printf("Playing %s, %lu:%02lu ('audio off' stops)\n", song_title(),
               (unsigned long)(l / 60), (unsigned long)(l % 60));
    } else if (strcmp(args, "off") == 0) {
        player_stop();
        song_stop();
        wm8960_tone(0);
        printf("Audio off\n");
    } else if (strcmp(args, "loop on") == 0) {
        mic_loopback(true);
        printf("Mic loopback on: tap or speak near the HAT's mics ('audio loop off' stops)\n");
        printf("  Keep the volume low with speakers, or it will howl with feedback\n");
    } else if (strcmp(args, "loop off") == 0) {
        mic_loopback(false);
        printf("Microphone loopback off\n");
    } else if (strcmp(args, "regs") == 0) {
        static const uint8_t shown[] = {
            R_LOUT1_VOL, R_ROUT1_VOL, R_CLOCKING1, R_DAC_CTRL1, R_AUDIO_IF, R_CLOCKING2,
            R_LDAC_VOL, R_RDAC_VOL, R_POWER1, R_POWER2, R_LOUT_MIX, R_ROUT_MIX,
            R_LOUT2_VOL, R_ROUT2_VOL, R_POWER3, R_CLASSD1, R_PLL_N, R_PLL_K1, R_PLL_K2, R_PLL_K3,
            R_LINVOL, R_RINVOL, R_ADCL_PATH, R_ADCR_PATH, R_LBYPASS, R_RBYPASS,
        };
        printf("Codec register writes: %lu acknowledged, %lu failed\n",
               (unsigned long)writes_ok, (unsigned long)writes_failed);
        for (size_t i = 0; i < count_of(shown); i++) {
            printf("  R%-2u (0x%02X) = 0x%03X%s", shown[i], shown[i], reg_cache[shown[i]],
                   (i % 3 == 2) ? "\n" : "   ");
        }
        printf("\n");
    } else if (strncmp(args, "vol", 3) == 0 && args[3] == ' ') {
        wm8960_set_volume(atoi(args + 4));
        if (volume_save()) printf("Volume %d%% (saved: it will be the volume after a restart)\n", volume);
        else printf("Volume %d%% " ANSI_YELLOW "(not saved: the EEPROM didn't take it)" ANSI_RESET "\n", volume);
    } else {
        printf(ANSI_RED "Unknown audio command: %s" ANSI_RESET " (type 'audio')\n", args);
    }
    return true;
}
