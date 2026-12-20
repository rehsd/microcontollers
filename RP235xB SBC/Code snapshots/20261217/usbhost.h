#ifndef USBHOST_H
#define USBHOST_H

// The board's USB host port (GPIO10 D+, GPIO11 D-), and the USB device port
// (the console's serial link) that shares TinyUSB with it.
//
// The host is Pico-PIO-USB (USB bit-banged by PIO0 and PIO1) driven by
// TinyUSB. It runs on core 1: PIO-USB turns interrupts off for each packet,
// which on core 0 would delay the video interrupt and break the picture.
//
// This file runs the host and the hubs, hands each device to the file that
// handles its kind, and has the 'usb' command:
//   keyboard.c  keyboards          mouse.c    mice
//   usbdisk.c   thumb drives (\thumb1, \thumb2)
//
// Low-speed devices (most keyboards and mice) are the safe case: at the
// 252 MHz system clock their PIO timing divides exactly. Full-speed devices
// (thumb drives, hubs, some gaming keyboards) need fractional dividers and may
// be less reliable.

#include <stdbool.h>
#include <stdint.h>

// Core 0, before stdio_init_all(): start the USB device stack (the console).
// Needed because the app runs TinyUSB itself (host + device).
void usbhost_device_init(void);

// Core 1, once at the start of its loop: start the USB host on GPIO10/11
void usbhost_init(void);

// Core 1, every millisecond or so: run the host stack, hubs, key repeat and
// thumb drive transfers
void usbhost_task(void);

// Console: 'usb', 'usb log'. Returns true if handled.
bool usbhost_handle(const char *line);

// Core 1: no hub is in the middle of setting a device up (usbdisk.c holds
// its transfers until then: a setup made during thumb drive traffic can fail)
bool usbhost_bus_quiet(void);
int usbhost_list(char lines[][48], int max);   // shredx Hardware: "Kind\tdetails" per device and hub

// Into the ring 'usb log' shows: TinyUSB's messages (the ones that matter),
// and ours
int usb_log_printf(const char *fmt, ...);
int usb_note(const char *fmt, ...);

#endif // USBHOST_H
