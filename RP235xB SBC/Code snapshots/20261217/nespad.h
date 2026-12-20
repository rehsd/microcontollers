#ifndef NESPAD_H
#define NESPAD_H

// NES controllers on header H2 (GPIO40-43, the ADC0-3 pins used as digital).
//
// Each controller is a 4021 shift register: a pulse on LATCH captures all 8
// buttons, then each CLOCK pulse shifts the next one onto DATA (low = pressed),
// in the order A, B, Select, Start, Up, Down, Left, Right. Both controllers
// share LATCH and CLOCK; each has its own DATA line, pulled up on the RP2350
// so an unplugged controller reads as no buttons pressed.
//
// Power the controllers from 3.3 V, not 5 V: the original CMOS 4021 works at
// 3.3 V, and GPIO40-43 (ADC-capable) must not see 5 V.
//
// NES controller plug: 1 GND, 2 CLOCK, 3 LATCH, 4 DATA, 7 +V (3.3 V here).
//
// Console: 'pad' (state of both controllers), 'pad watch' (live until a key).

#include <stdbool.h>
#include <stdint.h>

// ---- Pins (keep in sync with gpioctl.h) ----
#define NESPAD_PIN_LATCH    40
#define NESPAD_PIN_CLOCK    41
#define NESPAD_PIN_DATA1    42
#define NESPAD_PIN_DATA2    43      // -1 if there is no second controller
#define NESPAD_COUNT        2

// Button bits in the value nespad_read() returns (1 = pressed)
#define NESPAD_A            0x01
#define NESPAD_B            0x02
#define NESPAD_SELECT       0x04
#define NESPAD_START        0x08
#define NESPAD_UP           0x10
#define NESPAD_DOWN         0x20
#define NESPAD_LEFT         0x40
#define NESPAD_RIGHT        0x80

// Set up the pins. Call once at start-up.
void nespad_init(void);

// Read both controllers (about 120 us). buttons[i] gets controller i+1's
// buttons; connected[i] (may be NULL) gets whether a controller answered.
void nespad_read(uint8_t buttons[NESPAD_COUNT], bool connected[NESPAD_COUNT]);

// Console: 'pad ...'. Returns true if the line was handled.
bool nespad_handle(const char *line);

#endif // NESPAD_H
