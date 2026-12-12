/*  Changes in v0.13 (8 Dec 2026)
    - HDMI connector signals (hdmi.c/.h), through U78 (TPD12S016):
        - hot-plug detect on GPIO32: connect/disconnect messages
        - EDID over DDC (I2C1, GPIO38/39): maker, name, preferred mode, HDMI or DVI,
          audio, 640x480 support; read at start-up and on every connect
        - 'hdmi', 'hdmi edid [raw]', 'hdmi read', 'hdmi mode dvi|hdmi|auto' (start-up: auto)
    - True HDMI signaling in video.c (hdmi_island.c/.h): video preamble and guard band
      on every active line, and data islands with AVI (640x480p60, VIC 1, full-range RGB)
      and SPD ("shred OS") InfoFrames once per frame; switchable at run time
    - HDMI audio (hdmi_audio.c/.h): 48 kHz 16-bit stereo LPCM; a data island on every
      line, with 4-sample audio packets (800 samples per frame), clock regeneration
      ~1 kHz (N 6144, CTS 25200), Audio InfoFrame; table-driven packet encoder in
      hdmi_island.c
        - 'video test 3': the motion test with Ode to Joy as HDMI audio
    - SD card removal/insertion detection (sdcard.c/.h): GPIO2 card detect, 'sd' command shows the card's presence
    - FAT32/exFAT files on the SD card (FatFs R0.16; fs.c/.h, fs_diskio.c): mounted at
      start-up and on insertion; long names; times from the DS3231
        - ls/dir, cd, pwd, cat/type, write, append, mkdir, rm/del, mv/ren, cp/copy,
          df, fsbench
    - Audio file player (player.c/.h): 'play FILE', 'pause', 'stop', 'play' (status);
      plays in the background through the WM8960; 1.4 s buffer in PSRAM; any sample
      rate converted to 48 kHz
        - .wav: PCM 8/16/24/32-bit or 32-bit float, mono or stereo
        - .mp3: MPEG-1/2/2.5 layer 3, CBR or VBR, ID3 tags skipped (minimp3,
          public domain; mp3dec.c); decoder memory from the heap while playing
    - PNG viewer (image.c/.h): 'show FILE' on HDMI, 'show lcd FILE' on the LCD;
      PNGdec (Apache 2.0) decodes row by row, its memory in PSRAM; up to 8192 pixels
      wide; shrunk to fit by averaging, or enlarged by a whole number; dithered for
      RGB332 on HDMI; any key cancels or returns (not supported: interlaced,
      16 bits per channel)
    - Console prompt shows the SD card's current folder ("/docs> "; "> " with
      no card); messages that print by themselves erase the prompt line first
      and it comes back after, with anything already typed
    - Text editor (editor.c/.h): 'edit FILE', nano-style, on HDMI and Tera Term
      (window size asked for; screen restored on exit). 1 MB gap buffer in
      PSRAM; keeps CRLF line endings; safe save via a temporary file.
      ^S save, ^X exit, ^F find, ^G go to line, ^K/^U cut/paste lines, ^L redraw
    - Console raw mode for full-screen programs: single keys, direct output,
      background messages held back and shown afterward; background work keeps
      running (background_tasks() in main.c)
    - NES controllers (nespad.c/.h) on GPIO40-43: shared LATCH 40 and CLOCK 41,
      DATA 42 (pad 1) and 43 (pad 2); 'pad' and 'pad watch'
    - 'nes' starts the NES emulator, a separate firmware image in flash (nesboot.c/.h):
        - pico-infonesPlus built for the shred board (HW_CONFIG 19), at 0x10600000
          (8 MB partition; the top 2 MB of flash stay Doom's saves)
        - its menu lists the .nes files in \NES on the SD card; games run from PSRAM
        - HDMI or DVI picture, sound through the WM8960 (I2S slave) or HDMI
        - same early start-up hook as Doom, using the emulator's loader handshake
          (watchdog scratch[6]/[7]); Settings > Return to boot loader comes back
        - 'nes info' shows the flash layout and how many ROMs are in \NES
*/

