/* The DS ARM7's wireless service (NitroSDK WM, PXI tag 10) reimplemented natively on UDP, so the
 * game's multi-card wireless play runs between devices on a LAN or a VPN. Reverse engineering and
 * the record layouts: docs/LOCAL_MULTIPLAYER.md. The game's session code and the SDK's WM ARM9
 * library run unchanged; this file answers their commands like the ARM7 would:
 *
 *  - Commands: the ARM9 sends the address of a 0x100-byte command buffer (u16 apiid, u32 args);
 *    it is handled at once and bit 15 of its apiid is set (= buffer free again).
 *  - Status: the shared WMStatus block (address from WM_Initialize) carries the WM state and the
 *    fields the ARM9 library reads directly (state, MP sizes, child bitmap, own AID...).
 *  - Callbacks: records (WMCallback family, port send/receive, indications) are queued and handed
 *    to the ARM9 one at a time through the ARM7->ARM9 FIFO (tag 10 + address). The ARM9 receive
 *    handler sets bit 15 of a record's apiid when done with it; the next record follows then.
 *
 * Transport (UDP, all multi-byte fields little endian): a parent sends beacons (game info) to the
 * LAN broadcast address, to configured peers (VPN) and to whoever probed it; children connect with
 * a request/ack, then data flows per WM port: ports 8-15 reliable and ordered (sequence numbers,
 * acks, resends), ports 0-7 sent once. Keepalives detect a vanished device. The network is polled
 * on the game thread every few scanlines; nothing here blocks. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/net.h"

/* ---------------------------------------------------------------- WM constants */
enum { ST_READY = 0, ST_STOP = 1, ST_IDLE = 2, ST_SCAN = 5, ST_CONNECT = 6, ST_PARENT = 7, ST_CHILD = 8,
       ST_MP_PARENT = 9, ST_MP_CHILD = 10 };
enum { API_INITIALIZE = 0, API_RESET = 1, API_END = 2, API_ENABLE = 3, API_DISABLE = 4, API_POWER_ON = 5,
       API_POWER_OFF = 6, API_SET_P_PARAM = 7, API_START_PARENT = 8, API_END_PARENT = 9, API_END_SCAN = 0x0B,
       API_START_CONNECT = 0x0C, API_DISCONNECT = 0x0D, API_START_MP = 0x0E, API_SET_MP_DATA = 0x0F,
       API_END_MP = 0x10, API_SET_GAMEINFO = 0x18, API_MEASURE_CHANNEL = 0x1E, API_SET_ENTRY = 0x21,
       API_START_SCAN_EX = 0x26, API_INDICATION = 0x80, API_PORT_SEND = 0x81, API_PORT_RECV = 0x82 };
enum { SC_PARENT_START = 0, SC_PARENT_NOT_FOUND = 4, SC_PARENT_FOUND = 5, SC_CONNECT_START = 6,
       SC_CONNECTED = 7, SC_DISCONNECTED = 9, SC_MP_START = 10, SC_BEACON_RECV = 16, SC_PORT_SEND = 20,
       SC_PORT_RECV = 21, SC_DISCONNECTED_FROM_MYSELF = 26 };
enum { ERR_SUCCESS = 0, ERR_FAILED = 1, ERR_ILLEGAL_STATE = 3, ERR_NO_ENTRY = 11, ERR_OVER_MAX_ENTRY = 12 };

/* WMStatus fields the ARM9 library reads (docs/LOCAL_MULTIPLAYER.md "Status fields"). */
#define S_STATE     0x000u
#define S_MP_FLAG   0x00Cu
#define S_MP_SEND   0x03Cu
#define S_MP_RECV   0x03Eu
#define S_RECV_SIZE 0x072u
#define S_SEND_BUF  0x07Cu
#define S_LINK      0x0BCu
#define S_CHILD_OK  0x0C6u
#define S_PPARAM    0x0E8u
#define S_CHILDMAP  0x182u
#define S_AID       0x188u
#define STATUS_SIZE 0x800u

#define ALLOWED_CHANNELS 0x1041u   /* bit n = channel n+1: channels 1, 7, 13 like a DS */
#define MAC_ADDR  0x027FFCF4u      /* OS_GetMacAddress */
#define CHAN_ADDR 0x027FFCFAu      /* WM_GetAllowedChannel */

/* ---------------------------------------------------------------- settings */
static u8 s_mac[6] = { 0x00, 0x09, 0xBF, 0x53, 0x41, 0x52 };
static u16 s_disc_port = SASR_NET_PORT;
static struct { u32 ip; u16 port; } s_peers[SASR_NET_MAX_PEERS];
static int s_npeers;

/* ---------------------------------------------------------------- wire protocol */
#define MAGIC 0x31575253u          /* "SRW1" */
enum { P_BEACON = 1, P_PROBE, P_CONN_REQ, P_CONN_ACK, P_DISC, P_DATA, P_ACK, P_PING };
#define HDR 12                      /* u32 magic, u8 type, u8 0, u16 payload length, u32 sender session */
#define MAXDATA 0x200u
#define TXWIN 128
#define RXWIN 64
#define MAX_LINKS 8                 /* parent: aids 1..7 (the game uses up to 3); child: [0] = parent */
#define USER_MAX 0x70u

typedef struct { u16 seq, len; u8 port; u8 tries; u64 sent; u8 data[MAXDATA]; } TxPkt;
typedef struct { u8 have, port; u16 len; u8 data[MAXDATA]; } RxPkt;

typedef struct {
    int used;
    u32 ip; u16 port;
    u32 sid;                        /* the other side's session id */
    u8 mac[6], aid;
    u8 ssid[24];
    u64 last_rx, last_tx;
    u16 tx_seq;                     /* next sequence number to give */
    int txn;                        /* unacked reliable packets, oldest first */
    TxPkt txq[TXWIN];
    u16 rx_next;                    /* next sequence number to deliver */
    RxPkt rx[RXWIN];                /* by seq % RXWIN, for seq in [rx_next, rx_next + RXWIN) */
    int ack_due;
    u32 rtt;                        /* smoothed round trip, ms */
} Link;

typedef struct {                    /* a parent heard while scanning */
    int used;
    u32 ip; u16 port; u32 sid;
    u64 last;
    u8 mac[6];
    u32 ggid; u16 tgid;
    u8 attr, channel, max_entry, nchild, ulen, entry;
    u16 period, pmax, cmax;
    u8 user[USER_MAX];
} Seen;
#define MAX_SEEN 8

/* ---------------------------------------------------------------- ARM9-bound records */
enum { K_CTRL, K_PORTDATA };
typedef struct {
    u8 kind;
    u16 reclen, datalen;
    u16 ptr_off;                    /* record offset of the data pointer (0 = none) */
    u32 dest;                       /* data goes here (0 = the slot's data area) */
    u8 rec[0x100];
    u8 data[0x400];
} Event;
#define EVQ 96

