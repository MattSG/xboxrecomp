/*
 * net_relay.c -- the peer tunnel's meeting point: a frame a player sends goes
 * to the player it is addressed to, or to everyone else in the room, so only
 * the relay has to be reachable and players behind NAT need no port forwarding.
 *
 * It runs inside a player's process (RECOMP_NET_HOST=1, net_backend.c), or on
 * its own on any machine:
 *
 *     cc -O2 -DNET_RELAY_MAIN net_relay.c -o net_relay && ./net_relay [port]
 *
 * Datagrams are the tunnel's: a 4-byte room tag, then nothing (keepalive) or
 * an Ethernet frame. An address is a player only once it has echoed a cookie
 * sent to it; otherwise a forged source address could aim a room's traffic at
 * someone else. The cookie is a keyed hash of address and room, so strangers
 * cost no memory. A cookie datagram is 12 bytes and its echo 13, so two ends
 * can never bounce one for ever.
 *
 * ponytail: the room tag is a 32-bit hash sent in the clear. It keeps games
 * apart, it is not encryption; add a real handshake if rooms must be private.
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S
#endif
#include <stdlib.h>
#include <time.h>
#include "net.h"
#include "net_platform.h"

#define RELAY_CLIENTS     256
#define RELAY_ROOM        64       /* players in one room */
#define RELAY_EXPIRE_S    60
#define RELAY_DATAGRAM    1540

typedef struct { struct sockaddr_in a; uint32_t room; time_t seen; uint8_t mac[6]; } RelayClient;
typedef struct {
    SOCKET s;
    uint64_t key[2];
    RelayClient c[RELAY_CLIENTS];
    int n;
} Relay;

static int relay_random(uint64_t key[2])
{
#if defined(_WIN32)
    unsigned v[4];
    for (int i = 0; i < 4; i++)
        if (rand_s(&v[i])) return 0;
    memcpy(key, v, 16);
    return 1;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    int ok = f && fread(key, 16, 1, f) == 1;
    if (f) fclose(f);
    return ok;
#endif
}

/* SipHash-2-4 of the one block (address, port, room). */
static uint64_t relay_cookie(const Relay *r, const struct sockaddr_in *a, uint32_t room)
{
#define ROTL(x, b) ((x) << (b) | (x) >> (64 - (b)))
#define ROUND() (v0 += v1, v1 = ROTL(v1, 13) ^ v0, v0 = ROTL(v0, 32), v2 += v3, v3 = ROTL(v3, 16) ^ v2, \
                 v0 += v3, v3 = ROTL(v3, 21) ^ v0, v2 += v1, v1 = ROTL(v1, 17) ^ v2, v2 = ROTL(v2, 32))
    uint64_t v0 = r->key[0] ^ 0x736f6d6570736575ull, v1 = r->key[1] ^ 0x646f72616e646f6dull;
    uint64_t v2 = r->key[0] ^ 0x6c7967656e657261ull, v3 = r->key[1] ^ 0x7465646279746573ull;
    uint64_t m[3] = {(uint64_t)a->sin_addr.s_addr << 32 | room, a->sin_port, 16ull << 56};
    for (int i = 0; i < 3; i++) {
        v3 ^= m[i];
        ROUND(); ROUND();
        v0 ^= m[i];
    }
    v2 ^= 0xFF;
    ROUND(); ROUND(); ROUND(); ROUND();
    return v0 ^ v1 ^ v2 ^ v3;
#undef ROUND
#undef ROTL
}

static void relay_drop(Relay *r, int i, const char *why)
{
    fprintf(stderr, "  RELAY: %s:%u %s\n", inet_ntoa(r->c[i].a.sin_addr), ntohs(r->c[i].a.sin_port), why);
    fflush(stderr);
    r->c[i] = r->c[--r->n];
}

