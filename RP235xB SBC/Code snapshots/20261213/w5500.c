#include <string.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "gpioctl.h"
#include "spibus.h"
#include "w5500.h"

// SPI frame: address (2 bytes), control byte, data. Control byte =
// block select (5 bits) << 3 | write << 2 | mode (00 = variable length, the
// chip select frames the data).
#define CTRL_WRITE          0x04

// Common registers (block 0)
#define REG_MR              0x0000      // mode: bit 7 = software reset
#define REG_GAR             0x0001      // gateway (4)
#define REG_SUBR            0x0005      // subnet mask (4)
#define REG_SHAR            0x0009      // MAC (6)
#define REG_SIPR            0x000F      // IP (4)
#define REG_RTR             0x0019      // retry time, 100 us units (2)
#define REG_RCR             0x001B      // retry count
#define REG_PHYCFGR         0x002E      // PHY: bit 0 link, bit 1 100M, bit 2 full duplex
#define REG_VERSIONR        0x0039

// Socket registers (block 4n+1)
#define SN_MR               0x00
#define SN_CR               0x01
#define SN_IR               0x02
#define SN_SR               0x03
#define SN_PORT             0x04        // (2)
#define SN_DIPR             0x0C        // (4)
#define SN_DPORT            0x10        // (2)
#define SN_PROTO            0x14        // IP raw protocol number
#define SN_TX_FSR           0x20        // (2)
#define SN_TX_WR            0x24        // (2)
#define SN_RX_RSR           0x26        // (2)
#define SN_RX_RD            0x28        // (2)

// Socket commands (Sn_CR) and interrupt bits (Sn_IR)
#define CR_OPEN             0x01
#define CR_CLOSE            0x10
#define CR_SEND             0x20
#define CR_RECV             0x40
#define IR_TIMEOUT          0x08
#define IR_SEND_OK          0x10

#define SOCK_REG(n)         ((uint8_t)((n) * 4 + 1))
#define SOCK_TXBUF(n)       ((uint8_t)((n) * 4 + 2))
#define SOCK_RXBUF(n)       ((uint8_t)((n) * 4 + 3))

static bool    present = false;
static uint8_t version = 0;

// ---------------------------------------------------------------------------
// SPI access
// ---------------------------------------------------------------------------

static void frame(uint8_t block, uint16_t addr, bool write) {
    uint8_t hdr[3] = { (uint8_t)(addr >> 8), (uint8_t)addr, (uint8_t)((block << 3) | (write ? CTRL_WRITE : 0)) };
    spibus_select(SPIBUS_SLOT_W5500, W5500_SPI_HZ);
    spi_set_format(SPIBUS_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);   // in case another device left 16-bit
    spi_write_blocking(SPIBUS_SPI, hdr, sizeof hdr);
}

void w5500_read(uint8_t block, uint16_t addr, uint8_t *buf, size_t len) {
    frame(block, addr, false);
    spi_read_blocking(SPIBUS_SPI, 0x00, buf, len);
    spibus_deselect();
}

void w5500_write(uint8_t block, uint16_t addr, const uint8_t *buf, size_t len) {
    frame(block, addr, true);
    spi_write_blocking(SPIBUS_SPI, buf, len);
    spibus_deselect();
}

static uint8_t read8(uint8_t block, uint16_t addr) {
    uint8_t v;
    w5500_read(block, addr, &v, 1);
    return v;
}

static void write8(uint8_t block, uint16_t addr, uint8_t v) {
    w5500_write(block, addr, &v, 1);
}

static uint16_t read16(uint8_t block, uint16_t addr) {
    uint8_t b[2];
    w5500_read(block, addr, b, 2);
    return (uint16_t)((b[0] << 8) | b[1]);
}

static void write16(uint8_t block, uint16_t addr, uint16_t v) {
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    w5500_write(block, addr, b, 2);
}

// The free-size / received-size counters can change mid-read: read until two agree
static uint16_t read16_stable(uint8_t block, uint16_t addr) {
    uint16_t a, b = read16(block, addr);
    do {
        a = b;
        b = read16(block, addr);
    } while (a != b);
    return a;
}

// ---------------------------------------------------------------------------
// Chip
// ---------------------------------------------------------------------------

bool w5500_init(void) {
    gpio_init(PIN_W5500_INT);                       // input; R47 pulls it up (not used yet)
    gpio_set_dir(PIN_W5500_INT, GPIO_IN);
    gpio_pull_up(PIN_W5500_INT);

    gpio_init(PIN_W5500_RESET);
    gpio_set_dir(PIN_W5500_RESET, GPIO_OUT);
    gpio_put(PIN_W5500_RESET, 0);
    sleep_ms(1);                                    // at least 500 us
    gpio_put(PIN_W5500_RESET, 1);
    sleep_ms(60);                                   // internal PLL lock (datasheet: 50 ms max)

    version = read8(0, REG_VERSIONR);
    present = (version == 0x04);
    if (!present) return false;

    write16(0, REG_RTR, 2000);                      // 200 ms per retry (the default) ...
    write8(0, REG_RCR, 3);                          // ... 3 retries: ARP gives up after ~0.8 s
    return true;
}

bool    w5500_present(void) { return present; }
uint8_t w5500_version(void) { return version; }

void w5500_set_mac(const uint8_t mac[6]) {
    w5500_write(0, REG_SHAR, mac, 6);
}

