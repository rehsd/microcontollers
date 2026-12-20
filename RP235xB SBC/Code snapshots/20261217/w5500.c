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
#define SN_DHAR             0x06        // (6) the other end's MAC, as ARP found it
#define SN_DIPR             0x0C        // (4)
#define SN_DPORT            0x10        // (2)
#define SN_PROTO            0x14        // IP raw protocol number
#define SN_KPALVTR          0x2F        // TCP keep-alive time, 5 s units (0 = off)
#define SN_TX_FSR           0x20        // (2)
#define SN_TX_WR            0x24        // (2)
#define SN_RX_RSR           0x26        // (2)
#define SN_RX_RD            0x28        // (2)

// Socket commands (Sn_CR) and interrupt bits (Sn_IR)
#define CR_OPEN             0x01
#define CR_LISTEN           0x02
#define CR_CONNECT          0x04
#define CR_DISCON           0x08
#define CR_CLOSE            0x10
#define CR_SEND             0x20
#define CR_RECV             0x40
#define IR_TIMEOUT          0x08
#define IR_SEND_OK          0x10

#define SN_RXBUF_SIZE       0x001E      // receive buffer size, KB
#define SN_TXBUF_SIZE       0x001F      // send buffer size, KB
#define SOCK_REG(n)         ((uint8_t)((n) * 4 + 1))
#define SOCK_TXBUF(n)       ((uint8_t)((n) * 4 + 2))
#define SOCK_RXBUF(n)       ((uint8_t)((n) * 4 + 3))

#define MR_NO_DELAYED_ACK    0x20        // Sn_MR, TCP: acknowledge received data at once
#define TCP_KEEPALIVE_5S    6           // probe an idle connection every 30 s, to notice a dead one

static bool     present = false;
static uint8_t  version = 0;
static uint32_t spi_hz = W5500_SPI_HZ;
static uint32_t spi_actual = 0;
static bool     tcp_sending[W5500_SOCKETS];     // a SEND command is in progress

// ---------------------------------------------------------------------------
// SPI access
// ---------------------------------------------------------------------------

static void frame(uint8_t block, uint16_t addr, bool write) {
    uint8_t hdr[3] = { (uint8_t)(addr >> 8), (uint8_t)addr, (uint8_t)((block << 3) | (write ? CTRL_WRITE : 0)) };
    spi_actual = spibus_select(SPIBUS_SLOT_W5500, spi_hz);
    spi_set_format(SPIBUS_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);   // in case another device left 16-bit
    spi_write_blocking(SPIBUS_SPI, hdr, sizeof hdr);
}

void     w5500_set_spi_hz(uint32_t hz) { spi_hz = hz; }
uint32_t w5500_spi_hz(void)            { return spi_hz; }
uint32_t w5500_spi_actual_hz(void)     { return spi_actual; }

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

    // Share out the chip's buffer memory: 16 KB for receiving and 16 KB for
    // sending, split between the 8 sockets (each 0, 1, 2, 4, 8 or 16 KB; the
    // chip's default is 2 KB each; no other sizes work, and each direction
    // must total 16 KB). The sockets that move files get the most: SSH's
    // socket 2 (4 KB) and socket 3 (2 KB; also telnet's), and the FTP data
    // socket (4 KB), so data keeps arriving while the SD card is busy writing
    // the last piece; the web server's first socket gets 2 KB, its extra one
    // 1 KB (page requests are small).
    // Sending: the chip has one send out at a time, finished when the PC has
    // acknowledged it, and a PC acknowledges at once only every second packet
    // (a lone packet waits 40-200 ms for its ACK). So a socket that sends a
    // lot needs room for two packets a send (2 KB: one full and one part):
    // both web sockets get 2 KB (the second had 1 KB: 20 KB/s), as do telnet
    // and FTP data. (15 KB in all: the sizes go in powers of two.)
    //                              socket: 0 DHCP  1 ping,DNS  2 SSH  3 telnet/SSH  4 FTP  5 FTP data  6 web  7 web
    static const uint8_t rx_kb[8] = {       1,      1,          4,     2,            1,     4,          2,     1 };
    static const uint8_t tx_kb[8] = {       1,      1,          4,     2,            1,     2,          2,     2 };
    // A size the chip can't use breaks that socket: if the table is ever
    // wrong, use the chip's default (2 KB each) instead
    int rx_sum = 0, tx_sum = 0;
    bool sizes_ok = true;
    for (int n = 0; n < 8; n++) {
        uint8_t r = rx_kb[n], t = tx_kb[n];
        sizes_ok &= (r & (r - 1)) == 0 && r <= 16 && (t & (t - 1)) == 0 && t <= 16;
        rx_sum += r;
        tx_sum += t;
    }
    if (!sizes_ok || rx_sum > 16 || tx_sum > 16) {
        for (int n = 0; n < 8; n++) {
            write8(SOCK_REG(n), SN_RXBUF_SIZE, 2);
            write8(SOCK_REG(n), SN_TXBUF_SIZE, 2);
        }
        return true;
    }
    for (int n = 0; n < 8; n++) {                   // first shrink everything, so the total never passes 16 KB
        write8(SOCK_REG(n), SN_RXBUF_SIZE, 0);
        write8(SOCK_REG(n), SN_TXBUF_SIZE, 0);
    }
    for (int n = 0; n < 8; n++) {
        write8(SOCK_REG(n), SN_RXBUF_SIZE, rx_kb[n]);
        write8(SOCK_REG(n), SN_TXBUF_SIZE, tx_kb[n]);
    }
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
    if (n >= 0 && n < W5500_SOCKETS) tcp_sending[n] = false;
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
    uint8_t want = (mode & 0x0F) == W5500_MODE_UDP ? W5500_SOCK_UDP :
                   (mode & 0x0F) == W5500_MODE_TCP ? W5500_SOCK_INIT : W5500_SOCK_IPRAW;
    absolute_time_t limit = make_timeout_time_ms(100);
    while (w5500_socket_status(n) != want) {
        if (time_reached(limit)) return false;
    }
    return true;
}