/* One datagram from a. */
static void relay_datagram(Relay *r, uint8_t *buf, int n, const struct sockaddr_in *a, time_t now)
{
    uint32_t room;
    uint64_t cookie;
    int i, to = -1, mates = 0;
    if (n < 4)
        return;
    memcpy(&room, buf, 4);
    for (i = 0; i < r->n; i++)
        if (r->c[i].a.sin_addr.s_addr == a->sin_addr.s_addr && r->c[i].a.sin_port == a->sin_port)
            break;
    if (i == r->n || r->c[i].room != room) {        /* not (yet) in this room */
        cookie = relay_cookie(r, a, room);
        if (n != 13 || memcmp(buf + 4, &cookie, 8)) {
            memcpy(buf + 4, &cookie, 8);
            sendto(r->s, (const char *)buf, 12, 0, (const struct sockaddr *)a, sizeof *a);
            return;
        }
        if (i < r->n)
            relay_drop(r, i, "changed room");
        for (i = r->n - 1; i >= 0; i--)
            if (now - r->c[i].seen > RELAY_EXPIRE_S)
                relay_drop(r, i, "left");
        for (i = 0; i < r->n; i++)
            mates += r->c[i].room == room;
        if (r->n == RELAY_CLIENTS || mates == RELAY_ROOM)
            return;
        r->c[r->n].a = *a;
        r->c[r->n].room = room;
        memset(r->c[r->n].mac, 0, 6);
        r->c[r->n++].seen = now;
        fprintf(stderr, "  RELAY: %s:%u joined, %d in the room\n", inet_ntoa(a->sin_addr),
                ntohs(a->sin_port), mates + 1);
        fflush(stderr);
        return;
    }
    r->c[i].seen = now;
    if (n <= 4 + 14)
        return;
    memcpy(r->c[i].mac, buf + 10, 6);               /* who sends: buf + 4 is who should get it */
    for (int k = 0; !(buf[4] & 1) && k < r->n; k++)
        if (k != i && r->c[k].room == room && !memcmp(r->c[k].mac, buf + 4, 6))
            to = k;
    for (int k = 0; k < r->n; k++)
        if (k != i && (to < 0 || k == to) && r->c[k].room == room && now - r->c[k].seen <= RELAY_EXPIRE_S)
            sendto(r->s, (const char *)buf, n, 0, (const struct sockaddr *)&r->c[k].a, sizeof r->c[k].a);
}

static Relay *relay_open(uint16_t port)
{
    Relay *r = (Relay *)calloc(1, sizeof *r);
    struct sockaddr_in a;
    if (!r)
        return NULL;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    r->s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (r->s != INVALID_SOCKET && relay_random(r->key) && bind(r->s, (struct sockaddr *)&a, sizeof a) == 0) {
        net_sock_ignore_udp_reset(r->s);
        fprintf(stderr, "  RELAY: hosting on UDP %u\n", port);
        fflush(stderr);
        return r;
    }
    if (r->s != INVALID_SOCKET)
        net_sock_close(r->s);
    free(r);
    fprintf(stderr, "  RELAY: cannot host on UDP %u (is the port in use?)\n", port);
    fflush(stderr);
    return NULL;
}

static void relay_run(Relay *r)
{
    uint8_t buf[RELAY_DATAGRAM];
    for (;;) {
        struct sockaddr_in from;
        net_socklen_t fl = sizeof from;
        int n = (int)recvfrom(r->s, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n > 0)
            relay_datagram(r, buf, n, &from, time(NULL));
    }
}

#ifdef NET_RELAY_MAIN
int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 3075;
    Relay *r;
    if (port < 1 || port > 65535 || !net_sock_startup()) {
        fprintf(stderr, "usage: net_relay [port]\n");
        return 2;
    }
    if (!(r = relay_open((uint16_t)port)))
        return 1;
    relay_run(r);
}
#else
static DWORD WINAPI relay_thread(LPVOID r)
{
    relay_run((Relay *)r);
#if defined(__GNUC__) || defined(__clang__)
    __builtin_unreachable();
#endif
}

int net_relay_start(uint16_t port)
{
    Relay *r = relay_open(port);
    HANDLE th = r ? CreateThread(NULL, 0, relay_thread, r, 0, NULL) : NULL;
    if (!th)
        return 0;
    CloseHandle(th);
    return 1;
}
#endif