static struct {
    int inited;
    u32 wm7buf, status, fifo, slot;
    int slot_busy;
    u32 sid;
    int sock_disc, sock_sess;
    u64 next_net;
    /* parent */
    u8 pparam[0x40];
    u8 user[USER_MAX]; u8 ulen;
    u32 ggid; u16 tgid; u8 attr; int entry;
    u16 pmax, cmax, period; u8 max_entry, channel;
    u64 next_beacon;
    struct { u32 ip; u16 port; u64 until; } probers[8];
    /* child */
    u8 my_aid;
    int connecting; u64 conn_deadline, conn_next; u32 conn_nonce; int conn_seen;
    u8 conn_ssid[24]; u16 conn_tgid;
    /* scan */
    int scanning; u64 scan_done, next_probe; u32 scan_buf; u16 scan_size, scan_chlist; u8 scan_bssid[6];
    Seen seen[MAX_SEEN];
    /* MP */
    int mp;
} W;

static Link s_links[MAX_LINKS];
static Event s_evq[EVQ];
static int s_evh, s_evn;
int g_sasr_wm7_active;
int g_sasr_wm7_trace = -1;          /* -1 = from SASR_WM7_TRACE (host); 1 = records, 2 = + packets */
static int trace(void)
{
    if (g_sasr_wm7_trace < 0) { const char *t = getenv("SASR_WM7_TRACE"); g_sasr_wm7_trace = t && *t ? atoi(t) : 0; }
    return g_sasr_wm7_trace;
}
void (*g_sasr_net_power)(int on);
static int s_power;

/* ---------------------------------------------------------------- small helpers */
static void put16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { put16(p, v); put16(p + 2, v >> 16); }
static u32 get16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static u32 get32(const u8 *p) { return get16(p) | (get16(p + 2) << 16); }
static void gcopy_in(u8 *dst, u32 src, u32 n) { for (u32 i = 0; i < n; i++) dst[i] = (u8)rd8(src + i); }
static void gcopy_out(u32 dst, const u8 *src, u32 n) { for (u32 i = 0; i < n; i++) wr8(dst + i, src[i]); }
static int is_parent(void) { u32 s = W.status ? rd16(W.status) : 0; return s == ST_PARENT || s == ST_MP_PARENT; }
static int is_child(void) { u32 s = W.status ? rd16(W.status) : 0; return s == ST_CHILD || s == ST_MP_CHILD; }
static int state(void) { return W.status ? (int)rd16(W.status) : ST_READY; }
static void set_state(int st) { if (W.status) wr16(W.status + S_STATE, (u32)st); }
static int seq_lt(u16 a, u16 b) { return (s16)(a - b) < 0; }
static const char *mac_str(const u8 *m, char *b)
{
    snprintf(b, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

/* ---------------------------------------------------------------- settings file */
static void parse_peer(const char *s)
{
    char host[128];
    u16 port = SASR_NET_PORT;
    snprintf(host, sizeof host, "%s", s);
    char *colon = strrchr(host, ':');
    if (colon) { port = (u16)atoi(colon + 1); *colon = 0; }
    u32 ip = sasr_udp_resolve(host);
    char b[16];
    if (!ip) { SLOG_W("net: peer %s: unknown address", s); return; }
    if (s_npeers >= SASR_NET_MAX_PEERS) return;
    for (int i = 0; i < s_npeers; i++) if (s_peers[i].ip == ip && s_peers[i].port == port) return;
    s_peers[s_npeers].ip = ip;
    s_peers[s_npeers].port = port ? port : SASR_NET_PORT;
    s_npeers++;
    SLOG_I("net: peer %s:%u", sasr_ip_str(ip, b), port);
}

void sasr_net_add_peer(const char *addr) { if (addr && *addr) parse_peer(addr); }
void sasr_net_set_port(u16 port) { if (port) s_disc_port = port; }
void sasr_net_get_mac(u8 mac[6]) { memcpy(mac, s_mac, 6); }
void sasr_net_set_mac_salt(u32 salt)
{
    s_mac[3] ^= (u8)(salt >> 16); s_mac[4] ^= (u8)(salt >> 8); s_mac[5] ^= (u8)salt;
}

static void random_mac(void)
{
    u32 r = (u32)sasr_net_ms() * 2654435761u ^ (u32)(size_t)&r ^ (u32)rand();
    s_mac[0] = 0x00; s_mac[1] = 0x09; s_mac[2] = 0xBF;   /* Nintendo's OUI, like a DS */
    s_mac[3] = (u8)(r >> 16); s_mac[4] = (u8)(r >> 8); s_mac[5] = (u8)r;
}

void sasr_net_load(const char *path)
{
    int have_mac = 0;
    FILE *f = path ? fopen(path, "r") : NULL;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == '\n' || !*p) continue;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = p, *v = eq + 1;
            for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
            while (*v == ' ' || *v == '\t') v++;
            for (char *e = v + strlen(v); e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
            if (!strcmp(k, "mac")) {
                unsigned m[6];
                if (sscanf(v, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
                    for (int i = 0; i < 6; i++) s_mac[i] = (u8)m[i];
                    have_mac = 1;
                }
            } else if (!strcmp(k, "port")) {
                int pt = atoi(v);
                if (pt > 0 && pt < 65536) s_disc_port = (u16)pt;
            } else if (!strcmp(k, "peer")) {
                parse_peer(v);
            }
        }
        fclose(f);
    }
    if (!have_mac) {
        random_mac();
        if (path && !f) {
            FILE *o = fopen(path, "w");
            if (o) {
                char b[18];
                fprintf(o, "# Local multiplayer settings (docs/LOCAL_MULTIPLAYER.md)\n"
                           "# mac: this device's wireless address in the game, made once at random.\n"
                           "# Every device needs its own: do not copy this file to another device.\n"
                           "mac = %s\n"
                           "# port: UDP port used to find games; the same on every device.\n"
                           "port = %u\n"
                           "# peer: another device to reach directly, for play over a VPN (Tailscale,\n"
                           "# ZeroTier, ...) or a network that blocks broadcasts. One line per device:\n"
                           "# peer = 100.64.0.2\n", mac_str(s_mac, b), s_disc_port);
                fclose(o);
            }
        }
    }
    char b[18];
    SLOG_I("net: MAC %s, discovery port %u, %d peer(s)", mac_str(s_mac, b), s_disc_port, s_npeers);
}

/* ---------------------------------------------------------------- record queue */
static Event *ev_new(int kind, u16 api, u16 err, u16 reclen)
{
    if (s_evn >= EVQ) { sasr_log_once(0x5A770001u, "wm7: callback queue full, record %02X dropped", api); return NULL; }
    Event *e = &s_evq[(s_evh + s_evn) % EVQ];
    memset(e, 0, offsetof(Event, data));
    e->kind = (u8)kind;
    e->reclen = reclen;
    put16(e->rec + 0, api);
    put16(e->rec + 2, err);
    return e;
}
static void ev_push(void) { s_evn++; g_sasr_wm7_active = 1; }
static int ev_room(int n) { return s_evn + n <= EVQ - 8; }   /* keep room for control records */

static void reply_simple(u16 api, u16 err)
{
    if (ev_new(K_CTRL, api, err, 0x10)) ev_push();
}

static int mp_running(void) { int s = state(); return s == ST_MP_PARENT || s == ST_MP_CHILD; }

/* The next record to the ARM9, when it is done with the last one. */
static void deliver(void)
{
    if (!W.inited || !W.slot) return;
    if (W.slot_busy) {
        if (!(rd16(W.slot) & 0x8000u)) return;
        W.slot_busy = 0;
    }
    while (s_evn) {
        Event *e = &s_evq[s_evh];
        s_evh = (s_evh + 1) % EVQ;
        s_evn--;
        if (e->kind == K_PORTDATA && !mp_running()) continue;
        u32 dest = e->dest ? e->dest : W.slot + 0x100u;
        if (e->datalen) gcopy_out(dest, e->data, e->datalen);
        if (e->ptr_off) put32(e->rec + e->ptr_off, dest);
        gcopy_out(W.slot, e->rec, e->reclen);
        W.slot_busy = 1;
        if (trace() && e->kind == K_CTRL && get16(e->rec) < 0x80)
            SLOG_I("wm7: -> rec %02X err %u sc %u", get16(e->rec), get16(e->rec + 2), get16(e->rec + (get16(e->rec) >= 0x80 || get16(e->rec) == API_START_MP ? 4 : 8)));
        sasr_ipc_fifo_push_to_arm9(10u | (W.slot << 6));
        return;
    }
}

/* ---------------------------------------------------------------- packets */
static void send_to(int sock, u32 ip, u16 port, int type, const u8 *payload, int len)
{
    u8 b[HDR + MAXDATA + 64];
    if (len > (int)sizeof b - HDR) return;
    put32(b, MAGIC);
    b[4] = (u8)type; b[5] = 0;
    put16(b + 6, (u32)len);
    put32(b + 8, W.sid);
    if (len) memcpy(b + HDR, payload, (size_t)len);
    sasr_udp_send(sock, ip, port, b, HDR + len);
}
static void send_link(Link *l, int type, const u8 *payload, int len)
{
    send_to(W.sock_sess, l->ip, l->port, type, payload, len);
    l->last_tx = sasr_net_ms();
}

static int beacon_payload(u8 *p)
{
    put32(p + 0, W.ggid);
    put16(p + 4, W.tgid);
    memcpy(p + 6, s_mac, 6);
    p[12] = W.attr; p[13] = W.channel;
    put16(p + 14, W.period);
    put16(p + 16, W.pmax);
    put16(p + 18, W.cmax);
    p[20] = W.max_entry;
    int n = 0;
    for (int i = 1; i < MAX_LINKS; i++) n += s_links[i].used;
    p[21] = (u8)n;
    p[22] = W.ulen;
    p[23] = (u8)W.entry;
    memcpy(p + 24, W.user, W.ulen);
    return 24 + W.ulen;
}

static void send_beacons(u64 now)
{
    u8 p[24 + USER_MAX];
    int n = beacon_payload(p);
    send_to(W.sock_sess, 0xFFFFFFFFu, s_disc_port, P_BEACON, p, n);
    for (int i = 0; i < s_npeers; i++) send_to(W.sock_sess, s_peers[i].ip, s_peers[i].port, P_BEACON, p, n);
    for (int i = 0; i < 8; i++)
        if (W.probers[i].until > now) send_to(W.sock_sess, W.probers[i].ip, W.probers[i].port, P_BEACON, p, n);
    for (int i = 1; i < MAX_LINKS; i++)
        if (s_links[i].used) send_link(&s_links[i], P_BEACON, p, n);
}

/* ---------------------------------------------------------------- links */
static void link_init(Link *l, u32 ip, u16 port, u32 sid, const u8 *mac, u8 aid)
{
    memset(l, 0, sizeof *l);
    l->used = 1;
    l->ip = ip; l->port = port; l->sid = sid;
    memcpy(l->mac, mac, 6);
    l->aid = aid;
    l->last_rx = l->last_tx = sasr_net_ms();
    l->rtt = 100;
}

static Link *link_from(u32 ip, u16 port)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (s_links[i].used && s_links[i].ip == ip && s_links[i].port == port) return &s_links[i];
    return NULL;
}

