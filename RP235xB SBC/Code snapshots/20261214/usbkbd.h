#ifndef USBKBD_H
#define USBKBD_H

// USB keyboard on the board's USB host port (GPIO10 D+, GPIO11 D-).
//
// The host is Pico-PIO-USB (USB bit-banged by PIO0 and PIO1) driven by
// TinyUSB. It runs on core 1: PIO-USB turns interrupts off for each packet,
// which on core 0 would delay the video interrupt and break the picture.
// Key presses are turned into the same characters a terminal would send
// (arrows as ESC [ A..D, Enter as \r, Backspace as \b) and fed into the
// console, so typing on the keyboard works exactly like typing in Tera Term.
//
// Low-speed keyboards (most ordinary ones) are the safe case: at the 252 MHz
// system clock their PIO timing divides exactly. Full-speed devices (some
// gaming keyboards, hubs) need fractional dividers and may be less reliable.

#include <stdbool.h>
#include <stdint.h>

// Core 0, before stdio_init_all(): start the USB device stack (the console).
// Needed because the app now runs TinyUSB itself (host + device).
void usbkbd_device_init(void);

// Core 1, once at the start of its loop: start the USB host on GPIO10/11
void usbkbd_host_init(void);

// Core 1, every millisecond or so: run the host stack and key repeat
void usbkbd_task(void);

// Console: 'usb' (host status, connected devices). Returns true if handled.
// For programs that read the keyboard as keys held down (app.c): with capture
// on, presses are no longer typed into the console.
void    usbkbd_set_capture(bool on);
bool    usbkbd_key_held(uint8_t usage);     // HID usage code (A = 4 ...)
uint8_t usbkbd_modifiers(void);             // HID modifier bits

bool usbkbd_handle(const char *line);

#endif // USBKBD_H
