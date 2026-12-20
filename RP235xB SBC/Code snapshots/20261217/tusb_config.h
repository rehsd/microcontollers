#ifndef TUSB_CONFIG_H
#define TUSB_CONFIG_H

// TinyUSB configuration for shred OS: both USB ports at once.
//   Port 0, native USB (device): CDC serial console (stdio_usb, Tera Term)
//   Port 1, PIO-USB on GPIO10/11 (host): USB keyboard (HID), through a hub too
// The host runs on core 1 (usbhost.c); the device is serviced on core 0 by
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
#define USB_HOST_DEBUG          2       // TinyUSB's messages: usbhost.c keeps the ones that matter for 'usb log'
#define CFG_TUSB_DEBUG_PRINTF   usb_log_printf  // (usbhost.c: a ring in memory, not the console)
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

#define CFG_TUH_ENUMERATION_BUFSIZE 512     // report descriptors up to this long are read (gaming mice have long ones)
// Hubs: 4, because many hubs have more hub chips inside than it looks (a
// VIA Labs 2109:2822 shows up as three). If TinyUSB runs out of hub addresses
// it stops setting up that hub halfway, and then never sets up another device
// until restarted ('usb' says so).
#define CFG_TUH_HUB             4
#define CFG_TUH_DEVICE_MAX      (CFG_TUH_HUB ? 8 : 1)
#define CFG_TUH_HID             8       // HID interfaces (a keyboard often has 2, a gaming mouse 3 or 4)
#define CFG_TUH_HID_EPIN_BUFSIZE  64
#define CFG_TUH_HID_EPOUT_BUFSIZE 64
#define CFG_TUH_MSC             1       // USB thumb drives (usbdisk.c: \thumb1, \thumb2)
#define CFG_TUH_MSC_MAXLUN      1       // the first LUN only (card readers with several slots: the first)

#endif // TUSB_CONFIG_H