static void link_send_data(Link *l, u8 port, const u8 *data, u16 len)
{
    u8 p[4 + MAXDATA];
    p[0] = is_parent() ? 0 : W.my_aid;
    p[1] = port;
    u16 seq = 0;
    if (port >= 8) {
        if (l->txn >= TXWIN) {
            sasr_log_once(0x5A770002u, "wm7: reliable send queue to aid %u full, packet dropped", l->aid);
            return;
        }
        seq = l->tx_seq++;
        TxPkt *t = &l->txq[l->txn++];
        t->seq = seq; t->len = len; t->port = port; t->tries = 1; t->sent = sasr_net_ms();
        memcpy(t->data, data, len);
    }
    put16(p + 2, seq);
    memcpy(p + 4, data, len);
    send_link(l, P_DATA, p, 4 + len);
}

/* Port receive record for the ARM9 (sender aid, its MAC). */
static int queue_port_recv(Link *l, u8 port, const u8 *data, u16 len)
{
    if (trace() >= 2)
        SLOG_I("wm7: recv port %u from aid %u size %u: %08X %08X", port, l->aid, len, len >= 4 ? get32(data) : 0u, len >= 8 ? get32(data + 4) : 0u);
    if (!ev_room(1)) return 0;
    Event *e = ev_new(K_PORTDATA, API_PORT_RECV, ERR_SUCCESS, 0x44);
    if (!e) return 0;
    put16(e->rec + 0x04, SC_PORT_RECV);
    put16(e->rec + 0x06, port);
    e->ptr_off = 0x0C;
    put16(e->rec + 0x10, len);
    put16(e->rec + 0x12, is_parent() ? l->aid : 0u);
    memcpy(e->rec + 0x14, l->mac, 6);
    put16(e->rec + 0x20, is_parent() ? 0u : W.my_aid);
    put16(e->rec + 0x40, is_parent() ? W.pmax : W.cmax);
    put16(e->rec + 0x42, is_parent() ? W.cmax : W.pmax);
    memcpy(e->data, data, len);
    e->datalen = len;
    ev_push();
    return 1;
}