/*  Changes in v0.12 (7 Dec 2026)
    - USB keyboard host (on GPIO10/11) on core 1: TinyUSB host + Pico-PIO-USB 0.7.3 (lib/Pico-PIO-USB)
        - USB signaling on PIO0 (TX) / PIO1 (RX); I2S moved to PIO2
        - tuh_task() runs in core 1's main loop; key reports (tuh_hid_report_received_cb)
          are turned into characters and queued to the local session
        - console_input_char() adds a key to the local session's queue (safe from either core)
        - console_poll() handles the queue, echoing and calling the line handler
    - HDMI text console (vterm.c/.h): 80x30 text with ANSI colors, blinking cursor, Spleen 8x16 font (vfont.c/.h)
    - Multi-session support: CONSOLE_SERIAL (Tera Term over USB serial) and CONSOLE_LOCAL (USB keyboard in, HDMI console out)
        - Each session has its own line editor and history
        - A command's output goes only to the session that typed it (stdio_filter_driver)
        - Anything printed outside a command (start-up, keyboard plugged in, ...) goes to both
        - Commands run one at a time; the other session's keys wait their turn
    - New 'cls' / 'clear' command: clears the screen of the console that typed it
    - Help split into topics: 'help' lists them (fits one HDMI screen),
      'help TOPIC' shows one section, 'help all' shows everything
    - HDMI console scrollback (1000 lines in PSRAM, 40 in SRAM without PSRAM):
      Shift+PgUp/PgDn, Shift+Up/Down, Shift+Home/End on the USB keyboard
    - W5500 Ethernet (w5500.c/.h driver, net.c/.h): SPI0 slot 7, reset GPIO27
        - MAC made from the board's unique ID (02:xx:xx:xx:xx:xx)
        - DHCP at start-up, in the background (net_task in the main loop); renews the lease
        - 'net' status, 'net dhcp', 'net ip ADDR[/BITS] ...' (static, not saved), 'net reset'
        - 'ping HOST [COUNT]' with DNS lookup; the W5500 answers pings by itself
        - 'net probe' checks the connection step by step; 'net probe cs [SLOT]' holds an
          SPI0 chip select low for 15 s so it can be measured
    - 'doom' starts Doom, a separate firmware image in flash (doomboot.c/.h):
        - Doom image at 0x10200000, WAD at 0x10300000 (shred-doom project, doom_shred.uf2)
        - the command sets a watchdog scratch marker and restarts; an early start-up
          hook jumps into Doom before shred OS sets anything up; quitting Doom
          restarts into shred OS. 'doom info' shows the flash layout.
*/

/*  Changes in v0.11 (6 Dec 2026)
    - Added PSRAM support (QSPI CS1 on GPIO47, 8 MB APS6404L on the board):
        - psramctl.c/.h: initialization, read/write, and memtest
        - psram window at 0x11000000 (cached) / 0x15000000 (uncached)
        - psram is available for general use (from v0.12, the HDMI console scrollback uses the first 240 KB)
    - SD multi-block reads: sdcard_read_sectors() uses READ_MULTIPLE_BLOCK (CMD18) + CMD12
    - New 'sdbench [MB]' command: read speed test, single-sector vs multi-block
    - Power rails reduced to 5V0 and 3V3 (no longer capturing VBUS and 1V1)
        - LCD status screen: rails card shows 5V0 and 3V3 on one row
    - Blank line printed after the start-up messages
    - Added 'selftest' command for a full system regression test (selftest.c/.h)
*/

/*  Changes in v0.10 (6 Jun 2024)
    - Changed from Pico 2 to shred RP2350B board
    - Added spibus.c/.h for shared SPI0 bus (LCD, SD card, W5500)
*/

/*  Changes in v0.06 (2 Dec 2026)
    - Added audio output through the WM8960 Audio HAT (wm8960.c/.h)
        - Codec configured over I2C at 0x1A (write-only; register values cached, each write retried)
        - WM8960 is the I2S clock master: 24 MHz crystal -> PLL -> 12.288 MHz SYSCLK, 48 kHz, 16-bit
        - I2S slave PIO program (i2s_slave.pio) on GPIO20 (BCK), GPIO21 (LRCK), GPIO26 (DIN)
        - DMA ping-pong (2 x 256 frames) on DMA_IRQ_1, below the video interrupt's priority
        - Sample-source hook (wm8960_set_source) for anything that generates audio
        - Commands: 'audio' (status, measured stream rate), 'audio tone [HZ]', 'audio song',
          'audio vol N', 'audio off', 'audio regs', 'audio loop on|off' (mic test), 'audio setup'
        - Boot report of codec register writes acknowledged / failed
        - Volume steps: 100% = 0 dB, about 1 dB per 2.5%
    - Added demo song synthesizer (song.c/.h): "Ode to Joy" (Beethoven, public domain)
        - 11 voices: sine, triangle, sawtooth, pulse and noise, with envelopes, vibrato and stereo panning
        - Verse 1: lead, bass and chord pad; verse 2: key change, arpeggio and drums; final chord with crash
    - Video motion test ('video test 2') now refreshes the LCD status screen once a second (video_set_tick)
    - ADS1115 now converts at 860 samples/s (about 1.2 ms per reading) so LCD refreshes fit in a video frame
    - SD card SPI raised to 21 MHz (SD_FAST_HZ; steps from the 126 MHz clk_peri)
    - Removed the 2-bit LED counter (GPIO26-27); onboard LED remains as the heartbeat
    - Removed the RP2350 ADC rail pin defines (GPIO26-28 now used by I2S and the buzzer);
      sysmon.h stops the build if RAILS_USE_ADS1115 is set to 0
    - gpioctl: GPIO20, 21 and 26 reserved for I2S
*/

