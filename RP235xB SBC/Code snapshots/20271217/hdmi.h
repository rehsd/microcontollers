#ifndef HDMI_H
#define HDMI_H

// HDMI connector side signals, through the TPD12S016 (U78):
//   GPIO32         hot-plug detect (HPD): high while a monitor is connected
//   GPIO38 / 39    DDC SDA / SCL on I2C1: the monitor's EDID at 0x50
// U78 shifts these between 3.3 V and the connector's 5 V. Its enables (CT_HPD,
// LS_OE) are pulled up on the board, and CEC isn't connected.
//
// Watches HPD from the main loop, reads and decodes the EDID at start-up and
// whenever a monitor is plugged in, and picks DVI or HDMI signaling for
// video.c ('hdmi mode'). Console: 'hdmi', 'hdmi edid [raw]', 'hdmi mode ...',
// 'hdmi read'.

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    HDMI_MODE_DVI,      // always DVI
    HDMI_MODE_HDMI,     // always HDMI (InfoFrames)
    HDMI_MODE_AUTO,     // HDMI if the monitor's EDID says it supports HDMI, else DVI
} hdmi_mode_t;

// Start-up signal choice: HDMI for monitors whose EDID lists HDMI, DVI for the
// rest (and when there's no EDID). Confirmed on a Lenovo L24q-20.
#ifndef HDMI_MODE_DEFAULT
#define HDMI_MODE_DEFAULT   HDMI_MODE_AUTO
#endif

// Set up HPD and DDC, read the EDID if a monitor is connected, and apply the
// default mode. Call just before video_init(), so video starts with the right
// signal type. The summary line is kept for hdmi_report().
void hdmi_init(void);

// Print hdmi_init's one-line summary (monitor, signal type). Separate so it
// can come after the banner.
void hdmi_report(void);

// Call regularly from the main loop: watches hot-plug, re-reads the EDID on
// connect
void hdmi_task(void);

bool hdmi_connected(void);              // HPD high (debounced)
const char *hdmi_monitor_name(void);    // from the EDID, or NULL
bool hdmi_signal_is_hdmi(void);         // HDMI (else DVI)

// Console: 'hdmi ...'. Returns true if the line was handled.
bool hdmi_handle(const char *line);

#endif // HDMI_H