/* In-order reliable packets to the ARM9 while MP runs (held until then: data sent right after a
 * connection arrives before the child has started MP, like WM's resent sequential ports). */
static void link_drain(Link *l)
{
    if (!mp_running()) return;
    for (;;) {
        RxPkt *r = &l->rx[l->rx_next % RXWIN];
        if (!r->have) break;
        if (!queue_port_recv(l, r->port, r->data, r->len)) break;
        r->have = 0;
        l->rx_next++;
    }
}

static void link_ack(Link *l)
{
    u16 next = l->rx_next;
    for (int i = 0; i < RXWIN && l->rx[next % RXWIN].have; i++) next++;
    u8 p[4] = { 0, 0, 0, 0 };
    put16(p + 2, next);
    send_link(l, P_ACK, p, 4);
    l->ack_due = 0;
}

static void link_on_ack(Link *l, u16 next, u64 now)
{
    int k = 0;
    while (k < l->txn && seq_lt(l->txq[k].seq, next)) {
        if (l->txq[k].tries == 1) {
            u32 sample = (u32)(now - l->txq[k].sent);
            l->rtt = (l->rtt * 7u + sample) / 8u;
        }
        k++;
    }
    if (k) {
        memmove(l->txq, l->txq + k, (size_t)(l->txn - k) * sizeof(TxPkt));
        l->txn -= k;
    }
}

static void link_resend(Link *l, u64 now)
{
    u32 rto = l->rtt * 2u + 30u;
    if (rto < 50u) rto = 50u;
    if (rto > 600u) rto = 600u;
    for (int i = 0; i < l->txn; i++) {
        TxPkt *t = &l->txq[i];
        if (now - t->sent < rto) continue;
        u8 p[4 + MAXDATA];
        p[0] = is_parent() ? 0 : W.my_aid;
        p[1] = t->port;
        put16(p + 2, t->seq);
        memcpy(p + 4, t->data, t->len);
        send_link(l, P_DATA, p, 4 + t->len);
        t->sent = now;
        if (t->tries < 255) t->tries++;
    }
}

/* ---------------------------------------------------------------- connection events */
static void parent_event(u16 sc, Link *l, u16 reason)
{
    Event *e = ev_new(K_CTRL, API_START_PARENT, ERR_SUCCESS, 0x30);
    if (!e) return;
    put16(e->rec + 0x08, sc);
    if (l) {
        memcpy(e->rec + 0x0A, l->mac, 6);
        put16(e->rec + 0x10, l->aid);
        memcpy(e->rec + 0x14, l->ssid, 24);
    }
    put16(e->rec + 0x12, reason);
    put16(e->rec + 0x2C, W.pmax);
    put16(e->rec + 0x2E, W.cmax);
    ev_push();
}

static void child_event(u16 sc, u16 err, u16 reason)
{
    Event *e = ev_new(K_CTRL, API_START_CONNECT, err, 0x1C);
    if (!e) return;
    put16(e->rec + 0x08, sc);
    put16(e->rec + 0x0A, W.my_aid);
    put16(e->rec + 0x0C, reason);
    if (s_links[0].used) memcpy(e->rec + 0x10, s_links[0].mac, 6);
    put16(e->rec + 0x16, W.pmax);
    put16(e->rec + 0x18, W.cmax);
    ev_push();
}

static void update_childmap(void)
{
    u32 m = 0;
    for (int i = 1; i < MAX_LINKS; i++) if (s_links[i].used) m |= 1u << i;
    if (W.status) wr16(W.status + S_CHILDMAP, m);
}

/* Parent side: a child is gone (sc = DISCONNECTED or DISCONNECTED_FROM_MYSELF). */
static void drop_child(Link *l, u16 sc, int tell)
{
    char b[18];
    if (tell) { u8 p[2] = { l->aid, 0 }; send_link(l, P_DISC, p, 2); }
    SLOG_I("wm7: child aid %u (%s) %s", l->aid, mac_str(l->mac, b), sc == SC_DISCONNECTED ? "lost" : "disconnected");
    parent_event(sc, l, 0);
    l->used = 0;
    update_childmap();
}

/* Child side: the parent is gone. */
static void drop_parent(u16 sc, int tell)
{
    if (tell && s_links[0].used) { u8 p[2] = { W.my_aid, 0 }; send_link(&s_links[0], P_DISC, p, 2); }
    SLOG_I("wm7: %s the parent", sc == SC_DISCONNECTED ? "lost" : "disconnected from");
    child_event(sc, ERR_SUCCESS, 0);
    s_links[0].used = 0;
    W.mp = 0;
    if (W.status) {
        wr32(W.status + S_MP_FLAG, 0);
        wr16(W.status + S_CHILD_OK, 0);
    }
    set_state(ST_IDLE);
}

static void drop_all(int tell)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (!s_links[i].used) continue;
        if (tell) { u8 p[2] = { s_links[i].aid, 0 }; send_link(&s_links[i], P_DISC, p, 2); }
        s_links[i].used = 0;
    }
    update_childmap();
}

/* ---------------------------------------------------------------- scanning */
static int bssid_any(const u8 *b) { for (int i = 0; i < 6; i++) if (b[i] != 0xFF) return 0; return 1; }

static void finish_scan(u64 now)
{
    W.scanning = 0;
    Event *e = ev_new(K_CTRL, API_START_SCAN_EX, ERR_SUCCESS, 0x70);
    if (!e) return;
    u32 off = 0, count = 0;
    for (int i = 0; i < MAX_SEEN && count < 16; i++) {
        Seen *s = &W.seen[i];
        if (!s->used) continue;
        if (now - s->last > 3000u) { s->used = 0; continue; }
        if (!bssid_any(W.scan_bssid) && memcmp(W.scan_bssid, s->mac, 6)) continue;
        u32 gil = 0x10u + s->ulen;                    /* gameInfoLength */
        u32 len = ((gil + 0x41u) >> 1) * 2u;          /* WMBssDesc bytes */
        if (off + len > W.scan_size || off + len > sizeof e->data) break;
        u8 *d = e->data + off;
        memset(d, 0, len);
        put16(d + 0x00, len / 2u);
        put16(d + 0x02, 40);                          /* rssi */
        memcpy(d + 0x04, s->mac, 6);
        put16(d + 0x0A, 32);                          /* ssid: ggid + tgid like WM */
        put32(d + 0x0C, s->ggid);
        put16(d + 0x10, s->tgid);
        put16(d + 0x2C, 0x0021);                      /* capability: ESS, short preamble */
        put16(d + 0x2E, 0x0003); put16(d + 0x30, 0x0003);
        put16(d + 0x32, s->period);
        put16(d + 0x34, 1);
        put16(d + 0x36, s->channel);
        put16(d + 0x38, 1);
        put16(d + 0x3C, gil);
        u8 *g = d + 0x40;                             /* WMGameInfo */
        put16(g + 0x00, 1);
        g[2] = 1; g[3] = 0;
        put32(g + 0x04, s->ggid);
        put16(g + 0x08, s->tgid);
        g[0x0A] = s->ulen;
        g[0x0B] = s->attr;
        put16(g + 0x0C, s->pmax);
        put16(g + 0x0E, s->cmax);
        memcpy(g + 0x10, s->user, s->ulen);
        put32(e->rec + 0x10 + count * 4u, W.scan_buf + off);
        put16(e->rec + 0x50 + count * 2u, 3);
        off += len;
        count++;
    }
    put16(e->rec + 0x08, count ? SC_PARENT_FOUND : SC_PARENT_NOT_FOUND);
    put16(e->rec + 0x0A, W.scan_chlist);
    put16(e->rec + 0x0E, count);
    e->datalen = (u16)off;
    e->dest = W.scan_buf;
    ev_push();
}