/*  Changes in v0.05 (2 Dec 2026)
    - Added video output (DVI over HDMI connector) using the RP2350 HSTX on GPIO12-19 (video.c/.h)
        - 640x480 @ 60 Hz, RGB332 (256 colors)
        - Frame buffer: full 640x480 (300 KB), or 320x240 doubled (75 KB) via VIDEO_PIXEL_DOUBLE
        - DMA ping-pong with one transfer per scanline, top-priority IRQ; core 0 load a few percent
        - Drawing: clear, pixel, fill_rect, line, 5x7 text (scaled), wait_vsync
        - 'video' command: status with measured frame rate and DMA error check
        - 'video test 1' test pattern (color bars, 256-color palette, 1-pixel detail)
        - 'video test 2' motion test (bouncing boxes + spinning wireframe cube, fps / missed frames)
    - System clock overclocked to 252 MHz, core voltage 1.20 V (VIDEO_SYS_CLOCK_MHZ, video_clock_init())
        - clk_peri and clk_hstx at clk_sys / 2 = 126 MHz (exact 60 Hz video, same SPI speeds)
        - 252 MHz is a multiple of 12 MHz, ready for a future PIO-USB keyboard host
    - Pin changes to free GPIO12-19 for HSTX:
        - Buzzer moved from GPIO15 to GPIO28
        - LED counter reduced to 2 bits, moved from GPIO18-21 to GPIO26-27
 */

/*  Changes in v0.04 (30 Nov 2026)
    - Added ADS1115 support for voltage rail readings (VBUS, VSYS, 3V3, and 1V1)
    - Added SD card support (SPI1, shared with the LCD module): sdread, sdwrite, sdinit, and sd commands
*/

/*  Changes in v0.03 (29 Nov 2026)
    - Added I2C support for OLED, RTC, and EEPROM
    - Added 'i2cscan' command to list devices on the I2C bus
    - Added OLED splash screen at startup (if OLED is present)
    - Added RTC support (DS3231) and 'date' command to show/set the time
    - Added EEPROM support and 'eeread', 'eewrite' and 'eeprom' commands
    - Added 'temp' command to show MCU and ambient (RTC) temperatures
    - Added voltage rail reading via ADC GPIO (VBUS, VSYS, 3V3, and 1V1)
        -displayed in status command and on the LCD status screen
    - GPIO23 driven high (SMPS PWM mode) for lower ADC noise

*/

