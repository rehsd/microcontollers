#include "hardware/spi.h"
#include "spibus.h"
#include "mcp23s17.h"

// Opcode: 0 1 0 0 A2 A1 A0 R/W
static inline uint8_t opcode(uint8_t addr, bool read) {
    return (uint8_t)(0x40 | ((addr & 7) << 1) | (read ? 1 : 0));
}

void mcp23s17_write(uint8_t addr, uint8_t reg, uint8_t value) {
    uint8_t tx[3] = { opcode(addr, false), reg, value };
    spibus_select(SPIBUS_SLOT_EXP, MCP23S17_SPI_HZ);
    spi_write_blocking(SPIBUS_SPI, tx, sizeof tx);
    spibus_deselect();
}

uint8_t mcp23s17_read(uint8_t addr, uint8_t reg) {
    uint8_t tx[3] = { opcode(addr, true), reg, 0x00 };
    uint8_t rx[3] = { 0 };
    spibus_select(SPIBUS_SLOT_EXP, MCP23S17_SPI_HZ);
    spi_write_read_blocking(SPIBUS_SPI, tx, rx, sizeof tx);
    spibus_deselect();
    return rx[2];
}

void mcp23s17_write16(uint8_t addr, uint8_t reg, uint16_t value) {
    // Sequential addressing (IOCON.SEQOP = 0, the power-up setting) moves on
    // to reg+1 for the second data byte
    uint8_t tx[4] = { opcode(addr, false), reg, (uint8_t)value, (uint8_t)(value >> 8) };
    spibus_select(SPIBUS_SLOT_EXP, MCP23S17_SPI_HZ);
    spi_write_blocking(SPIBUS_SPI, tx, sizeof tx);
    spibus_deselect();
}

bool mcp23s17_probe(uint8_t addr) {
    // IPOLA only inverts how input pins read back, so it is harmless to touch.
    // Two patterns, so a MISO line stuck high or low can't pass by accident.
    uint8_t saved = mcp23s17_read(addr, MCP23S17_IPOLA);
    mcp23s17_write(addr, MCP23S17_IPOLA, 0x5A);
    bool ok = mcp23s17_read(addr, MCP23S17_IPOLA) == 0x5A;
    mcp23s17_write(addr, MCP23S17_IPOLA, 0xA5);
    ok = ok && mcp23s17_read(addr, MCP23S17_IPOLA) == 0xA5;
    mcp23s17_write(addr, MCP23S17_IPOLA, ok ? saved : 0x00);
    return ok;
}
