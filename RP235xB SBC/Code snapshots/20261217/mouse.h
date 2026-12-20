#ifndef MOUSE_H
#define MOUSE_H

// USB mouse on the board's USB host port (usbhost.c runs the
// host on core 1 and passes mouse interfaces here).
//
// Any mouse works: a plain one in the HID "boot" format (buttons, X, Y and
// usually a wheel), and gaming mice and others whose reports are described
// by their HID report descriptor, which is read to find the buttons, the
// movement and the wheel (the mouse is then switched to its full report
// format, so the wheel and side buttons work). A gaming mouse's extra
// keyboard interface (for macro keys) is still a keyboard.
//
// shred OS keeps one pointer for every mouse plugged in: its position (in a
// range a program sets; 640x480, the HDMI picture, by default), the buttons
// held, and a queue of what happened (64 events), so a click shorter than a
// program's loop isn't missed. Programs reach it through the program
// interface (shredos.h, version 7); QBasic has QB64's _MOUSE keywords.
//
// 'mouse' shows what's connected; 'mouse test' shows the pointer, buttons and
// wheel live; 'mouse speed N' sets how far the pointer moves (kept in the
// EEPROM).

#include <stdbool.h>
#include <stdint.h>
#include "shredos.h"                // shred_mouse_t

#define MOUSE_EEPROM_ADDR   0x0E40  // speed, 8 bytes (the SSH host key is at 0x0E48)
#define MOUSE_SPEED_DEFAULT 8       // eighths: 8 = one count, one pixel
#define MOUSE_SPEED_MAX     32

// Core 0, early (before core 1 starts the USB host)
void mouse_init(void);

// ---- Core 1: from the TinyUSB host callbacks (usbhost.c) ----
// A HID interface has been mounted. True if it's a mouse: the caller then asks
// for reports (or, if *switch_protocol, first switches it to the report
// protocol and asks in tuh_hid_set_protocol_complete_cb, telling
// mouse_protocol_set() what the device ended up with).
bool mouse_attach(uint8_t dev, uint8_t inst, uint8_t itf_protocol, const uint8_t *desc, uint16_t desc_len,
                  bool *switch_protocol);
void mouse_protocol_set(uint8_t dev, uint8_t inst, uint8_t protocol);
bool mouse_is(uint8_t dev, uint8_t inst);
void mouse_report(uint8_t dev, uint8_t inst, const uint8_t *report, uint16_t len);
void mouse_detach(uint8_t dev);                 // the device is gone
bool mouse_on_device(uint8_t dev);              // for 'usb': does this device have a mouse

// ---- Core 0: for programs (shredos.h) and the console ----
bool mouse_present(void);
bool mouse_event(shred_mouse_t *ev);            // the next thing it did; false if nothing new
void mouse_state(shred_mouse_t *now);           // where it is and what's held now
void mouse_range(int width, int height);        // the pointer stays in 0..width-1, 0..height-1
void mouse_move_to(int x, int y);
// The web page's remote control (remote.c): pointer at (x, y) of the 640x480
// picture, buttons held (bit 0 left, 1 right, 2 middle), wheel turned; then
// its end (its buttons come up). While it's on, mouse_present() is true.
void mouse_remote(int x, int y, uint8_t held, int wheel);
void mouse_remote_end(void);
int  mouse_get_speed(void);                 // 1..MOUSE_SPEED_MAX, 8 = one pixel per count
bool mouse_set_speed(int speed);            // and keep it in the EEPROM (false: not saved)
void mouse_program_start(void);                 // a program starts or ends: empty queue, default range

// Console: 'mouse ...'. Returns true if the line was handled.
bool mouse_handle(const char *line);

uint32_t mouse_activity(void);              // changes with every move, click or wheel turn (screen blanking)

#endif // MOUSE_H