bool w5500_sendto(int n, const uint8_t *data, size_t len, const uint8_t ip[4], uint16_t port) {
    if (!present || len == 0 || len > 1024) return false;   // the smallest send buffer is 1 KB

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

bool w5500_send_start(int n, const uint8_t *data, size_t len, const uint8_t ip[4], uint16_t port) {
    if (!present || len == 0 || len > 1024) return false;
    if (read16_stable(SOCK_REG(n), SN_TX_FSR) < len) return false;
    write8(SOCK_REG(n), SN_IR, IR_SEND_OK | IR_TIMEOUT);
    w5500_write(SOCK_REG(n), SN_DIPR, ip, 4);
    write16(SOCK_REG(n), SN_DPORT, port);
    uint16_t wr = read16(SOCK_REG(n), SN_TX_WR);
    w5500_write(SOCK_TXBUF(n), wr, data, len);
    write16(SOCK_REG(n), SN_TX_WR, (uint16_t)(wr + len));
    command(n, CR_SEND);
    return true;
}

int w5500_send_result(int n) {
    if (!present) return -1;
    uint8_t ir = read8(SOCK_REG(n), SN_IR);
    if (ir & IR_SEND_OK) { write8(SOCK_REG(n), SN_IR, IR_SEND_OK); return 1; }
    if (ir & IR_TIMEOUT) { write8(SOCK_REG(n), SN_IR, IR_TIMEOUT); return -1; }
    return 0;
}

void w5500_peer_mac(int n, uint8_t mac[6]) {
    if (present) w5500_read(SOCK_REG(n), SN_DHAR, mac, 6);
    else memset(mac, 0, 6);
}

void w5500_get_retry(uint16_t *time_100us, uint8_t *count) {
    *time_100us = present ? read16(0, REG_RTR) : 0;
    *count = present ? read8(0, REG_RCR) : 0;
}

void w5500_set_retry(uint16_t time_100us, uint8_t count) {
    if (!present) return;
    write16(0, REG_RTR, time_100us);
    write8(0, REG_RCR, count);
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

// ---------------------------------------------------------------------------
// TCP server
// ---------------------------------------------------------------------------

bool w5500_tcp_listen(int n, uint16_t port) {
    if (!w5500_socket_open(n, W5500_MODE_TCP | MR_NO_DELAYED_ACK, port, 0)) return false;
    write8(SOCK_REG(n), SN_KPALVTR, TCP_KEEPALIVE_5S);
    command(n, CR_LISTEN);
    return w5500_socket_status(n) == W5500_SOCK_LISTEN;
}

bool w5500_tcp_connect(int n, const uint8_t ip[4], uint16_t port, uint16_t src_port, uint32_t timeout_ms) {
    if (!w5500_socket_open(n, W5500_MODE_TCP | MR_NO_DELAYED_ACK, src_port, 0)) return false;
    w5500_write(SOCK_REG(n), SN_DIPR, ip, 4);
    write16(SOCK_REG(n), SN_DPORT, port);
    command(n, CR_CONNECT);
    absolute_time_t limit = make_timeout_time_ms(timeout_ms);
    for (;;) {
        uint8_t st = w5500_socket_status(n);
        if (st == W5500_SOCK_ESTABLISHED) return true;
        if (st == W5500_SOCK_CLOSED || time_reached(limit)) break;      // refused, or no answer
        sleep_ms(1);
    }
    w5500_socket_close(n);
    return false;
}

// The same, without waiting: true once the connect is on its way. Watch
// w5500_socket_status(): ESTABLISHED when it's made, CLOSED if it was refused
// (or the time ran out).
bool w5500_tcp_connect_start(int n, const uint8_t ip[4], uint16_t port, uint16_t src_port) {
    if (!w5500_socket_open(n, W5500_MODE_TCP | MR_NO_DELAYED_ACK, src_port, 0)) return false;
    w5500_write(SOCK_REG(n), SN_DIPR, ip, 4);
    write16(SOCK_REG(n), SN_DPORT, port);
    command(n, CR_CONNECT);
    return true;
}

size_t w5500_tcp_available(int n) {
    return present ? read16_stable(SOCK_REG(n), SN_RX_RSR) : 0;
}

bool w5500_socket_info(int n, w5500_socket_info_t *info) {
    memset(info, 0, sizeof *info);
    if (!present || n < 0 || n >= W5500_SOCKETS) return false;
    info->mode = read8(SOCK_REG(n), SN_MR) & 0x0F;
    info->status = read8(SOCK_REG(n), SN_SR);
    info->local_port = read16(SOCK_REG(n), SN_PORT);
    w5500_read(SOCK_REG(n), SN_DIPR, info->remote_ip, 4);
    info->remote_port = read16(SOCK_REG(n), SN_DPORT);
    info->rx_waiting = read16_stable(SOCK_REG(n), SN_RX_RSR);
    uint16_t tx_size = (uint16_t)read8(SOCK_REG(n), SN_TXBUF_SIZE) * 1024u;
    uint16_t tx_free = read16_stable(SOCK_REG(n), SN_TX_FSR);
    info->tx_waiting = tx_free < tx_size ? (uint16_t)(tx_size - tx_free) : 0;
    return true;
}

uint16_t w5500_tx_size(int n) {
    return present ? (uint16_t)(read8(SOCK_REG(n), SN_TXBUF_SIZE) * 1024u) : 0;
}

void w5500_tcp_peer(int n, uint8_t ip[4], uint16_t *port) {
    if (ip)   w5500_read(SOCK_REG(n), SN_DIPR, ip, 4);
    if (port) *port = read16(SOCK_REG(n), SN_DPORT);
}

size_t w5500_tcp_recv(int n, uint8_t *data, size_t max) {
    if (!present || max == 0) return 0;
    uint16_t avail = read16_stable(SOCK_REG(n), SN_RX_RSR);
    if (avail == 0) return 0;
    size_t take = avail < max ? avail : max;
    uint16_t rd = read16(SOCK_REG(n), SN_RX_RD);
    w5500_read(SOCK_RXBUF(n), rd, data, take);                  // the chip wraps the pointer in its buffer
    write16(SOCK_REG(n), SN_RX_RD, (uint16_t)(rd + take));
    command(n, CR_RECV);
    return take;
}

bool w5500_tcp_sending(int n) {
    if (!tcp_sending[n]) return false;
    // The chip must finish one SEND (the other end has acknowledged the data)
    // before the next is given
    uint8_t ir = read8(SOCK_REG(n), SN_IR);
    if (ir & (IR_SEND_OK | IR_TIMEOUT)) {
        write8(SOCK_REG(n), SN_IR, ir & (IR_SEND_OK | IR_TIMEOUT));
        tcp_sending[n] = false;                                 // on a timeout the chip closes the socket itself
    }
    return tcp_sending[n];
}

size_t w5500_tcp_send(int n, const uint8_t *data, size_t len) {
    if (!present || len == 0 || w5500_tcp_sending(n)) return 0;
    uint16_t room = read16_stable(SOCK_REG(n), SN_TX_FSR);
    size_t take = len < room ? len : room;
    if (take == 0) return 0;
    uint16_t wr = read16(SOCK_REG(n), SN_TX_WR);
    w5500_write(SOCK_TXBUF(n), wr, data, take);
    write16(SOCK_REG(n), SN_TX_WR, (uint16_t)(wr + take));
    command(n, CR_SEND);
    tcp_sending[n] = true;
    return take;
}

void w5500_tcp_disconnect(int n) {
    if (!present) return;
    uint8_t st = w5500_socket_status(n);
    if (st == W5500_SOCK_ESTABLISHED || st == W5500_SOCK_CLOSE_WAIT) {
        command(n, CR_DISCON);
        absolute_time_t limit = make_timeout_time_ms(250);      // give the goodbye a moment to go out
        while (w5500_socket_status(n) != W5500_SOCK_CLOSED && !time_reached(limit)) sleep_ms(2);
    }
    w5500_socket_close(n);
}