// ===========================================================================
//  shred OS (version: CURRENT_BUILD_VERSION in console.h) by rehsd
//  A small monitor/console OS for the Raspberry Pi RP235x (RP2350/RP2354)
// ===========================================================================
//
//  Target   : shred RP2350B board (schematic "RP2350B v0.03"): RP2350B (QFN-80,
//             48 GPIOs), 12 MHz crystal, W25Q128 16 MB flash, APS6404L 8 MB PSRAM
//             Board header: boards/shred_rp2350b.h (PICO_BOARD shred_rp2350b)
//  SDK      : Pico SDK 2.3.1, Arm Cortex-M33 cores, clk_sys 252 MHz at 1.20 V
//             (video_clock_init); clk_peri and clk_hstx 126 MHz
//  Console  : USB CDC serial (stdio_usb), using Tera Term (local echo off;
//             the firmware echoes). Up/down arrows recall the last 8 commands.
//
// ---------------------------------------------------------------------------
//  Core usage
// ---------------------------------------------------------------------------
//  Core 0 : Startup, console command handling, heartbeat LED,
//           LCD (live status refresh once a second, also during 'stress' and
//           the video demos), I2C devices (OLED, RTC, EEPROM, ADS1115, WM8960),
//           SD card, and core 0's share of the stress test. Only core 0
//           touches the LCD, the SPI buses, the ADC and the I2C bus.
//           Interrupts: video DMA (DMA_IRQ_0, highest priority) and audio
//           DMA (DMA_IRQ_1, default priority) also run on core 0, plus the
//           PSRAM row fetch (DMA_IRQ_2) when the frame buffer is in PSRAM.
//  Core 1 : Plays the music loop on the buzzer. Gives itself to the stress
//           test when one is requested, then returns to the music.
//
//  Cross-core signaling uses volatile flags only (no locks needed):
//    song_muted (main.c)       core 0 writes, core 1 reads
//    stress_* (performance.c)  request/stop/active handshake between cores
//
//  LCD ownership: lcd_status_live (main.c) is true while the main loop owns
//  the screen. Commands that draw on the LCD clear it, then call
//  lcd_status_resume() when done.
//
// ---------------------------------------------------------------------------
//  Modules
// ---------------------------------------------------------------------------
//  main.c         Startup sequence, core 1 loop, console command dispatch,
//                 heartbeat LED, LCD live-status ownership, 'temp' (MCU + RTC).
//                 Ties the modules together (policy lives here).
//  console.c/.h   Line-based command console over USB serial. The USB RX
//                 callback (interrupt context) queues characters; console_poll()
//                 assembles lines with echo, backspace and command history
//                 (up/down arrows). Also: banner, help, ANSI color macros,
//                 CURRENT_BUILD_VERSION, console_key_pressed().
//  sysmon.c/.h    System status and hardware info: temperature, voltage rails
//                 (optional ADS1115 module; 5V0 and 3V3 shown, VBUS and 1V1
//                 read but not shown), uptime, chip ID/revision/package,
//                 RAM/heap/flash usage, XIP cache hit rate, last reset reason
//                 (POWMAN CHIP_RESET + watchdog, incl. "reboot command"), and
//                 the clock report (configured vs. measured, PLL settings).
//                 Temperature readings are averaged over 16 samples.
//  audio.c/.h     PWM buzzer driver and song player. Plays one pass of the
//                 song, checking a caller-supplied should_stop() before each
//                 note; knows nothing about mute, cores, or stress tests.
//  performance.c/.h  Dual-core stress test: deterministic integer/float/RAM
//                 workload with result verification, live progress bar,
//                 temperature/rail tracking, PASS/FAIL summary, and a
//                 once-per-second tick callback (used to refresh the LCD).
//  spibus.c/.h    Shared SPI0 bus (SCK 6, MOSI 7, MISO 4). Chip selects come
//                 from a 74HC138: slot number on GPIO44-46 (A0-A2), enable on
//                 GPIO5. spibus_select() sets the device's speed and slot.
//  lcd.c/.h       ILI9341 2.8" 240x320 SPI TFT driver (SPI0 slot 0, 31.5 MHz,
//                 DC on GPIO33, write-only, portrait rotated 180): rectangles,
//                 pixels, 5x7 text, test pattern, starfield and matrix demos,
//                 and the graphical status screen (temperature, 5V0/3V3 rails,
//                 uptime, build). Backlight and reset are tied high on the board.
//  sdcard.c/.h    SD card in SPI mode on its own SPI1 (21 MHz), card detect
//                 on GPIO2, initialized at startup. Single-sector and
//                 multi-block reads (sdcard_read_sectors: CMD18 + CMD12, about
//                 2.1 MB/s vs 1.2 MB/s), single-sector writes.
//                 Commands: 'sdread', 'sdwrite', 'sdbench', 'sdinit', 'sd'.
//  i2cbus.c/.h    Shared I2C bus (I2C0, 400 kHz): write, read, write-then-read
//                 (repeated start), probe, and 'i2cscan'. All transfers have
//                 timeouts, so a stuck bus can't hang the system.
//  oled.c/.h      SSD1306/SSD1315 128x64 I2C OLED driver: 1 KB frame buffer,
//                 pixels, rectangles, 5x7 text, bitmaps, contrast/invert/flip,
//                 and the startup splash (logo + name/version). Does nothing
//                 if no display is found.
//  gfx_assets.c/.h  1-bit bitmaps for the displays (rehsd logo, 64x64, in
//                 disc and ring styles). New images get their own section.
//  rtc.c/.h       DS3231 real-time clock: get/set date and time (24-hour,
//                 weekday computed), power-lost flag, built-in temperature
//                 sensor. Commands: 'date', 'date set'.
//  eeprom.c/.h    AT24C32 4 KB EEPROM: read/write any range (split at 32-byte
//                 pages, acknowledge polling). Commands: 'eeread', 'eewrite'
//                 (verified), 'eeprom'.
//  ads1115.c/.h   ADS1115 16-bit ADC (optional QWIIC module) for the rails.
//  video.c/.h     DVI over the HDMI connector using HSTX on GPIO12-19:
//                 640x480 @ 60 Hz, RGB332, one DMA transfer per scanline.
//                 Frame buffer in SRAM by default; VIDEO_FB_IN_PSRAM moves it to
//                 PSRAM, used only if a timed row fetch fits the line budget.
//                 Commands: 'video', 'video test 1|2'.
//  wm8960.c/.h    WM8960 audio codec on the board's 2x10 header: I2C control
//                 (0x1A, cached registers, retried writes), I2S from a PIO
//                 state machine + DMA at 48 kHz, tone generator, volume.
//                 Commands: 'audio ...' (see 'audio').
//  song.c/.h      Demo song synthesizer for the codec ("Ode to Joy").
//  i2s_slave.pio  PIO program: I2S transmit with the codec as clock master.
//  gpioctl.c/.h   Interactive GPIO control ('gpio' command) and the board pin
//                 map (GPIO0-47). Reserved system pins can be read but never
//                 changed; pins in use by a peripheral are refused.
//  psramctl.c/.h  APS6404L 8 MB PSRAM on QSPI CS1 (GPIO47): timing re-tuned for
//                 the 252 MHz clk_sys right after the clock change (126 MHz,
//                 clk_sys / 2), size/clock queries, 'psram' status command.
//  memctl.c/.h    Memory/register tools: peek, poke, dump, setbits, clrbits,
//                 memtest, mem. Only listed regions are accessible, 32-bit
//                 aligned; critical blocks are read-only; OTP, USB and
//                 CoreSight are not accessible. memtest uses a heap buffer
//                 for SRAM; PSRAM (psram / psram_nc) is usable once it has
//                 been set up.
//  selftest.c/.h  Full system regression test: power rails, I2C devices (RTC,
//  w5500.c/.h     W5500 Ethernet driver (SPI0 slot 7, 20 MHz, reset GPIO27):
//                 registers, PHY link, UDP and IP-raw sockets.
//  hdmi.c/.h      HDMI hot-plug (GPIO32) and EDID over DDC (I2C1, GPIO38/39);
//                 picks DVI or HDMI signaling. 'hdmi' command.
//  hdmi_island.c/.h  HDMI data island encoding (TERC4, BCH) and InfoFrames.
//  doomboot.c/.h  'doom' command: restarts into the Doom image at 0x10200000
//                 (built separately) through an early start-up hook.
//  nesboot.c/.h   'nes' command: restarts into the NES emulator image at
//                 0x10600000 (pico-infonesPlus, built separately); same hook
//                 approach, with the emulator's own loader handshake.
//  net.c/.h       Networking on the W5500: MAC from the board ID, DHCP in the
//                 background (net_task), static address, DNS lookup, ping.
//                 'net' and 'ping' commands.
//
// ---------------------------------------------------------------------------
//  Console commands
// ---------------------------------------------------------------------------
//  See print_help() in console.c ('help' on the console)
//
// ---------------------------------------------------------------------------
//  Pin usage (shred RP2350B board). Defines in gpioctl.h; reserved list in gpioctl.c.
// ---------------------------------------------------------------------------
//  GPIO0 / 1      UART0 TX / RX (header H9; not used yet)
//  GPIO2          SD card detect
//  GPIO3          USB host power fault (input)
//  GPIO4          SPI0 MISO (shared bus)
//  GPIO5          74HC138 enable for the SPI0 chip selects
//  GPIO6 / 7      SPI0 SCK / MOSI (shared bus)
//  GPIO8 / 9      I2C0 SDA / SCL (QWIIC: OLED, RTC, EEPROM, ADS1115; WM8960 control)
//  GPIO10 / 11    USB host D+ / D- (future PIO-USB)
//  GPIO12-19      DVI/HDMI (HSTX): D0 12/13, CLK 14/15, D2 16/17, D1 18/19
//  GPIO20         Buzzer (PWM)
//  GPIO21         WM8960 MCLK (not driven; the codec has its own crystal)
//  GPIO22 / 23    I2S BCK / LRCK from the WM8960
//  GPIO24 / 25    I2S data to the codec's DAC / from its ADC (mics, not used yet)
//  GPIO26 / 27    W5500 INT (not used: polled) / RESET
//  GPIO28-31      SD card SPI1: MISO, CS, SCK, MOSI
//  GPIO32         HDMI hot-plug detect (through U78 TPD12S016)
//  GPIO33         LCD DC (also debug LED3)
//  GPIO34 / 35    Debug LEDs 2 / 5 (free)
//  GPIO36         Heartbeat (debug LED4)
//  GPIO37         Expansion header (free)
//  GPIO38 / 39    HDMI DDC SDA / SCL (I2C1: the monitor's EDID)
//  GPIO40-43      NES controllers on header H2: LATCH 40, CLOCK 41, DATA 42 / 43
//  GPIO44-46      74HC138 address A0-A2 (SPI0 slot 0-7: 0 = LCD, 7 = W5500)
//  GPIO47         PSRAM chip select (QSPI CS1)
//  ADC input 8    Internal temperature sensor (ADC_TEMPERATURE_CHANNEL_NUM)
//
// ---------------------------------------------------------------------------
//  I2C devices (I2C0, 7-bit addresses)
// ---------------------------------------------------------------------------
//  0x1A           WM8960 audio codec (write-only)
//  0x3C           SSD1306/SSD1315 OLED, 128x64 (printed as 0x78 on the module)
//  0x48           ADS1115 ADC, rail readings (optional)
//  0x57           AT24C32 EEPROM, 4 KB (on the DS3231 module; A0-A2 select 0x50-0x57)
//  0x68           DS3231 RTC (module's temperature reads high; see RTC_TEMP_OFFSET_C)
//
// ---------------------------------------------------------------------------
//  Other hardware resources used
// ---------------------------------------------------------------------------
//  Watchdog scratch[1]  Marker set by 'reboot' so the next boot can report it
//                       (scratch[4]-[7] are reserved by the SDK)
//  XIP cache counters   Cleared on each 'status' read (per-report hit rate)
//  Heap                 memtest borrows up to 400 KB temporarily, then frees it;
//                       the video frame buffer is static in SRAM (300 KB, or 75 KB
//                       with VIDEO_PIXEL_DOUBLE) unless VIDEO_FB_IN_PSRAM is set
//  DMA                  4 channels: 2 for video (DMA_IRQ_0), 2 for audio (DMA_IRQ_1);
//                       a 5th for the PSRAM row fetch (DMA_IRQ_2) with the frame
//                       buffer in PSRAM
//  SPI                  SPI0: shared bus (slot 0 = LCD, slot 7 = W5500, future);
//                       SPI1: SD card only
//  PIO                  1 state machine for I2S (first free PIO block)
//  HSTX                 DVI output
//  PWM                  Buzzer (GPIO20)
//  PSRAM window         0x11000000 (cached) / 0x15000000 (uncached), QSPI CS1
//                       on GPIO47; set up at startup (psramctl_init), 126 MHz.
//                       Not used by the system unless VIDEO_FB_IN_PSRAM is set
//
// ===========================================================================