/* ---------------------------------------------------------------- incoming packets */
static void on_beacon(u32 ip, u16 port, u32 sid, const u8 *p, int n, u64 now)
{
    if (n < 24 || n < 24 + p[22] || p[22] > USER_MAX) return;
    Seen *s = NULL, *free_ = NULL, *oldest = &W.seen[0];
    for (int i = 0; i < MAX_SEEN; i++) {
        Seen *t = &W.seen[i];
        if (t->used && !memcmp(t->mac, p + 6, 6)) { s = t; break; }
        if (!t->used && !free_) free_ = t;
        if (t->last < oldest->last) oldest = t;
    }
    if (!s) s = free_ ? free_ : oldest;
    s->used = 1;
    s->ip = ip; s->port = port; s->sid = sid; s->last = now;
    memcpy(s->mac, p + 6, 6);
    s->ggid = get32(p); s->tgid = (u16)get16(p + 4);
    s->attr = p[12]; s->channel = p[13];
    s->period = (u16)get16(p + 14); s->pmax = (u16)get16(p + 16); s->cmax = (u16)get16(p + 18);
    s->max_entry = p[20]; s->nchild = p[21]; s->ulen = p[22]; s->entry = p[23];
    memcpy(s->user, p + 24, s->ulen);

    /* Connected child: the parent's beacon = BEACON_RECV indication (lobby info updates). */
    Link *l = &s_links[0];
    if (is_child() && l->used && !memcmp(l->mac, s->mac, 6)) {
        l->last_rx = now;
        Event *e = ev_new(K_CTRL, API_INDICATION, ERR_SUCCESS, (u16)(0x1C + s->ulen));
        if (!e) return;
        put16(e->rec + 0x04, SC_BEACON_RECV);
        put16(e->rec + 0x06, s->tgid);
        put16(e->rec + 0x08, (u32)state());
        put16(e->rec + 0x0A, 0x10u + s->ulen);
        u8 *g = e->rec + 0x0C;
        put16(g + 0x00, 1);
        g[2] = 1;
        put32(g + 0x04, s->ggid);
        put16(g + 0x08, s->tgid);
        g[0x0A] = s->ulen;
        g[0x0B] = s->attr;
        put16(g + 0x0C, s->pmax);
        put16(g + 0x0E, s->cmax);
        memcpy(g + 0x10, s->user, s->ulen);
        ev_push();
    }
}

static void on_conn_req(u32 ip, u16 port, u32 sid, const u8 *p, int n)
{
    if (n < 36 || !is_parent()) return;
    const u8 *mac = p;
    u32 nonce = get32(p + 8);
    u8 a[16];
    memset(a, 0, sizeof a);
    put32(a + 12, nonce);
    memcpy(a + 2, s_mac, 6);
    put16(a + 8, W.pmax);
    put16(a + 10, W.cmax);
    /* A repeated request (lost ack): answer again with the same aid. */
    for (int i = 1; i < MAX_LINKS; i++) {
        Link *l = &s_links[i];
        if (l->used && !memcmp(l->mac, mac, 6)) {
            if (l->sid != sid) { drop_child(l, SC_DISCONNECTED, 0); break; }   /* restarted */
            l->ip = ip; l->port = port;
            a[0] = ERR_SUCCESS; a[1] = l->aid;
            send_link(l, P_CONN_ACK, a, 16);
            return;
        }
    }
    int count = 0, aid = 0;
    for (int i = 1; i < MAX_LINKS; i++) {
        if (s_links[i].used) count++;
        else if (!aid && i <= W.max_entry) aid = i;
    }
    if (!W.entry || count >= W.max_entry || !aid) {
        a[0] = !W.entry ? ERR_NO_ENTRY : ERR_OVER_MAX_ENTRY;
        send_to(W.sock_sess, ip, port, P_CONN_ACK, a, 16);
        return;
    }
    Link *l = &s_links[aid];
    link_init(l, ip, port, sid, mac, (u8)aid);
    memcpy(l->ssid, p + 12, 24);
    update_childmap();
    a[0] = ERR_SUCCESS; a[1] = (u8)aid;
    send_link(l, P_CONN_ACK, a, 16);
    char b[18], ib[16];
    SLOG_I("wm7: child %s joined from %s:%u as aid %d", mac_str(mac, b), sasr_ip_str(ip, ib), port, aid);
    parent_event(SC_CONNECTED, l, 0);
}

static void on_conn_ack(u32 ip, u16 port, u32 sid, const u8 *p, int n)
{
    if (n < 16 || !W.connecting || get32(p + 12) != W.conn_nonce) return;
    W.connecting = 0;
    if (p[0] != ERR_SUCCESS) {
        SLOG_I("wm7: the parent refused the connection (error %u)", p[0]);
        set_state(ST_IDLE);
        child_event(SC_CONNECT_START, p[0], 0);
        return;
    }
    W.my_aid = p[1];
    W.pmax = (u16)get16(p + 8);
    W.cmax = (u16)get16(p + 10);
    link_init(&s_links[0], ip, port, sid, p + 2, 0);
    set_state(ST_CHILD);
    wr16(W.status + S_AID, W.my_aid);
    wr16(W.status + S_CHILD_OK, 1);
    wr16(W.status + S_MP_SEND, W.cmax);
    wr16(W.status + S_MP_RECV, W.pmax);
    char ib[16];
    SLOG_I("wm7: connected to %s:%u as aid %u", sasr_ip_str(ip, ib), port, W.my_aid);
    child_event(SC_CONNECTED, ERR_SUCCESS, 0);
}

