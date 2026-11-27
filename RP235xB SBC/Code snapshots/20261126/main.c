// ===========================================================================
//  shred OS v0.01 by rehsd
//  A small monitor/console OS for the Raspberry Pi RP235x (RP2350/RP2354)
// ===========================================================================
//
//  Target   : Raspberry Pi Pico 2 (RP2350A) today; custom RP2350B/RP2354B SBC next
//  SDK      : Pico SDK 2.3.1, Arm Cortex-M33 cores, default 150 MHz clk_sys
//  Console  : USB CDC serial (stdio_usb), using with Tera Term
//
// ---------------------------------------------------------------------------
//  Core usage
// ---------------------------------------------------------------------------
//  Core 0 : Startup, console command handling, LED counter / heartbeat, and
//           core 0's share of the stress test.
//  Core 1 : Plays the music loop on the buzzer. Gives itself to the stress
//           test when one is requested, then returns to the music.
//
//  Cross-core signaling uses volatile flags only (no locks needed):
//    song_muted (main.c)       core 0 writes, core 1 reads
//    stress_* (performance.c)  request/stop/active handshake between cores
//
// ---------------------------------------------------------------------------
//  Modules
// ---------------------------------------------------------------------------
//  main.c         Startup sequence, core 1 loop, console command dispatch,
//                 LED counter. Ties the modules together (policy lives here).
//  console.c/.h   Line-based command console over USB serial. The USB RX
//                 callback (interrupt context) queues characters; console_poll()
//                 assembles lines with echo/backspace and calls the handler.
//                 Also: banner, help text, ANSI color macros.
//  sysmon.c/.h    System status and hardware info: temperature, VSYS, USB
//                 power, clocks, uptime, chip ID/revision/package, RAM/heap/
//                 flash usage, XIP cache hit rate, and last reset reason
//                 (POWMAN CHIP_RESET + watchdog, incl. "reboot command").
//  audio.c/.h     PWM buzzer driver and song player. Plays one pass of the
//                 song, checking a caller-supplied should_stop() before each
//                 note; knows nothing about mute, cores, or stress tests.
//  performance.c/.h  Dual-core stress test: deterministic integer/float/RAM
//                 workload with result verification, live progress bar,
//                 temperature/VSYS tracking, and PASS/FAIL summary.
//
// ---------------------------------------------------------------------------
//  Console commands
// ---------------------------------------------------------------------------
//  help, ?        Show the command list
//  mute           Silence the music (stops at the next note)
//  unmute         Start the music (restarts from the beginning)
//  status         Show the system status report
//  stress [N]     Stress both cores for N seconds (1-600, default 30)
//  reboot         Restart via the watchdog (reported as "reboot command")
//
// ---------------------------------------------------------------------------
//  Pin usage (Pico 2)
// ---------------------------------------------------------------------------
//  GPIO15         Buzzer (PWM, drives transistor to speaker)
//  GPIO18-21      4-bit LED binary counter
//  GPIO25         Onboard LED (PICO_DEFAULT_LED_PIN), blink
//  GPIO24         VBUS sense input (board-internal, high when USB powered)
//  GPIO29 / ADC3  VSYS / 3 via board divider (board-internal)
//  ADC input 4    Internal temperature sensor (ADC_TEMPERATURE_CHANNEL_NUM)
//
// ---------------------------------------------------------------------------
//  Other hardware resources used
// ---------------------------------------------------------------------------
//  Watchdog scratch[1]  Marker set by 'reboot' so the next boot can report it
//                       (scratch[4]-[7] are reserved by the SDK)
//  XIP cache counters   Cleared on each 'status' read (per-report hit rate)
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

// shred OS modules
#include "console.h"
#include "sysmon.h"
#include "audio.h"
#include "performance.h"

#define LED_DELAY_MS 100
#define LED_PINS_MASK (0xFu << 18)      // GPIOs 18, 19, 20, 21

// Shared between cores: written by core 0 (console), read by core 1 (song)
static volatile bool song_muted = true;

void pico_led_init(void) {
    //onboard LED
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);

    //Add'l four GPIOs for a 4-bit binary counter (18, 19, 20, 21)
    gpio_init_mask(LED_PINS_MASK);
    gpio_set_dir_out_masked(LED_PINS_MASK);
}


// The song stops early if muted or if a stress test wants core 1
static bool core1_should_stop(void) {
    return song_muted || stress_requested();
}

static void core1_entry(void) {
    while (true) {
        stress_core1_service();         // runs core 1's share of a stress test, if requested

        if (!core1_should_stop()) {
            printf("Playing Mario song on pin %u\n", BUZZER_PIN);
            play_mario_song(BUZZER_PIN, core1_should_stop);
        }

        // 5 s pause between loops, in steps so a stress request isn't delayed
        for (int i = 0; i < 50 && !stress_requested(); i++) {
            sleep_ms(100);
        }
    }
}

static void handle_console_line(const char *line) {
    if (strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
        print_help();
    } else if (strcmp(line, "mute") == 0) {
        song_muted = true;  printf("Music muted\n");
    } else if (strcmp(line, "unmute") == 0) {
        song_muted = false; printf("Music unmuted\n");
    } else if (strcmp(line, "status") == 0) {
        print_status();
    } else if (strncmp(line, "stress", 6) == 0 && (line[6] == '\0' || line[6] == ' ')) {
        stress_run(line[6] == ' ' ? atoi(line + 7) : 30);
    } else if (strcmp(line, "reboot") == 0) {
        printf("Rebooting...\n");
        sleep_ms(100);              // let the message get out over USB first
        watchdog_hw->scratch[1] = REBOOT_CMD_MAGIC;   // NEW
        watchdog_reboot(0, 0, 0);   // reset immediately
        while (true) tight_loop_contents();   // wait for the reset to happen
    } else if (line[0] != '\0') {
        //printf("Unknown command: %s (type 'help')\n", line);
        printf(ANSI_RED "Unknown command: %s" ANSI_RESET " (type 'help')\n", line);
    }
}

int main() {
    stdio_init_all();
    sleep_ms(1500); // Optional: gives Windows time to enumerate USB before picotool -f

    capture_reset_reason();

    console_init(handle_console_line);
    sysinfo_init();
    pico_led_init();
    audio_init();
    multicore_launch_core1(core1_entry);

    print_banner();
    
    uint8_t count = 0;

    while (true) {
        console_poll();     // handle any incoming console commands

        gpio_put(PICO_DEFAULT_LED_PIN, true);   // blink the onboard LED

        gpio_put_masked(LED_PINS_MASK, ((uint32_t)count & 0xFu) << 18);
        sleep_ms(LED_DELAY_MS);

        count = (count + 1) & 0x0F; // Counts 0..15 and wraps back to 0
        gpio_put(PICO_DEFAULT_LED_PIN, false);
        sleep_ms(LED_DELAY_MS);
    }
}