// Standard C
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Pico SDK
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/watchdog.h"
#include "hardware/clocks.h"

// shred OS modules
#include "console.h"
#include "sysmon.h"
#include "audio.h"
#include "performance.h"
#include "lcd.h"
#include "gpioctl.h"
#include "memctl.h"
#include "i2cbus.h"
#include "oled.h"
#include "rtc.h"
#include "eeprom.h"
#include "ads1115.h"
#include "sdcard.h"
#include "fs.h"
#include "player.h"
#include "image.h"
#include "editor.h"
#include "video.h"
#include "faultlog.h"
#include "wm8960.h"
#include "psramctl.h"
#include "selftest.h"
#include "nespad.h"
#include "usbkbd.h"
#include "net.h"
#include "doomboot.h"
#include "nesboot.h"
#include "hdmi.h"
#include "vterm.h"

#define LED_DELAY_MS 100
// #define LED_COUNT_MAX   (1u << PIN_LED_COUNTER_COUNT)                     // 4 for a 2-bit counter
// #define LED_PINS_MASK   ((LED_COUNT_MAX - 1u) << PIN_LED_COUNTER_BASE)    // GPIO26, 27

// Shared between cores: written by core 0 (console), read by core 1 (song)
static volatile bool song_muted = true;

// True while the LCD shows the live status screen (refreshed by the main loop).
// Commands that draw on the LCD set this false; lcd_status_resume() turns it back on.
static bool lcd_status_live = true;