static void on_packet(u32 ip, u16 port, const u8 *b, int n, u64 now)
{
    if (n < HDR || get32(b) != MAGIC) return;
    int type = b[4], len = (int)get16(b + 6);
    u32 sid = get32(b + 8);
    if (sid == W.sid || HDR + len > n) return;     /* our own broadcast, or cut short */
    const u8 *p = b + HDR;
    switch (type) {
    case P_BEACON: on_beacon(ip, port, sid, p, len, now); return;
    case P_PROBE:
        if (!is_parent()) return;
        {
            int k = 0;
            for (int i = 0; i < 8; i++) {
                if (W.probers[i].ip == ip && W.probers[i].port == port) { k = i; break; }
                if (W.probers[i].until < W.probers[k].until) k = i;
            }
            W.probers[k].ip = ip; W.probers[k].port = port; W.probers[k].until = now + 10000u;
            u8 q[24 + USER_MAX];
            send_to(W.sock_sess, ip, port, P_BEACON, q, beacon_payload(q));
        }
        return;
    case P_CONN_REQ: on_conn_req(ip, port, sid, p, len); return;
    case P_CONN_ACK: on_conn_ack(ip, port, sid, p, len); return;
    default: break;
    }
    Link *l = link_from(ip, port);
    if (!l || l->sid != sid) {
        if (type == P_DATA || type == P_PING) { u8 q[2] = { 0, 0 }; send_to(W.sock_sess, ip, port, P_DISC, q, 2); }
        return;
    }
    l->last_rx = now;
    switch (type) {
    case P_DISC:
        if (is_parent()) drop_child(l, SC_DISCONNECTED, 0);
        else if (is_child() || state() == ST_CONNECT) drop_parent(SC_DISCONNECTED, 0);
        return;
    case P_ACK:
        if (len >= 4) link_on_ack(l, (u16)get16(p + 2), now);
        return;
    case P_DATA: {
        if (len < 4) return;
        u8 dport = p[1];
        u16 seq = (u16)get16(p + 2), dlen = (u16)(len - 4);
        if (dlen > MAXDATA) return;
        if (dport < 8) {
            if (mp_running()) queue_port_recv(l, dport, p + 4, dlen);
            return;
        }
        l->ack_due = 1;
        if (seq_lt(seq, l->rx_next) || !seq_lt(seq, (u16)(l->rx_next + RXWIN))) return;  /* old / too far */
        RxPkt *r = &l->rx[seq % RXWIN];
        if (!r->have) {
            r->have = 1; r->port = dport; r->len = dlen;
            memcpy(r->data, p + 4, dlen);
        }
        link_drain(l);
        return;
    }
    default: return;
    }
}

static void poll_net(u64 now)
{
    u8 b[HDR + MAXDATA + 128];
    for (int k = 0; k < 2; k++) {
        int sock = k ? W.sock_sess : W.sock_disc;
        if (sock < 0) continue;
        for (int i = 0; i < 64; i++) {
            u32 ip; u16 port;
            int n = sasr_udp_recv(sock, b, sizeof b, &ip, &port);
            if (n < 0) break;
            on_packet(ip, port, b, n, now);
        }
    }
}

/* ---------------------------------------------------------------- timers */
static void timers(u64 now)
{
    if (is_parent() && now >= W.next_beacon) {
        send_beacons(now);
        W.next_beacon = now + W.period;
    }
    if (W.scanning && now >= W.scan_done) finish_scan(now);
    if (W.connecting) {
        if (now >= W.conn_deadline) {
            W.connecting = 0;
            SLOG_I("wm7: no answer from the parent");
            set_state(ST_IDLE);
            child_event(SC_CONNECT_START, ERR_FAILED, 0);
        } else if (now >= W.conn_next) {
            Seen *s = &W.seen[W.conn_seen];
            u8 p[36];
            memcpy(p, s_mac, 6);
            put16(p + 6, W.conn_tgid);
            put32(p + 8, W.conn_nonce);
            memcpy(p + 12, W.conn_ssid, 24);
            send_to(W.sock_sess, s->ip, s->port, P_CONN_REQ, p, 36);
            W.conn_next = now + 250u;
        }
    }
    for (int i = 0; i < MAX_LINKS; i++) {
        Link *l = &s_links[i];
        if (!l->used) continue;
        if (now - l->last_rx > 8000u) {
            if (i == 0) drop_parent(SC_DISCONNECTED, 0);
            else drop_child(l, SC_DISCONNECTED, 0);
            continue;
        }
        link_resend(l, now);
        link_drain(l);
        if (l->ack_due) link_ack(l);
        if (now - l->last_tx > 250u) { u8 p[2] = { l->aid, 0 }; send_link(l, P_PING, p, 2); }
    }
}

/* ---------------------------------------------------------------- sockets / session */
static void net_open(void)
{
    if (!s_power && g_sasr_net_power) g_sasr_net_power(1);
    s_power = 1;
    if (W.sock_sess < 0) W.sock_sess = sasr_udp_open(0, 0);
    if (W.sock_disc < 0) W.sock_disc = sasr_udp_open(s_disc_port, 1);
    if (W.sock_sess < 0) SLOG_E("wm7: no UDP socket: multiplayer cannot reach other devices");
    else SLOG_I("wm7: UDP session port %u, discovery port %u%s", sasr_udp_local_port(W.sock_sess), s_disc_port,
                W.sock_disc < 0 ? " (not available: other games will not be found by broadcast)" : "");
}

static void net_close(void)
{
    sasr_udp_close(W.sock_sess);
    sasr_udp_close(W.sock_disc);
    W.sock_sess = W.sock_disc = -1;
    if (s_power && g_sasr_net_power) g_sasr_net_power(0);
    s_power = 0;
}

/* The record slot: must be in main RAM (FIFO words carry 26 address bits; with expansion RAM the
 * game heap, and the WM buffers with it, lives above that). The SDK's WM7 work buffer is used when
 * it is reachable, else the ARM7's own main RAM arena (0x023E0000-0x023FEFFF: above the ARM9's
 * arena end 0x023E0000, below the shared system area; no ARM7 code runs in this port). Not
 * 0x02380000: the ARM7 binary loads there, inside what becomes the ARM9's heap. */
#define SLOT_FALLBACK 0x023F0000u

void sasr_wm7_reset(void)
{
    net_close();
    memset(&W, 0, sizeof W);
    W.sock_disc = W.sock_sess = -1;
    memset(s_links, 0, sizeof s_links);
    s_evh = s_evn = 0;
    g_sasr_wm7_active = 0;
    for (u32 i = 0; i < 6; i++) wr8(MAC_ADDR + i, s_mac[i]);
    wr16(CHAN_ADDR, ALLOWED_CHANNELS);
}

