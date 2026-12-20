#ifndef MCP23S17_H
#define MCP23S17_H

// Microchip MCP23S17 16-bit SPI port expander on the shared SPI0 bus.
//
// Wired to decoder slot SPI_CS6 (SPIBUS_SLOT_EXP). A0-A2 are tied to GND and
// HAEN is left off, so the chip answers to hardware address 0 (opcodes 0x40
// write, 0x41 read). Up to 8 chips could share the slot by setting HAEN and
// strapping A0-A2 differently; the 'addr' arguments allow for that later.
//
// Registers use the power-up layout (IOCON.BANK = 0): port A and port B
// registers sit side by side (IODIRA 0x00, IODIRB 0x01 ... OLATA 0x14,
// OLATB 0x15), and sequential addressing is on, so a 16-bit write updates
// both ports in one transfer.
// Core 0 only (the SPI0 bus has no lock).

#include <stdbool.h>
#include <stdint.h>

#ifndef MCP23S17_SPI_HZ
// #define MCP23S17_SPI_HZ     1000000     // chip allows 10 MHz; 1 MHz is safe on a breadboard; 9 MHz is the fastest my PCB will run it given core clock configuration
#define MCP23S17_SPI_HZ     9000000
#endif

// Registers (BANK = 0)
#define MCP23S17_IODIRA     0x00        // 1 = input (power-up: all inputs)
#define MCP23S17_IODIRB     0x01
#define MCP23S17_IPOLA      0x02
#define MCP23S17_IPOLB      0x03
#define MCP23S17_GPINTENA   0x04
#define MCP23S17_GPINTENB   0x05
#define MCP23S17_IOCON      0x0A
#define MCP23S17_GPPUA      0x0C        // 1 = 100k pull-up on an input
#define MCP23S17_GPPUB      0x0D
#define MCP23S17_GPIOA      0x12        // pin levels
#define MCP23S17_GPIOB      0x13
#define MCP23S17_OLATA      0x14        // output latches
#define MCP23S17_OLATB      0x15

// Register access. addr = hardware address 0-7 (0 for the board's expander).
void     mcp23s17_write(uint8_t addr, uint8_t reg, uint8_t value);
uint8_t  mcp23s17_read(uint8_t addr, uint8_t reg);

// Write two neighboring registers in one transfer: lo to reg, hi to reg+1
// (for example OLATA and OLATB, so both ports change together).
void     mcp23s17_write16(uint8_t addr, uint8_t reg, uint16_t value);

// Check that the chip answers: writes a test pattern to IPOLA, reads it back,
// and restores it. Leaves the pins alone.
bool     mcp23s17_probe(uint8_t addr);

#endif // MCP23S17_H
