#ifndef SEG7_H
#define SEG7_H

// Two-digit 7-segment display (HP/Broadcom HDSP-5521: 0.56", common anode)
// driven by the MCP23S17 port expander on SPI0 slot 6.
//
// Wiring: both anodes (display pins 14 and 13) to 3.3 V. Each segment
// cathode goes through its own 330 ohm resistor to an expander pin:
//
//   bit:        0   1   2   3   4   5   6   7
//   segment:    A   B   C   D   E   F   G   DP
//   digit 1 (left)  on GPA0-7:  display pins 16 15  3  2  1 18 17  4
//   digit 2 (right) on GPB0-7:  display pins 11 10  8  6  5 12  7  9
//
// Common anode: a segment lights when its pin is LOW, so the driver inverts
// the font. With all 16 segments lit (about 4 mA each) the expander sinks
// about 65 mA, well under its 150 mA total limit.
//
// Console: 'seg ...' (see 'help gpio').

#include <stdbool.h>
#include <stdint.h>

// Segment bits (1 = lit) for seg7_raw()
#define SEG7_A      0x01
#define SEG7_B      0x02
#define SEG7_C      0x04
#define SEG7_D      0x08
#define SEG7_E      0x10
#define SEG7_F      0x20
#define SEG7_G      0x40
#define SEG7_DP     0x80

// Find the expander and set its pins as outputs with every segment off.
// main.c calls it at start-up, because a reboot leaves the expander's output
// latches (and so the last digits shown) as they were; the other functions
// also call it if needed. Returns false if no MCP23S17
// answered on slot 6.
bool seg7_init(void);
bool seg7_present(void);     // the expander answered at start-up

// Light exactly these segments (left = digit 1, right = digit 2)
void seg7_raw(uint8_t left, uint8_t right);

// Show 0-99 in decimal (two digits, leading zero) or 0x00-0xFF in hex
void seg7_show_dec(unsigned value);
void seg7_show_hex(unsigned value);

// All segments off
void seg7_off(void);

// Work to keep doing while 'seg test' and 'seg count' run (both optional):
//   idle  - called about every 5 ms (main.c passes its background tasks:
//           HDMI console, network, SD card, audio player)
//   tick  - called once a second (main.c passes its LCD status refresh)
typedef void (*seg7_hook_fn)(void);
void seg7_set_hooks(seg7_hook_fn idle, seg7_hook_fn tick);

// Console: 'seg ...'. Returns true if the line was handled.
bool seg7_handle(const char *line);

#endif // SEG7_H
