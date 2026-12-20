#ifndef W5500_H
#define W5500_H

// WIZnet W5500 Ethernet controller on the shared SPI0 bus (decoder slot 7,
// SPI_CS7), reset on GPIO27, interrupt on GPIO26 (not used: shred OS polls).
//
// Low-level access only: registers, the PHY, and sockets (UDP, IP raw, and
// TCP as a server or client). net.c builds the network setup, DHCP, DNS and
// ping on top of it; the servers (telnetd.c, sshd.c, ftpd.c, httpd.c), ntp.c
// and radio.c use the sockets.
// The W5500 answers pings by itself once it has an IP address.
// Core 0 only (the SPI0 bus has no lock).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SPI speed at start-up. SPI0 divides 126 MHz by an even number, so the steps
// near here are 15.75, 21 and 31.5 MHz. 21 MHz is the fastest that passes
// 'net spi' on this board: 31.5 MHz gives a few errors per 6,000 checks (the
// chip itself is guaranteed to 33.3 MHz; the header and module wiring are the
// limit). 'net spi MHZ' tries a speed while running.
#ifndef W5500_SPI_HZ
#define W5500_SPI_HZ        21000000
#endif

#define W5500_SOCKETS       8           // 2 KB TX + 2 KB RX buffer each (the reset default)

// Socket modes (Sn_MR)
#define W5500_MODE_TCP      0x01
#define W5500_MODE_UDP      0x02
#define W5500_MODE_IPRAW    0x03

// Socket status (Sn_SR)
#define W5500_SOCK_CLOSED   0x00
#define W5500_SOCK_INIT     0x13        // TCP: opened
#define W5500_SOCK_LISTEN   0x14        // TCP: waiting for a connection
#define W5500_SOCK_ESTABLISHED 0x17     // TCP: connected
#define W5500_SOCK_CLOSE_WAIT  0x1C     // TCP: the other end has closed
#define W5500_SOCK_UDP      0x22
#define W5500_SOCK_IPRAW    0x32

// Hardware reset, then check the version register and set retry timing.
// Returns true if a W5500 answered.
bool     w5500_init(void);
bool     w5500_present(void);           // the last w5500_init() found the chip
uint8_t  w5500_version(void);           // VERSIONR (0x04 for a W5500)

// SPI speed: the speed asked for (changes take effect at once), and the speed
// SPI0 actually gave on the last access
void     w5500_set_spi_hz(uint32_t hz);
uint32_t w5500_spi_hz(void);
uint32_t w5500_spi_actual_hz(void);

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

// The same in two halves, so several sockets can wait at once ('netscan'):
// start the send, then ask until it is 1 (gone: the address answered ARP)
// or -1 (no answer); 0 = still waiting.
bool     w5500_send_start(int n, const uint8_t *data, size_t len, const uint8_t ip[4], uint16_t port);
int      w5500_send_result(int n);
// The MAC address ARP found for the socket's last send (all zero if none)
void     w5500_peer_mac(int n, uint8_t mac[6]);
// ARP/TCP retry time (100 us units) and count, for every socket
void     w5500_get_retry(uint16_t *time_100us, uint8_t *count);
void     w5500_set_retry(uint16_t time_100us, uint8_t count);

// Receive one datagram if one is waiting. Copies up to 'max' bytes (the rest
// of a longer one is dropped) and returns its full length, or -1 if none.
// 'ip'/'port' (may be NULL) get the sender; port is 0 for IP raw.
int      w5500_recvfrom(int n, uint8_t *data, size_t max, uint8_t ip[4], uint16_t *port);

// ---- TCP server (the W5500 does the TCP itself: connecting, resending,
// flow control) ----

// Open socket n for TCP and wait for a connection on 'port'. One client at a
// time: others are refused while one is connected.
bool     w5500_tcp_listen(int n, uint16_t port);

// Connect socket n out to ip:port, from local port src_port. Waits up to
// timeout_ms. (FTP's "active" mode: the server connects back to the client.)
bool     w5500_tcp_connect(int n, const uint8_t ip[4], uint16_t port, uint16_t src_port, uint32_t timeout_ms);
bool     w5500_tcp_connect_start(int n, const uint8_t ip[4], uint16_t port, uint16_t src_port);   // (no waiting: watch the status)

// The other end's address (valid once the status is ESTABLISHED)
void     w5500_tcp_peer(int n, uint8_t ip[4], uint16_t *port);

// Bytes waiting from the other end: copies up to 'max' and returns how many
// (0 if none)
size_t   w5500_tcp_recv(int n, uint8_t *data, size_t max);

size_t   w5500_tcp_available(int n);    // bytes waiting, without taking them

// Hand the chip up to 'len' bytes to send. Returns how many it took: 0 while
// the previous send is still going out or its buffer (2 KB) is full, so call
// again later with the rest. Doesn't wait.
size_t   w5500_tcp_send(int n, const uint8_t *data, size_t len);
bool     w5500_tcp_sending(int n);      // the last send hasn't finished yet
uint16_t w5500_tx_size(int n);         // the socket's send buffer, bytes

// Close the connection politely (the other end is told), then the socket
void     w5500_tcp_disconnect(int n);

// Raw register access (for diagnostics). block: 0 = common registers,
// What a socket is doing, for 'netstat'
typedef struct {
    uint8_t  mode;              // W5500_MODE_* (low 4 bits of Sn_MR), 0 = closed
    uint8_t  status;            // W5500_SOCK_*
    uint16_t local_port;
    uint8_t  remote_ip[4];      // TCP: the other end; UDP: where it last sent to
    uint16_t remote_port;
    uint16_t rx_waiting;        // received, not read yet (bytes)
    uint16_t tx_waiting;        // handed over, not sent yet (bytes)
} w5500_socket_info_t;
bool w5500_socket_info(int n, w5500_socket_info_t *info);

// 4n+1 = socket n registers, 4n+2 = socket n TX buffer, 4n+3 = RX buffer.
void     w5500_read(uint8_t block, uint16_t addr, uint8_t *buf, size_t len);
void     w5500_write(uint8_t block, uint16_t addr, const uint8_t *buf, size_t len);

#endif // W5500_H