/* ---------------------------------------------------------------- commands */
static void cmd_initialize(u32 buf)
{
    W.wm7buf = rd32(buf + 4);
    W.status = rd32(buf + 8);
    W.fifo = rd32(buf + 12);
    W.slot = (W.wm7buf >> 26) == 0 && W.wm7buf ? W.wm7buf : SLOT_FALLBACK;
    W.slot_busy = 0;
    s_evh = s_evn = 0;
    for (u32 i = 0; i < STATUS_SIZE; i += 4) wr32(W.status + i, 0);
    wr16(W.status + S_LINK, 3);
    set_state(ST_IDLE);
    memset(s_links, 0, sizeof s_links);
    memset(W.seen, 0, sizeof W.seen);
    W.sid = (u32)sasr_net_ms() * 2654435761u ^ ((u32)s_mac[4] << 24) ^ ((u32)s_mac[5] << 16) ^ (u32)rand();
    if (!W.sid) W.sid = 1;
    W.inited = 1;
    W.mp = 0;
    net_open();
    SLOG_I("wm7: WM_Initialize (system buffer %08X, records at %08X)", W.wm7buf - 0x200u, W.slot);
    reply_simple(API_INITIALIZE, ERR_SUCCESS);
}

static void cmd_start_scan(u32 buf)
{
    u64 now = sasr_net_ms();
    W.scan_buf = rd32(buf + 4);
    W.scan_size = (u16)rd16(buf + 8);
    u32 maxch = rd16(buf + 0x0A);
    W.scan_chlist = (u16)rd16(buf + 2);
    gcopy_in(W.scan_bssid, buf + 0x0C, 6);
    int nch = 0;
    for (u32 m = W.scan_chlist ? W.scan_chlist : ALLOWED_CHANNELS; m; m &= m - 1) nch++;
    if (maxch < 10u) maxch = 10u;
    if (maxch > 1000u) maxch = 1000u;
    W.scanning = 1;
    W.scan_done = now + maxch * (u32)nch;
    set_state(ST_SCAN);
    if (now >= W.next_probe) {
        u8 p[4];
        put32(p, 0);
        for (int i = 0; i < s_npeers; i++) send_to(W.sock_sess, s_peers[i].ip, s_peers[i].port, P_PROBE, p, 4);
        W.next_probe = now + 500u;
    }
}

static void cmd_start_connect(u32 buf)
{
    u32 bss = rd32(buf + 4);
    u8 bssid[6];
    gcopy_in(bssid, bss + 4, 6);
    int idx = -1;
    for (int i = 0; i < MAX_SEEN; i++) if (W.seen[i].used && !memcmp(W.seen[i].mac, bssid, 6)) { idx = i; break; }
    if (idx < 0) {
        SLOG_I("wm7: connect to an unknown parent");
        child_event(SC_CONNECT_START, ERR_FAILED, 0);
        return;
    }
    u64 now = sasr_net_ms();
    W.conn_seen = idx;
    W.conn_tgid = (u16)rd16(bss + 0x48);
    gcopy_in(W.conn_ssid, buf + 8, 24);
    W.conn_nonce = (u32)now ^ W.sid ^ 0x9E3779B9u;
    W.connecting = 1;
    W.conn_deadline = now + 4000u;
    W.conn_next = now;
    W.pmax = W.seen[idx].pmax;
    W.cmax = W.seen[idx].cmax;
    set_state(ST_CONNECT);
    wr16(W.status + S_AID, 0);
}

static void cmd_disconnect(u32 bitmap)
{
    Event *e;
    u32 done = 0;
    if (is_parent()) {
        for (int i = 1; i < MAX_LINKS; i++)
            if ((bitmap & (1u << i)) && s_links[i].used) { drop_child(&s_links[i], SC_DISCONNECTED_FROM_MYSELF, 1); done |= 1u << i; }
    } else if (is_child()) {
        drop_parent(SC_DISCONNECTED_FROM_MYSELF, 1);
        done = 1;
    }
    if ((e = ev_new(K_CTRL, API_DISCONNECT, ERR_SUCCESS, 0x10)) != NULL) {
        put16(e->rec + 8, bitmap);
        put16(e->rec + 10, done);
        ev_push();
    }
}

static void cmd_start_mp(u32 buf)
{
    u32 recv = rd32(buf + 4), recv_size = rd32(buf + 8) * 2u, send = rd32(buf + 12);
    int st = state();
    if (st != ST_PARENT && st != ST_CHILD) { reply_simple(API_START_MP, ERR_ILLEGAL_STATE); return; }
    set_state(st == ST_PARENT ? ST_MP_PARENT : ST_MP_CHILD);
    W.mp = 1;
    wr32(W.status + S_MP_FLAG, 1);
    wr32(W.status + S_SEND_BUF, send);
    wr16(W.status + S_RECV_SIZE, recv_size);
    Event *e = ev_new(K_CTRL, API_START_MP, ERR_SUCCESS, 0x20);
    if (e) {
        put16(e->rec + 4, SC_MP_START);
        put32(e->rec + 8, recv);
        ev_push();
    }
}

static void cmd_set_mp_data(u32 buf)
{
    u32 data = rd32(buf + 4), size = rd32(buf + 8), dest = rd32(buf + 12) & 0xFFFFu, port = rd32(buf + 16) & 0xFFFFu;
    u32 cb = rd32(buf + 24), arg = rd32(buf + 28);
    u8 tmp[MAXDATA];
    if (size > MAXDATA) size = MAXDATA;
    gcopy_in(tmp, data, size);
    if (trace() >= 2) {
        char hx[MAXDATA * 2 + 1];
        for (u32 i = 0; i < size && i < 96; i++) snprintf(hx + i * 2, 3, "%02X", tmp[i]);
        SLOG_I("wm7: send port %u dest %X size %u: %s", port, dest, size, hx);
    }
    u32 sent = 0;
    if (is_parent()) {
        for (int i = 1; i < MAX_LINKS; i++)
            if ((dest & (1u << i)) && s_links[i].used) { link_send_data(&s_links[i], (u8)port, tmp, (u16)size); sent |= 1u << i; }
    } else if ((dest & 1u) && s_links[0].used) {
        link_send_data(&s_links[0], (u8)port, tmp, (u16)size);
        sent = 1;
    }
    Event *e = ev_new(K_CTRL, API_PORT_SEND, ERR_SUCCESS, 0x28);
    if (!e) return;
    put16(e->rec + 0x08, SC_PORT_SEND);
    put16(e->rec + 0x0A, port);
    put16(e->rec + 0x0C, dest);
    put16(e->rec + 0x0E, 0);
    put16(e->rec + 0x10, sent);
    put32(e->rec + 0x14, data);
    put16(e->rec + 0x18, size);
    put32(e->rec + 0x1C, cb);
    put32(e->rec + 0x20, arg);
    put16(e->rec + 0x24, is_parent() ? W.pmax : W.cmax);
    put16(e->rec + 0x26, is_parent() ? W.cmax : W.pmax);
    ev_push();
}