void pico_led_init(void) {
    //onboard LED
    gpio_init(PIN_HEARTBEAT_LED);
    gpio_set_dir(PIN_HEARTBEAT_LED, GPIO_OUT);

    // LED binary counter on GPIO26-27
    // gpio_init_mask(LED_PINS_MASK);
    // gpio_set_dir_out_masked(LED_PINS_MASK);
}


// The song stops early if muted or if a stress test wants core 1
static bool core1_should_stop(void) {
    usbkbd_task();                      // called about every ms: keeps the USB keyboard serviced
    return song_muted || stress_requested();
}

static void core1_entry(void) {
    multicore_lockout_victim_init();    // lets core 0 pause core 1 (selftest core 1 check, flash writes)
    usbkbd_host_init();                 // USB host (keyboard on GPIO10/11) runs on core 1
    while (true) {
        stress_core1_service();         // runs core 1's share of a stress test, if requested

        if (!core1_should_stop()) {
            printf("Playing Mario song on pin %u\n", BUZZER_PIN);
            play_mario_song(BUZZER_PIN, core1_should_stop);
        }

        // 5 s pause between loops, in 1 ms steps so a stress request isn't
        // delayed and the USB keyboard keeps working
        for (int i = 0; i < 5000 && !stress_requested(); i++) {
            usbkbd_task();
            sleep_ms(1);
        }
    }
}

// Read current system values and draw them on the LCD status screen.
// full = true redraws the whole screen; false updates only the values.
static void display_status_on_lcd(bool full) {
    sysinfo_rails_t rails;
    sysinfo_read_rails(&rails);

    lcd_status_t s;
    s.temp_c     = sysinfo_read_temp_c();
    s.vbus       = rails.vbus;
    s.vsys       = rails.vsys;
    s.v3v3       = rails.v3v3;
    s.v1v1       = rails.v1v1;
    s.uptime_s   = (uint32_t)(time_us_64() / 1000000ULL);
    s.build_date = __DATE__;
    s.build_time = __TIME__;
    s.clk_sys_hz = clock_get_hz(clk_sys);
    lcd_draw_status(&s, full);
}

// Switch the LCD back to the live status screen
static void lcd_status_resume(void) {
    lcd_status_live = true;
    display_status_on_lcd(true);                    // full redraw
}

// Called once a second during a stress test
static void stress_tick(void) {
    if (lcd_status_live) {
        display_status_on_lcd(false);
    }
}

