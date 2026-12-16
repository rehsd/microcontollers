#ifndef NET_H
#define NET_H

// Networking on the W5500 (w5500.c): address setup (DHCP by default, or a
// static address), a small DNS resolver and ping.
//
// The MAC address is made from the RP2350's unique board ID (a "locally
// administered" address, 02:xx:xx:xx:xx:xx), so it stays the same on each board.
// Once the W5500 has an IP address it answers pings by itself, even while a
// command is running.
//
// Console: net, net dhcp, net ip ..., net reset, ping HOST [COUNT]
// Core 0 only.

#include <stdbool.h>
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

// Console: 'net ...' and 'ping ...'. Returns true if the line was handled.
bool net_handle(const char *line);

#endif // NET_H