void sasr_wm7_command(u32 buf)
{
    u32 api = rd16(buf) & 0x7FFFu;
    if (trace() && api != API_SET_MP_DATA) SLOG_I("wm7: cmd %02X (state %d)", api, state());
    if (api != API_INITIALIZE && !W.inited) {
        sasr_log_once(0x5A771000u | api, "wm7: command %02X before WM_Initialize", api);
        wr16(buf, api | 0x8000u);
        return;
    }
    switch (api) {
    case API_INITIALIZE: cmd_initialize(buf); break;
    case API_RESET:
        drop_all(1);
        W.scanning = W.connecting = 0;
        W.mp = 0;
        wr32(W.status + S_MP_FLAG, 0);
        wr16(W.status + S_AID, 0);
        wr16(W.status + S_CHILD_OK, 0);
        set_state(ST_IDLE);
        reply_simple(api, ERR_SUCCESS);
        break;
    case API_END:
        drop_all(1);
        set_state(ST_READY);
        s_evh = s_evn = 0;
        reply_simple(api, ERR_SUCCESS);   /* WM_Finish follows on the ARM9 */
        net_close();
        break;
    case API_ENABLE: set_state(ST_STOP); reply_simple(api, ERR_SUCCESS); break;
    case API_DISABLE: set_state(ST_READY); net_close(); reply_simple(api, ERR_SUCCESS); break;
    case API_POWER_ON: set_state(ST_IDLE); reply_simple(api, ERR_SUCCESS); break;
    case API_POWER_OFF: set_state(ST_STOP); reply_simple(api, ERR_SUCCESS); break;
    case API_SET_P_PARAM: {
        u32 pp = rd32(buf + 4);
        gcopy_in(W.pparam, pp, 0x40);
        gcopy_out(W.status + S_PPARAM, W.pparam, 0x40);
        u32 ui = get32(W.pparam + 0), ulen = get16(W.pparam + 4);
        if (ulen > USER_MAX) ulen = USER_MAX;
        W.ulen = (u8)ulen;
        if (ui && ulen) gcopy_in(W.user, ui, ulen);
        W.ggid = get32(W.pparam + 8);
        W.tgid = (u16)get16(W.pparam + 0x0C);
        W.entry = get16(W.pparam + 0x0E) != 0;
        W.max_entry = (u8)get16(W.pparam + 0x10);
        if (W.max_entry >= MAX_LINKS) W.max_entry = MAX_LINKS - 1;
        W.attr = (u8)((W.entry ? 1u : 0u) | (get16(W.pparam + 0x12) ? 2u : 0u));
        W.period = (u16)get16(W.pparam + 0x18);
        if (W.period < 100u) W.period = 100u;
        if (W.period > 1000u) W.period = 1000u;
        W.channel = (u8)get16(W.pparam + 0x32);
        W.pmax = (u16)get16(W.pparam + 0x34);
        W.cmax = (u16)get16(W.pparam + 0x36);
        reply_simple(api, ERR_SUCCESS);
        break;
    }
    case API_START_PARENT:
        set_state(ST_PARENT);
        memset(s_links, 0, sizeof s_links);
        update_childmap();
        wr16(W.status + S_AID, 0);
        wr16(W.status + S_MP_SEND, W.pmax);
        wr16(W.status + S_MP_RECV, W.cmax);
        W.next_beacon = sasr_net_ms();
        SLOG_I("wm7: parent started (GGID %08X, TGID %u, up to %u children, channel %u)", W.ggid, W.tgid, W.max_entry, W.channel);
        parent_event(SC_PARENT_START, NULL, 0);
        break;
    case API_END_PARENT:
        drop_all(1);
        set_state(ST_IDLE);
        reply_simple(api, ERR_SUCCESS);
        break;
    case API_START_SCAN_EX: cmd_start_scan(buf); break;
    case API_END_SCAN:
        W.scanning = 0;
        set_state(ST_IDLE);
        reply_simple(api, ERR_SUCCESS);
        break;
    case API_START_CONNECT: cmd_start_connect(buf); break;
    case API_DISCONNECT: cmd_disconnect(rd32(buf + 4) & 0xFFFFu); break;
    case API_START_MP: cmd_start_mp(buf); break;
    case API_SET_MP_DATA: cmd_set_mp_data(buf); break;
    case API_END_MP:
        if (state() == ST_MP_PARENT) set_state(ST_PARENT);
        else if (state() == ST_MP_CHILD) set_state(ST_CHILD);
        W.mp = 0;
        wr32(W.status + S_MP_FLAG, 0);
        reply_simple(api, ERR_SUCCESS);
        break;
    case API_SET_GAMEINFO: {
        u32 ui = rd32(buf + 4), ulen = rd32(buf + 8) & 0xFFFFu;
        if (ulen > USER_MAX) ulen = USER_MAX;
        W.ulen = (u8)ulen;
        if (ui && ulen) gcopy_in(W.user, ui, ulen);
        W.ggid = rd32(buf + 12);
        W.tgid = (u16)rd32(buf + 16);
        W.attr = (u8)rd32(buf + 20);
        W.next_beacon = sasr_net_ms();      /* lobby change: tell the children now */
        reply_simple(api, ERR_SUCCESS);
        break;
    }
    case API_MEASURE_CHANNEL: {
        Event *e = ev_new(K_CTRL, api, ERR_SUCCESS, 0x10);
        if (e) { put16(e->rec + 8, rd16(buf + 6)); put16(e->rec + 10, 0); ev_push(); }
        break;
    }
    case API_SET_ENTRY:
        W.entry = rd32(buf + 4) != 0;
        W.attr = (u8)((W.attr & ~1u) | (W.entry ? 1u : 0u));
        W.next_beacon = sasr_net_ms();
        reply_simple(api, ERR_SUCCESS);
        break;
    default:
        sasr_log_once(0x5A772000u | api, "wm7: command %02X answered with success (not implemented)", api);
        reply_simple((u16)api, ERR_SUCCESS);
        break;
    }
    wr16(buf, api | 0x8000u);
    g_sasr_wm7_active = 1;
    deliver();
}

void sasr_wm7_tick(u32 line)
{
    if (line & 1u) return;
    deliver();
    if (line & 7u) return;
    u64 now = sasr_net_ms();
    if (W.sock_sess >= 0 || W.sock_disc >= 0) {
        poll_net(now);
        timers(now);
    }
    deliver();
    if (!s_evn && !W.slot_busy && state() == ST_READY && W.sock_sess < 0) g_sasr_wm7_active = 0;
}