static void handle_console_line(const char *line) {

    // ***** help ******************
        if (strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
            print_help(NULL);
        } else if (strncmp(line, "help ", 5) == 0 || strncmp(line, "? ", 2) == 0) {
            print_help(strchr(line, ' ') + 1);      // help TOPIC

    // ***** ver **************
        } else if (strcmp(line, "cls") == 0 || strcmp(line, "clear") == 0) {
            printf("\x1b[2J\x1b[H");          // clears this session's screen (Tera Term or HDMI)

    // ***** ver **************
        } else if (strcmp(line, "ver") == 0 || strcmp(line, "version") == 0) {
            printf("shred OS " CURRENT_BUILD_VERSION "\n");
            printf("  Built  : %s %s\n", __DATE__, __TIME__);
            printf("  SDK    : %s\n", PICO_SDK_VERSION_STRING);
            printf("  Board  : %s\n", PICO_BOARD);  // PICO_BOARD is defined in CMakeLists.txt

    // ***** mute/unmute *************
        } else if (strcmp(line, "mute") == 0) {
            song_muted = true;  printf("Music muted\n");
        } else if (strcmp(line, "unmute") == 0) {
            song_muted = false; printf("Music unmuted\n");

    // ***** status **************
        } else if (strncmp(line, "status", 6) == 0 && (line[6] == '\0' || line[6] == ' ')) {
            int target = (line[6] == ' ') ? atoi(line + 7) : 0;
            if (target == 1) {
                lcd_status_resume();                    // main loop keeps it updated
                printf("Live status on LCD\n");
            } else {
                print_status();                         // 0 or anything else: terminal
            }

    // ***** clocks **************
        } else if (strcmp(line, "clocks") == 0) {
            print_clocks();            

    // ***** lcdtest **************
        } else if (strncmp(line, "lcdtest", 7) == 0 && (line[7] == '\0' || line[7] == ' ')) {
            int test = (line[7] == ' ') ? atoi(line + 8) : 1;
            lcd_status_live = false;                    // this command owns the LCD now
            switch (test) {
                case 1:
                    lcd_test_pattern();
                    printf("LCD test pattern drawn, press any key to return\n");
                    while (!console_key_pressed()) {
                        sleep_ms(50);
                    }
                    lcd_status_resume();
                    break;                             // pattern stays on screen
                case 2:
                    printf("Starfield running, press any key to stop\n");
                    lcd_demo_starfield(console_key_pressed);
                    lcd_status_resume();                // back to the status screen
                    break;
                case 3:
                    printf("Matrix rain running, press any key to stop\n");
                    lcd_demo_matrix(console_key_pressed);
                    lcd_status_resume();
                    break;
                default:
                    printf(ANSI_RED "Unknown LCD test: %d" ANSI_RESET " (use 1-3)\n", test);
                    lcd_status_resume();
                    break;
            }
    // ***** i2cscan **************
        } else if (strcmp(line, "i2cscan") == 0) {
            i2cbus_scan();            
    // ***** stress **************
        } else if (strncmp(line, "stress", 6) == 0 && (line[6] == '\0' || line[6] == ' ')) {
            stress_run(line[6] == ' ' ? atoi(line + 7) : 30, stress_tick);

    // ***** selftest **************
        } else if (nespad_handle(line)) {
            // pad, pad watch
        } else if (selftest_handle(line)) {
            lcd_status_resume();        // the full test flashes the LCD; redraw the status screen
                        
    // ***** reboot **************
        } else if (strcmp(line, "reboot") == 0) {
            printf("Rebooting...\n");
            sleep_ms(100);              // let the message get out over USB first
            watchdog_hw->scratch[1] = REBOOT_CMD_MAGIC;   // NEW
            watchdog_reboot(0, 0, 0);   // reset immediately
            while (true) tight_loop_contents();   // wait for the reset to happen

    // ***** gpio **************
        } else if (strncmp(line, "gpio", 4) == 0 && (line[4] == '\0' || line[4] == ' ')) {
            gpioctl_command(line[4] == ' ' ? line + 5 : "");

    // ***** temp(erature) **************
        } else if (strcmp(line, "temp") == 0) {
            float mcu = sysinfo_read_temp_c();
            printf("MCU (RP2350) : %5.1f C (%5.1f F)\n", mcu, mcu * 9.0f / 5.0f + 32.0f);

            float ambient;
            if (rtc_temperature(&ambient)) {
                printf("Ambient (RTC): %5.1f C (%5.1f F)\n", ambient, ambient * 9.0f / 5.0f + 32.0f);
            } else {
                printf("Ambient (RTC): not available\n");
            }

    // ***** SD card **************
        } else if (sdcard_handle(line)) {
            // sdread, sdwrite, sdinit, sd
        } else if (strcmp(line, "show") == 0 || strncmp(line, "show ", 5) == 0) {
            // show FILE (HDMI) or show lcd FILE: a PNG picture until a key is pressed
            const char *a = line + 4;
            while (*a == ' ') a++;
            int tgt = IMAGE_HDMI;
            if (strncmp(a, "lcd ", 4) == 0) { tgt = IMAGE_LCD; a += 4; while (*a == ' ') a++; }
            char fn[256];
            size_t n = 0;
            if (*a == '"') a++;
            while (*a && *a != '"' && n < sizeof fn - 1) fn[n++] = *a++;
            while (n && fn[n - 1] == ' ') n--;
            fn[n] = '\0';
            if (!fn[0]) {
                printf("Usage: show FILE.png  (HDMI)   or   show lcd FILE.png\n");
            } else if (tgt == IMAGE_LCD) {
                lcd_status_live = false;                // this command owns the LCD now
                image_show(fn, IMAGE_LCD);
                lcd_status_resume();
            } else {
                image_show(fn, IMAGE_HDMI);
            }

        } else if (editor_handle(line)) {
            // edit FILE
        } else if (player_handle(line)) {
            // play, stop, pause
        } else if (fs_handle(line)) {
            // ls/dir, cd, pwd, cat/type, write, append, mkdir, rm/del, mv/ren, cp/copy, df, fsbench

    // ***** USB host (keyboard) **************
        } else if (usbkbd_handle(line)) {
            // usb (USB host / keyboard status)

    // ***** HDMI (hot-plug, EDID, signal type) **************
        } else if (hdmi_handle(line)) {
            // hdmi, hdmi edid [raw], hdmi read, hdmi mode ...

    // ***** Doom (separate image in flash) **************
        } else if (doomboot_handle(line)) {
            // doom, doom info

    // ***** NES emulator (separate image in flash) **************
        } else if (nesboot_handle(line)) {
            // nes, nes info

    // ***** Network (W5500) **************
        } else if (net_handle(line)) {
            // net, net dhcp, net ip, net reset, ping

    // ***** PSRAM **************            
        } else if (psramctl_handle(line)) {
            // psram, psram_nc, psram_test

    // ***** video (DVI/HDMI) **************
        } else if (video_handle(line)) {
            // video, video test, video clear

    // ***** audio (WM8960) **************
        } else if (wm8960_handle(line)) {
            // audio, audio tone, audio vol, audio off            

    // ***** memory / registers (peek, poke, dump, setbits, clrbits, mem) ******
        } else if (memctl_handle(line)) {
            // handled inside memctl

    // ***** RTC / EEPROM **************
        } else if (rtc_handle(line)) {
            // date, date set
        } else if (eeprom_handle(line)) {
            // eeread, eewrite, eeprom
                        
    // ***** unknown command ********
        } else if (line[0] != '\0') {
            //printf("Unknown command: %s (type 'help')\n", line);
            printf(ANSI_RED "Unknown command: %s" ANSI_RESET " (type 'help')\n", line);
        }
}



