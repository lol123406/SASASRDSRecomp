/* Local multiplayer (docs/LOCAL_MULTIPLAYER.md): the DS wireless service the ARM7 runs (NitroSDK
 * WM, PXI tag 10) reimplemented natively (wm7.c) on UDP, so the game's own multi-card wireless
 * play works between devices on a LAN, or over the internet through a VPN (peer addresses).
 *
 * Platform side: sasr_net_load() once before sasr_boot() names the settings file (network.txt:
 * this device's wireless MAC address, the discovery port, peer addresses); options may add peers
 * or override the port afterwards. Everything else runs inside the runtime on the game thread. */
#ifndef SASR_NET_H
#define SASR_NET_H

#include "sasr/cpu.h"

#define SASR_NET_PORT 47652     /* default UDP discovery port (beacons, probes) */
#define SASR_NET_MAX_PEERS 16

/* Load (or create with a new random MAC) the network settings file; NULL = random MAC, defaults. */
void sasr_net_load(const char *path);
void sasr_net_add_peer(const char *addr);   /* "host" or "host:port" (VPN: the other device's address) */
void sasr_net_set_port(u16 port);           /* discovery port this instance listens on */
void sasr_net_set_mac_salt(u32 salt);       /* a second instance on one PC (host -netid N) */
void sasr_net_get_mac(u8 mac[6]);
/* Optional platform hook: the service opened (1) / closed (0) its sockets. Android holds a Wi-Fi
 * multicast lock meanwhile (many devices drop LAN broadcasts, so the games list stays empty). */
extern void (*g_sasr_net_power)(int on);
extern int g_sasr_wm7_trace;                /* log: 1 = WM commands / records, 2 = + every packet (host: SASR_WM7_TRACE) */

/* ARM7 side (arm7hle.c / sched.c). */
void sasr_wm7_reset(void);                  /* boot: writes the MAC + allowed channels for the ARM9 */
void sasr_wm7_command(u32 buf);             /* PXI tag 10 word from the ARM9 = command buffer address */
extern int g_sasr_wm7_active;               /* nonzero while the service has work (sched calls tick) */
void sasr_wm7_tick(u32 line);               /* every scanline while active */

/* UDP layer (net_udp.c). Handles are small ints, addresses host-order IPv4. */
u64 sasr_net_ms(void);
int sasr_udp_open(u16 port, int shared);    /* port 0 = any; shared = SO_REUSEADDR; -1 on failure */
u16 sasr_udp_local_port(int h);
void sasr_udp_close(int h);
int sasr_udp_send(int h, u32 ip, u16 port, const void *buf, int len);
int sasr_udp_recv(int h, void *buf, int cap, u32 *ip, u16 *port);   /* -1 = nothing waiting */
u32 sasr_udp_resolve(const char *host);     /* 0 = unknown */
const char *sasr_ip_str(u32 ip, char *buf); /* buf: 16 bytes */

#endif
