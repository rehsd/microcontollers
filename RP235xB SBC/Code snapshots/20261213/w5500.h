#ifndef W5500_H
#define W5500_H

// WIZnet W5500 Ethernet controller on the shared SPI0 bus (decoder slot 7,
// SPI_CS7), reset on GPIO27, interrupt on GPIO26 (not used: shred OS polls).
//
// Low-level access only: registers, the PHY, and simple sockets (UDP and IP
// raw). net.c builds the network setup, DHCP, DNS and ping on top of it.
// The W5500 answers pings by itself once it has an IP address.
// Core 0 only (the SPI0 bus has no lock).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef W5500_SPI_HZ
#define W5500_SPI_HZ        20000000    // the chip allows more; 20 MHz is safe over a header and module
#endif

#define W5500_SOCKETS       8           // 2 KB TX + 2 KB RX buffer each (the reset default)

// Socket modes (Sn_MR)
#define W5500_MODE_UDP      0x02
#define W5500_MODE_IPRAW    0x03

// Socket status (Sn_SR)
#define W5500_SOCK_CLOSED   0x00
#define W5500_SOCK_UDP      0x22
#define W5500_SOCK_IPRAW    0x32

// Hardware reset, then check the version register and set retry timing.
// Returns true if a W5500 answered.
bool     w5500_init(void);
bool     w5500_present(void);           // the last w5500_init() found the chip
uint8_t  w5500_version(void);           // VERSIONR (0x04 for a W5500)

// Addresses (4 bytes for IPs, 6 for the MAC)
void     w5500_set_mac(const uint8_t mac[6]);
void     w5500_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]);
void     w5500_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4]);

// PHY
bool     w5500_link_up(void);
bool     w5500_link_100m(void);         // only meaningful with the link up
bool     w5500_link_full_duplex(void);

// Sockets (n = 0..7). Opening closes it first.
bool     w5500_socket_open(int n, uint8_t mode, uint16_t port, uint8_t ipraw_proto);
void     w5500_socket_close(int n);
uint8_t  w5500_socket_status(int n);

// Send one datagram (UDP: to ip:port; IP raw: to ip, port ignored). Waits
// until it has gone or the ARP/retry timeout passes. Returns false on timeout.
bool     w5500_sendto(int n, const uint8_t *data, size_t len, const uint8_t ip[4], uint16_t port);

// Receive one datagram if one is waiting. Copies up to 'max' bytes (the rest
// of a longer one is dropped) and returns its full length, or -1 if none.
// 'ip'/'port' (may be NULL) get the sender; port is 0 for IP raw.
int      w5500_recvfrom(int n, uint8_t *data, size_t max, uint8_t ip[4], uint16_t *port);

// Raw register access (for diagnostics). block: 0 = common registers,
// 4n+1 = socket n registers, 4n+2 = socket n TX buffer, 4n+3 = RX buffer.
void     w5500_read(uint8_t block, uint16_t addr, uint8_t *buf, size_t len);
void     w5500_write(uint8_t block, uint16_t addr, const uint8_t *buf, size_t len);

#endif // W5500_H
