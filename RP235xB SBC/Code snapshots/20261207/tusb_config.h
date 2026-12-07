#ifndef TUSB_CONFIG_H
#define TUSB_CONFIG_H

// TinyUSB configuration for shred OS: both USB ports at once.
//   Port 0, native USB (device): CDC serial console (stdio_usb, Tera Term)
//   Port 1, PIO-USB on GPIO10/11 (host): USB keyboard (HID), through a hub too
// The host runs on core 1 (usbkbd.c); the device is serviced on core 0 by
// stdio_usb's background task.

#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined (the Pico SDK sets it)
#endif

#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS             OPT_OS_PICO     // multicore-safe queues (host on core 1)
#endif

#define BOARD_TUD_RHPORT        0
#define BOARD_TUH_RHPORT        1

// USB host debug log on the console (enumeration, descriptors, errors).
// 0 = off, 2 = detailed. The device side (the console itself) stays quiet.
#ifndef USB_HOST_DEBUG
#define USB_HOST_DEBUG          0
#endif
#undef  CFG_TUSB_DEBUG                  // the SDK passes its own default on the command line
#define CFG_TUSB_DEBUG          USB_HOST_DEBUG
#define CFG_TUH_LOG_LEVEL       2       // host messages at level 2 and above are printed
#define CFG_TUD_LOG_LEVEL       3       // device messages only if CFG_TUSB_DEBUG >= 3 (never here)

// ---- Device (console) ----
#define CFG_TUD_ENABLED         1
#define CFG_TUD_MAX_SPEED       OPT_MODE_FULL_SPEED
#define CFG_TUD_ENDPOINT0_SIZE  64

#define CFG_TUD_CDC             1
#define CFG_TUD_CDC_RX_BUFSIZE  256
#define CFG_TUD_CDC_TX_BUFSIZE  256
#define CFG_TUD_CDC_EP_BUFSIZE  64
#define CFG_TUD_VENDOR          0       // the reset interface uses its own driver (stdio_usb)

// ---- Host (keyboard) ----
#define CFG_TUH_ENABLED         1
#define CFG_TUH_RPI_PIO_USB     1       // PIO-USB as the host controller
#define CFG_TUH_MAX_SPEED       OPT_MODE_FULL_SPEED

#define CFG_TUH_ENUMERATION_BUFSIZE 256
#define CFG_TUH_HUB             1       // keyboards behind a hub work too
#define CFG_TUH_DEVICE_MAX      (CFG_TUH_HUB ? 4 : 1)
#define CFG_TUH_HID             4       // HID interfaces (a keyboard often has 2)
#define CFG_TUH_HID_EPIN_BUFSIZE  64
#define CFG_TUH_HID_EPOUT_BUFSIZE 64

#endif // TUSB_CONFIG_H
