/* The relay with this process hosting (RECOMP_NET_HOST): the host joins its own
 * relay, a player who echoes the cookie exchanges frames with the others, and
 * a stranger, another room, or a forged address gets nothing. */
#include "../../src/net/net_backend.c"

static struct sockaddr_in g_relay;

static int get(SOCKET s, uint8_t *b, unsigned ms)
{
    net_sock_set_nonblocking(s, 0);
    net_sock_set_recv_timeout(s, ms);
    return (int)recv(s, (char *)b, 2048, 0);
}
static void put(SOCKET s, const uint8_t *b, int n)
{
    sendto(s, (const char *)b, n, 0, (struct sockaddr *)&g_relay, sizeof g_relay);
}
static SOCKET join(uint32_t room)
{
    uint8_t b[2048];
    SOCKET s = udp_socket(0);
    wr32(b, room);
    put(s, b, 4);
    if (get(s, b, 1000) != 12 || rd32(b) != room) { puts("FAIL: no cookie"); exit(1); }
    b[12] = 0;
    put(s, b, 13);
    return s;
}
#define CHECK(c, m) do { if (!(c)) { puts("FAIL: " m); return 1; } } while (0)

int main(void)
{
    uint8_t f[4 + 60] = {0}, b[2048], frame[60] = {0};
    char port[8];
    net_socklen_t l = sizeof g_relay;
    SOCKET probe, p[63], stranger, other;
    uint32_t n = 0, room = room_tag("Friday Night");
    net_sock_startup();
    CHECK(room == room_tag("  friday night ") && room != room_tag("friday"), "room names");
    CHECK(room_tag("  ") == TUNNEL_MAGIC && room_tag(NULL) == TUNNEL_MAGIC, "no room");
    probe = udp_socket(0);                          /* a free port */
    getsockname(probe, (struct sockaddr *)&g_relay, &l);
    net_sock_close(probe);
    g_relay.sin_addr.s_addr = htonl(0x7F000001u);
    snprintf(port, sizeof port, "%u", ntohs(g_relay.sin_port));
    _putenv_s("RECOMP_NET_HOST", "1");
    _putenv_s("RECOMP_NET_PORT", port);
    _putenv_s("RECOMP_NET_ROOM", "Friday Night");
    CHECK(net_backend_init("nat"), "init");
    CHECK(!net_relay_start(ntohs(g_relay.sin_port)), "second relay on the port");
    Sleep(200);                                     /* the host's own join */

    p[0] = join(room);
    p[1] = join(room);
    other = join(room_tag("other"));
    stranger = udp_socket(0);
    Sleep(50);

    /* A player's frame reaches the host's guest and the other player only. */
    wr32(f, room);
    memset(f + 4, 0xFF, 6);
    wr16(f + 16, 0x88B5);
    put(p[0], f, sizeof f);
    CHECK(get(p[1], b, 1000) == (int)sizeof f && !memcmp(b, f, sizeof f), "frame to the other player");
    for (int t = 0; t < 200 && !(n = net_backend_peek(b, FRAME_MAX)); t++) Sleep(5);
    CHECK(n == 60 && rd16(b + 12) == 0x88B5, "frame to the host");
    net_backend_pop();
    CHECK(get(p[0], b, 100) < 0, "frame echoed to its sender");
    CHECK(get(other, b, 100) < 0, "frame crossed rooms");

    /* A frame from someone who has not echoed a cookie goes nowhere, and a
     * wrong cookie does not help. */
    put(stranger, f, sizeof f);
    CHECK(get(stranger, b, 1000) == 12, "stranger is asked for the cookie");
    b[5] ^= 1; b[12] = 0;
    put(stranger, b, 13);
    CHECK(get(stranger, b, 1000) == 12, "wrong cookie accepted");
    CHECK(get(p[1], b, 100) < 0, "stranger's frame relayed");

    /* The host's own frame reaches both players. */
    memset(frame, 0xFF, 6);
    wr16(frame + 12, 0x88B6);
    net_backend_send(frame, sizeof frame);
    for (int i = 0; i < 2; i++)
        CHECK(get(p[i], b, 1000) == 64 && rd16(b + 16) == 0x88B6, "host's frame");

    /* Once a player has sent, a frame for its address goes to it alone. */
    static const uint8_t mac[2][6] = {{2, 0, 0, 0, 0, 1}, {2, 0, 0, 0, 0, 2}};
    for (int i = 0; i < 2; i++) {
        memcpy(f + 10, mac[i], 6);
        put(p[i], f, sizeof f);
        CHECK(get(p[!i], b, 1000) == (int)sizeof f, "broadcast");
    }
    p[2] = join(room);
    Sleep(50);
    memcpy(f + 4, mac[0], 6);
    put(p[1], f, sizeof f);
    CHECK(get(p[0], b, 1000) == (int)sizeof f, "frame to its address");
    CHECK(get(p[2], b, 100) < 0, "addressed frame went to everyone");

    /* A full room (the host is one) lets no one else in. */
    memset(f + 4, 0xFF, 6);
    for (int i = 3; i < 63; i++) p[i] = join(room);
    SOCKET extra = join(room);
    Sleep(50);
    put(p[0], f, sizeof f);
    CHECK(get(p[62], b, 1000) == (int)sizeof f, "last player of a full room");
    CHECK(get(extra, b, 100) < 0, "player let into a full room");
    puts("relay: ok");
    return 0;
}
