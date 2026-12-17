#ifndef WM8960_H
#define WM8960_H

// Waveshare WM8960 Audio HAT: WM8960 codec with a 24 MHz crystal, headphone
// jack and 1 W stereo speaker outputs.
//   Control: I2C at 0x1A on the shared bus (write-only; registers are cached)
//   Audio:   I2S, codec is the clock master (BCK/LRCK from the HAT), the
//            RP2350 sends 16-bit stereo at 48 kHz with a PIO state machine + DMA
// Console: 'audio' (status/help), 'audio tone [HZ]', 'audio song', 'audio vol N', 'audio off'.

#include <stdint.h>
#include <stdbool.h>

// Where the volume is kept in the EEPROM (4 bytes, just below the web
// server's password record at 0x0F40), so it survives a restart.
#define WM8960_EEPROM_ADDR  0x0F3C

#define WM8960_ADDR         0x1A

// ---- Pins (keep in sync with gpioctl.h) ----
#define WM8960_PIN_BCK      22      // I2S bit clock, from the HAT
#define WM8960_PIN_LRCK     23      // I2S word clock, from the HAT (must be BCK + 1)
#define WM8960_PIN_DIN      24      // I2S data to the HAT's DAC
#define WM8960_PIN_ADC      25      // I2S data from the HAT's ADC

#define WM8960_SAMPLE_RATE  48000

// Configure the codec over I2C and start the I2S stream (silence).
// Call after i2cbus_init(). Returns false if the codec doesn't answer.
bool wm8960_init(void);
bool wm8960_present(void);

// Output volume for headphones and speakers, 0 (mute) to 100
void wm8960_set_volume(int percent);
int  wm8960_get_volume(void);
bool wm8960_save_volume(void);           // keep the current volume in the EEPROM (for start-up)

// Play a sine tone of the given frequency; 0 = silence
void wm8960_tone(uint32_t hz);

// Sample source: fills 'count' stereo frames, each (left << 16) | right as
// 16-bit signed values. Called from the DMA interrupt, about every 5 ms.
// NULL = the built-in tone generator (or silence).
typedef void (*wm8960_source_fn)(uint32_t *frames, unsigned count);
void wm8960_set_source(wm8960_source_fn fn);
wm8960_source_fn wm8960_get_source(void);
void wm8960_silence(void);      // stop any song or tone and zero the output buffers

// Stereo frames sent since start (for checking the stream is running)
uint32_t wm8960_frames(void);

// If 'line' is an audio command, handle it and return true
bool wm8960_handle(const char *line);

#endif // WM8960_H