// Wait 'ms' while keeping both consoles responsive (keys echo within ~5 ms)
// and the HDMI cursor blinking
// Background work: also run while a full-screen command (the editor) waits for keys
static void background_tasks(void) {
    vterm_task();
    net_task();         // link watch and DHCP
    hdmi_task();        // hot-plug watch, EDID on connect
    video_task();       // restarts the video output if it has lost step
    sdcard_task();      // SD card insert/removal
    fs_task();          // mount the file system after a card is inserted
    player_task();      // keep the audio file player's buffer full
}

static void idle_ms(uint32_t ms) {
    absolute_time_t end = make_timeout_time_ms(ms);
    while (!time_reached(end)) {
        console_poll();
        background_tasks();
        sleep_ms(5);
    }
}

int main() {
    video_clock_init();     // 126 MHz system clock for exact 60 Hz video (must be first)
    psramctl_init();        // must come right after the clock change, before core 1 starts    
    usbkbd_device_init();   // start TinyUSB's device side (the console); must be before stdio_init_all()
    stdio_init_all();

    vterm_init();          // HDMI text console, paused behind the boot screen: collects the start-up text
    hdmi_init();            // hot-plug + EDID: decides DVI or HDMI signaling ('hdmi mode')
    video_init();           // DVI/HDMI (HSTX): start early so the monitor can lock on
    video_boot_screen();    // splash while starting up

    sleep_ms(2000); // Optional: gives Windows time to enumerate USB before picotool -f. 
                    // Also, gives Tera Term time to open the console before the banner and status are printed.

    console_init(handle_console_line);
    console_set_output(CONSOLE_LOCAL, vterm_stdio_driver());   // keyboard commands answer on HDMI
    print_banner();
    hdmi_report();          // the HDMI and video start-up lines, kept until after the banner
    video_report();
    faultlog_report();      // a crash or hang noted before the last restart, if any


    capture_reset_reason();
    // if (reset_was_reboot_command() || reset_was_run_pin()) {
    //     sleep_ms(1000);     // give Tera Term time to reconnect before the banner prints
    // }

    reserve_gpio_pins();  // mark the system pins as reserved so they can be read but not changed (gpioctl.c)

    sysinfo_init();
    pico_led_init();
    audio_init();
    nespad_init();          // NES controllers on GPIO40-43
    lcd_init();
    
    i2cbus_init();
    if (oled_init()) {
        oled_splash("shred OS", CURRENT_BUILD_VERSION);
    }
    
    rtc_init();
    eeprom_init();
    ads1115_init();
    sdcard_init();
    fs_init();              // mount the card's FAT32/exFAT file system
    wm8960_init();                  // audio codec (WM8960 HAT), I2S on GPIO20/21/26    
    net_init();                     // W5500 Ethernet: reset, MAC, DHCP in the background
    video_set_tick(stress_tick);    // keep the LCD status screen updating during video demos
    
    multicore_launch_core1(core1_entry);
    
    display_status_on_lcd(true);                    // draw the status screen at startup
    absolute_time_t next_lcd_update = make_timeout_time_ms(1000);

    vterm_resume();         // replace the boot screen with the HDMI console
    console_set_prompt_source(fs_prompt_path);      // the prompt shows the SD card's current folder
    console_set_idle_hook(background_tasks);        // music etc. keep going during the editor
    console_prompt_all();

    while (true) {
        console_poll();     // handle any incoming console commands
         
        if (lcd_status_live && time_reached(next_lcd_update)) {
            display_status_on_lcd(false);           // refresh values once a second
            next_lcd_update = make_timeout_time_ms(1000);
        }

        gpio_put(PIN_HEARTBEAT_LED, true);   // blink the onboard LED
        idle_ms(LED_DELAY_MS);

        gpio_put(PIN_HEARTBEAT_LED, false);
        idle_ms(LED_DELAY_MS);
    }
}
