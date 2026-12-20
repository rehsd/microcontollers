#ifndef NET_H
#define NET_H

// Networking on the W5500 (w5500.c): address setup (DHCP by default, or a
// static address saved in \CONFIG\NETWORK.CFG), a small DNS resolver, ping,
// netstat and netscan.
//
// The MAC address is made from the RP2350's unique board ID (a "locally
// administered" address, 02:xx:xx:xx:xx:xx), so it stays the same on each board.
// Once the W5500 has an IP address it answers pings by itself, even while a
// command is running.
//
// Console: net, net dhcp, net ip ..., net reset, net spi, net probe,
// ping HOST [COUNT], netstat [-a], netscan [RANGE] [-r]
// Core 0 only.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reset the W5500, set the MAC and start DHCP (it finishes in the background
// through net_task once the cable is plugged in). Prints one start-up line.
void net_init(void);

// Call regularly from the main loop: watches the link and runs DHCP
void net_task(void);

void net_get_mac(uint8_t mac[6]);
bool net_ready(void);                   // the W5500 has an IP address and the link is up

// Look up a host name (or parse a dotted address). Blocks up to ~3 s.
bool net_resolve(const char *name, uint8_t ip[4]);

// All the addresses a name has (up to max): pool.ntp.org gives four. The count, 0 if none.
int net_resolve_all(const char *name, uint8_t ips[][4], int max);

// Run while 'netscan' waits, so the servers and consoles keep going
void net_set_idle_hook(void (*fn)(void));

// Console: 'net ...', 'ping ...', 'netstat', 'netscan'. Returns true if the line was handled.
bool net_handle(const char *line);
// Try a W5500 SPI speed: kept if the chip reads and writes correctly at it,
// otherwise the old one comes back. 'msg' says what happened. (Not saved.)
bool net_spi_try(uint32_t hz, char *msg, size_t n);

// For shredx's Settings
typedef struct {
    bool        found, link, link_100m;     // the W5500; the cable
    bool        is_static, have_ip;         // a static address (else DHCP); an address yet
    uint8_t     mac[6], ip[4], mask[4], gw[4], dns[4];
    const char *how;                        // "static", "DHCP", "DHCP, looking for a server"...
} net_info_t;
void net_get_info(net_info_t *info);
bool net_parse_ip(const char *s, uint8_t ip[4]);    // dotted text
int  net_mask_bits(const uint8_t mask[4]);          // 255.255.255.0 -> 24; -1 if not a mask
// A static address (saved in \CONFIG\NETWORK.CFG, as 'net ip'), or DHCP again
// (as 'net dhcp', not waiting). NULL if done, else why not; *saved: written
// to the card.
const char *net_use_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4], const uint8_t dns[4],
                           bool *saved);
const char *net_use_dhcp(bool *saved);

#endif // NET_H
