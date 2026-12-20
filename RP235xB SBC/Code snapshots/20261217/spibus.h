#ifndef SPIBUS_H
#define SPIBUS_H

// Shared SPI0 expansion bus on the shred RP2350B board.
//   SCK GPIO6, MOSI GPIO7, MISO GPIO4
//   Chip selects come from a 74HC138 decoder: the slot number (0-7) goes on
//   GPIO44-46 (A0-A2) and GPIO5 enables it. While enabled, the selected
//   slot's SPI_CSn line is low; while disabled, every CSn line is high.
// The SD card is not on this bus (it has its own SPI1).
// Core 0 only (add a lock here if another core ever uses the bus).

#include <stdint.h>
#include "hardware/spi.h"

#define SPIBUS_SPI          spi0

// Decoder slots (SPI_CS0-SPI_CS7)
#define SPIBUS_SLOT_LCD     0       // ILI9341 LCD
#define SPIBUS_SLOT_EXP     6       // MCP23S17 port expander (7-segment display test)
#define SPIBUS_SLOT_W5500   7       // W5500 Ethernet (wired to SPI_CS7 on the board)

// Set up SPI0, its pins and the decoder (all chip selects off). Call before any
// device on the bus; extra calls do nothing, and spibus_select() calls it if needed.
void spibus_init(void);

// Select a device: set the bus speed (only reconfigured when it changes) and
// pull that slot's chip select low. Returns the actual SPI clock in Hz.
// Leaves the bus in 8-bit mode 0 as set by the last user.
uint32_t spibus_select(unsigned slot, uint32_t baud_hz);

// True while a device is selected (between spibus_select and spibus_deselect).
// Code that may run in the middle of another driver's transfer (the telnet
// output, called from printf) checks this before using the bus.
bool spibus_busy(void);

// Release the chip select (all CSn lines high)
void spibus_deselect(void);

#endif // SPIBUS_H
