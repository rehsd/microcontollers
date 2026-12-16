#ifndef KEYBOARD_H
#define KEYBOARD_H

// USB keyboard on the board's USB host port (usbhost.c runs the host and
// hands keyboards to this file). Key presses are turned into the same
// characters a terminal would send (arrows as ESC [ A..D, Enter as \r,
// Backspace as \b) and fed into the console, so typing on the keyboard works
// exactly like typing in Tera Term.

#include <stdbool.h>
#include <stdint.h>

// ---- Core 1: from the TinyUSB host callbacks (usbhost.c) ----
void keyboard_attach(uint8_t dev, uint8_t instance);
void keyboard_report(uint8_t dev, uint8_t instance, const uint8_t *report, uint16_t len);
void keyboard_detach(uint8_t dev);
void keyboard_task(void);                   // key repeat
bool keyboard_on_device(uint8_t dev);       // 'usb': is this device a keyboard
bool keyboard_send_leds(void);              // the LEDs, if due; true if the request was sent

// ---- Core 0 ----
void keyboard_status(void);
void keyboard_print_reports(void);          // 'usb keys': the last raw reports                 // 'usb': Caps Lock, keys typed

// For programs that read the keyboard as keys held down (app.c): with capture
// on, presses are no longer typed into the console.
void    keyboard_set_capture(bool on);
bool    keyboard_key_held(uint8_t usage);   // HID usage code (A = 4 ...)
uint8_t keyboard_modifiers(void);           // HID modifier bits

// The GUI (gui.c): with it on, key presses (and repeats) are queued for it
// instead of being typed into the console. keyboard_gui_key() takes the next
// (HID usage code and modifiers; the Windows key alone comes as
// HID_KEY_GUI_LEFT); keyboard_type() types one into the console as usual.
void keyboard_set_gui(bool on);
bool keyboard_gui_key(uint8_t *key, uint8_t *mods);
void keyboard_type(uint8_t key, uint8_t mods);
char keyboard_char(uint8_t key, uint8_t mods);  // printable character, or 0

#endif // KEYBOARD_H
