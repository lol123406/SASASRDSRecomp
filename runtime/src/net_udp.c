/* Small UDP socket layer for the local multiplayer service (wm7.c): non-blocking IPv4 datagram
 * sockets, Winsock on Windows, BSD sockets elsewhere (Android, Linux). Addresses are host-order
 * u32 IPv4 + port. Also a monotonic millisecond clock for network timeouts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/net.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#endif

#define MAX_SOCKS 4
static sock_t s_socks[MAX_SOCKS];
static int s_used[MAX_SOCKS];
static int s_init;

static int net_init(void)
{
    if (s_init) return 1;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { SLOG_E("net: WSAStartup failed"); return 0; }
#endif
    s_init = 1;
    return 1;
}

u64 sasr_net_ms(void)
{
#ifdef _WIN32
    return (u64)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
#endif
}

int sasr_udp_open(u16 port, int shared)
{
    if (!net_init()) return -1;
    int h = -1;
    for (int i = 0; i < MAX_SOCKS; i++) if (!s_used[i]) { h = i; break; }
    if (h < 0) return -1;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) { SLOG_E("net: socket() failed"); return -1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
    if (shared) setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    int big = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        SLOG_W("net: cannot bind UDP port %u", port);
        sock_close(s);
        return -1;
    }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    /* A datagram to a closed port must not make the next recvfrom fail (WSAECONNRESET). */
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, NULL, 0, &ret, NULL, NULL);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    s_socks[h] = s;
    s_used[h] = 1;
    return h;
}

u16 sasr_udp_local_port(int h)
{
    if (h < 0 || h >= MAX_SOCKS || !s_used[h]) return 0;
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    if (getsockname(s_socks[h], (struct sockaddr *)&a, &n) != 0) return 0;
    return ntohs(a.sin_port);
}

void sasr_udp_close(int h)
{
    if (h < 0 || h >= MAX_SOCKS || !s_used[h]) return;
    sock_close(s_socks[h]);
    s_used[h] = 0;
}

int sasr_udp_send(int h, u32 ip, u16 port, const void *buf, int len)
{
    if (h < 0 || h >= MAX_SOCKS || !s_used[h]) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return (int)sendto(s_socks[h], (const char *)buf, len, 0, (struct sockaddr *)&a, sizeof a);
}

int sasr_udp_recv(int h, void *buf, int cap, u32 *ip, u16 *port)
{
    if (h < 0 || h >= MAX_SOCKS || !s_used[h]) return -1;
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    int r = (int)recvfrom(s_socks[h], (char *)buf, cap, 0, (struct sockaddr *)&a, &n);
    if (r < 0) return -1;
    *ip = ntohl(a.sin_addr.s_addr);
    *port = ntohs(a.sin_port);
    return r;
}

u32 sasr_udp_resolve(const char *host)
{
    if (!net_init() || !host || !*host) return 0;
    struct in_addr in;
    if (inet_pton(AF_INET, host, &in) == 1) return ntohl(in.s_addr);
    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return 0;
    u32 ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(res);
    return ip;
}

const char *sasr_ip_str(u32 ip, char *buf)
{
    snprintf(buf, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
    return buf;
}