void w5500_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]) {
    w5500_write(0, REG_SIPR, ip, 4);
    w5500_write(0, REG_SUBR, mask, 4);
    w5500_write(0, REG_GAR, gw, 4);
}

void w5500_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4]) {
    if (ip)   w5500_read(0, REG_SIPR, ip, 4);
    if (mask) w5500_read(0, REG_SUBR, mask, 4);
    if (gw)   w5500_read(0, REG_GAR, gw, 4);
}

bool w5500_link_up(void)          { return present && (read8(0, REG_PHYCFGR) & 0x01); }
bool w5500_link_100m(void)        { return present && (read8(0, REG_PHYCFGR) & 0x02); }
bool w5500_link_full_duplex(void) { return present && (read8(0, REG_PHYCFGR) & 0x04); }

// ---------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------

// Issue a socket command and wait for the chip to take it (Sn_CR returns to 0)
static void command(int n, uint8_t cmd) {
    write8(SOCK_REG(n), SN_CR, cmd);
    absolute_time_t limit = make_timeout_time_ms(100);
    while (read8(SOCK_REG(n), SN_CR) != 0 && !time_reached(limit)) tight_loop_contents();
}

uint8_t w5500_socket_status(int n) {
    return read8(SOCK_REG(n), SN_SR);
}

void w5500_socket_close(int n) {
    if (!present) return;
    command(n, CR_CLOSE);
    write8(SOCK_REG(n), SN_IR, 0xFF);               // clear its interrupt flags
}

bool w5500_socket_open(int n, uint8_t mode, uint16_t port, uint8_t ipraw_proto) {
    if (!present || n < 0 || n >= W5500_SOCKETS) return false;
    w5500_socket_close(n);
    write8(SOCK_REG(n), SN_MR, mode);
    write16(SOCK_REG(n), SN_PORT, port);
    if (mode == W5500_MODE_IPRAW) write8(SOCK_REG(n), SN_PROTO, ipraw_proto);
    command(n, CR_OPEN);
    uint8_t want = (mode == W5500_MODE_UDP) ? W5500_SOCK_UDP : W5500_SOCK_IPRAW;
    absolute_time_t limit = make_timeout_time_ms(100);
    while (w5500_socket_status(n) != want) {
        if (time_reached(limit)) return false;
    }
    return true;
}

bool w5500_sendto(int n, const uint8_t *data, size_t len, const uint8_t ip[4], uint16_t port) {
    if (!present || len == 0 || len > 2048) return false;

    absolute_time_t limit = make_timeout_time_ms(500);
    while (read16_stable(SOCK_REG(n), SN_TX_FSR) < len) {      // room in the TX buffer
        if (time_reached(limit)) return false;
    }
    w5500_write(SOCK_REG(n), SN_DIPR, ip, 4);
    write16(SOCK_REG(n), SN_DPORT, port);

    uint16_t wr = read16(SOCK_REG(n), SN_TX_WR);
    w5500_write(SOCK_TXBUF(n), wr, data, len);                 // the chip wraps the pointer in its buffer
    write16(SOCK_REG(n), SN_TX_WR, (uint16_t)(wr + len));
    command(n, CR_SEND);

    limit = make_timeout_time_ms(3000);
    while (!time_reached(limit)) {
        uint8_t ir = read8(SOCK_REG(n), SN_IR);
        if (ir & IR_SEND_OK) {
            write8(SOCK_REG(n), SN_IR, IR_SEND_OK);
            return true;
        }
        if (ir & IR_TIMEOUT) {                                 // ARP got no answer
            write8(SOCK_REG(n), SN_IR, IR_TIMEOUT);
            return false;
        }
    }
    return false;
}

int w5500_recvfrom(int n, uint8_t *data, size_t max, uint8_t ip[4], uint16_t *port) {
    if (!present) return -1;
    uint16_t avail = read16_stable(SOCK_REG(n), SN_RX_RSR);
    if (avail == 0) return -1;

    // Each datagram starts with a header: UDP = IP(4) port(2) length(2); IP raw = IP(4) length(2)
    bool udp = (read8(SOCK_REG(n), SN_MR) & 0x0F) == W5500_MODE_UDP;
    uint8_t hdr[8];
    size_t hlen = udp ? 8 : 6;
    uint16_t rd = read16(SOCK_REG(n), SN_RX_RD);
    w5500_read(SOCK_RXBUF(n), rd, hdr, hlen);
    uint16_t len = udp ? (uint16_t)((hdr[6] << 8) | hdr[7]) : (uint16_t)((hdr[4] << 8) | hdr[5]);
    if (avail < hlen || len > avail - hlen) {                  // doesn't add up: drop everything waiting
        write16(SOCK_REG(n), SN_RX_RD, (uint16_t)(rd + avail));
        command(n, CR_RECV);
        return -1;
    }
    if (ip)   memcpy(ip, hdr, 4);
    if (port) *port = udp ? (uint16_t)((hdr[4] << 8) | hdr[5]) : 0;

    size_t copy = len < max ? len : max;
    if (copy) w5500_read(SOCK_RXBUF(n), (uint16_t)(rd + hlen), data, copy);
    write16(SOCK_REG(n), SN_RX_RD, (uint16_t)(rd + hlen + len));   // skip the whole datagram
    command(n, CR_RECV);
    return len;
}
