/* tests/unit/rss_test.c — RSS 的哈希和帧的分类（include/net/rss_classify.h 在 VMM 一侧的那一遍编译）
 *
 * 判据：Microsoft “Verifying the RSS Hash Calculation” 里的验证数据；OASIS VirtIO 的 Hash
 * calculation for incoming packets 规定哪种帧用哪几个字段。IP 分片和 VLAN 规范没写，按
 * rss_classify.h 文件头的规定。
 */
#include <stdbool.h>
#include <linux/virtio_net.h>

#include "net/rss.h"
#include "harness.h"
#include "rss_frames.h"

#define T(x)    VIRTIO_NET_RSS_HASH_TYPE_##x
#define R(x)    VIRTIO_NET_HASH_REPORT_##x
#define ALL     0x3Fu
#define NO_EXT  ((const uint8_t *)"\xFF")

static struct rss_config g_c;

static const uint8_t PORTS[4] = { 0x0A, 0xEA, 0x06, 0xE6 };
static const uint8_t A4[8] = { 66, 9, 149, 187, 161, 142, 100, 80 };
static uint8_t A6[32];

static void config(const uint8_t *key, uint32_t types)
{
    rss_set_key(&g_c, key, 40);
    g_c.hash_types = types;
}

/* 帧应该报告 report，哈希是 addrs（n 字节）接上端口（ports 时）的哈希 */
static void check(const struct frame *f, uint16_t report, const uint8_t *key, const uint8_t *addrs,
                  unsigned n, bool ports, const char *what)
{
    uint8_t in[36];
    uint32_t h = 0xDEAD, want = 0;
    uint16_t r = rss_hash_frame(&g_c, f->b, f->len, &h);

    if (report != R(NONE)) {
        memcpy(in, addrs, n);
        memcpy(in + n, PORTS, 4);
        want = toeplitz_by_bits(key, in, n + (ports ? 4 : 0));
    }
    CHECK_U64(r, report, "%s: report type", what);
    CHECK_U64(h, want, "%s: hash", what);
}

/* ------------------------------------------------------------------ */

static const struct {
    uint8_t  addrs[8];
    uint16_t sport, dport;
    uint32_t ip, tcp;
} ms4[] = {
    { { 66, 9, 149, 187, 161, 142, 100, 80 }, 2794, 1766, 0x323e8fc2, 0x51ccc178 },
    { { 199, 92, 111, 2, 65, 69, 140, 83 }, 14230, 4739, 0xd718262a, 0xc626b0ea },
    { { 24, 19, 198, 95, 12, 22, 207, 184 }, 12898, 38024, 0xd2d0a5de, 0x5c2b394a },
    { { 38, 27, 205, 30, 209, 142, 163, 6 }, 48228, 2217, 0x82989176, 0xafc7327f },
    { { 153, 39, 163, 191, 202, 188, 127, 2 }, 44251, 1303, 0x5d1809c5, 0x10e828a2 },
};

static const struct {
    uint8_t  addrs[32];
    uint16_t sport, dport;
    uint32_t ip, tcp;
} ms6[] = {
    { { 0x3f, 0xfe, 0x25, 0x01, 0x02, 0, 0x1f, 0xff, 0, 0, 0, 0, 0, 0, 0, 7,
        0x3f, 0xfe, 0x25, 0x01, 0x02, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 1 },
      2794, 1766, 0x2cc18cd5, 0x40207d3d },
    { { 0x3f, 0xfe, 0x05, 0x01, 0, 8, 0, 0, 0x02, 0x60, 0x97, 0xff, 0xfe, 0x40, 0xef, 0xab,
        0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
      14230, 4739, 0x0f0c461c, 0xdde51bbf },
    { { 0x3f, 0xfe, 0x19, 0, 0x45, 0x45, 0, 3, 0x02, 0, 0xf8, 0xff, 0xfe, 0x21, 0x67, 0xcf,
        0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0, 0xf8, 0xff, 0xfe, 0x21, 0x67, 0xcf },
      44251, 38024, 0x4b61e985, 0x02d1feef },
};

static void be_ports(uint8_t p[4], uint16_t s, uint16_t d)
{
    p[0] = (uint8_t)(s >> 8);
    p[1] = (uint8_t)s;
    p[2] = (uint8_t)(d >> 8);
    p[3] = (uint8_t)d;
}

static void case_ms_vectors(void)
{
    uint8_t p[4];
    struct frame f;
    uint32_t h;
    unsigned i;

    T_CASE("the hash of the frames in Microsoft's verification suite");
    for (i = 0; i < sizeof(ms4) / sizeof(ms4[0]); i++) {
        be_ports(p, ms4[i].sport, ms4[i].dport);
        f = ipv4(0, 6, ms4[i].addrs, p, 0, 0);
        config(ms_key, T(IPv4) | T(TCPv4));
        CHECK_U64(rss_hash_frame(&g_c, f.b, f.len, &h), R(TCPv4), "IPv4 row %u with ports", i);
        CHECK_U64(h, ms4[i].tcp, "IPv4 row %u with ports", i);
        config(ms_key, T(IPv4));
        CHECK_U64(rss_hash_frame(&g_c, f.b, f.len, &h), R(IPv4), "IPv4 row %u", i);
        CHECK_U64(h, ms4[i].ip, "IPv4 row %u", i);
    }
    for (i = 0; i < sizeof(ms6) / sizeof(ms6[0]); i++) {
        be_ports(p, ms6[i].sport, ms6[i].dport);
        f = ipv6(0, 6, ms6[i].addrs, p, NO_EXT);
        config(ms_key, T(IPv6) | T(TCPv6));
        CHECK_U64(rss_hash_frame(&g_c, f.b, f.len, &h), R(TCPv6), "IPv6 row %u with ports", i);
        CHECK_U64(h, ms6[i].tcp, "IPv6 row %u with ports", i);
        config(ms_key, T(IPv6));
        CHECK_U64(rss_hash_frame(&g_c, f.b, f.len, &h), R(IPv6), "IPv6 row %u", i);
        CHECK_U64(h, ms6[i].ip, "IPv6 row %u", i);
    }

    T_CASE("random keys and addresses agree with a hash computed bit by bit");
    srandom(1);
    for (i = 0; i < 200; i++) {
        uint8_t key[40], a[32];
        unsigned k;

        for (k = 0; k < sizeof(key); k++)
            key[k] = (uint8_t)random();
        for (k = 0; k < sizeof(a); k++)
            a[k] = (uint8_t)random();
        config(key, ALL);
        f = i & 1 ? ipv6(0, 17, a, PORTS, NO_EXT) : ipv4(0, 6, a, PORTS, 0, 0);
        check(&f, i & 1 ? R(UDPv6) : R(TCPv4), key, a, i & 1 ? 32 : 8, true, "random");
    }

    T_CASE("a key shorter than 40 bytes counts as zero beyond its end");
    {
        uint8_t key[40] = { 0 };

        memcpy(key, ms_key, 7);
        rss_set_key(&g_c, ms_key, 7);
        f = ipv4(0, 6, A4, PORTS, 0, 0);
        check(&f, R(TCPv4), key, A4, 8, true, "7-byte key");
        rss_set_key(&g_c, ms_key, 0);
        CHECK_U64(rss_hash_frame(&g_c, f.b, f.len, &h), R(TCPv4), "empty key");
        CHECK_U64(h, 0, "empty key");
    }
}

static void case_types(void)
{
    static const struct { uint32_t types; uint16_t tcp4, udp4, tcp6, udp6; } want[] = {
        { ALL, R(TCPv4), R(UDPv4), R(TCPv6), R(UDPv6) },
        { T(IPv4) | T(IPv6), R(IPv4), R(IPv4), R(IPv6), R(IPv6) },
        { T(TCPv4) | T(TCPv6), R(TCPv4), R(NONE), R(TCPv6), R(NONE) },
        { T(UDPv4) | T(UDPv6), R(NONE), R(UDPv4), R(NONE), R(UDPv6) },
        { T(TCPv4) | T(IPv4), R(TCPv4), R(IPv4), R(NONE), R(NONE) },
        { T(UDPv6) | T(IPv6), R(NONE), R(NONE), R(IPv6), R(UDPv6) },
        { 0, R(NONE), R(NONE), R(NONE), R(NONE) },
    };
    struct frame t4 = ipv4(0, 6, A4, PORTS, 0, 0), u4 = ipv4(0, 17, A4, PORTS, 0, 0);
    struct frame t6 = ipv6(0, 6, A6, PORTS, NO_EXT), u6 = ipv6(0, 17, A6, PORTS, NO_EXT);
    unsigned i;

    T_CASE("the enabled hash types choose the fields: ports, else addresses, else no hash");
    for (i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        config(ms_key, want[i].types);
        check(&t4, want[i].tcp4, ms_key, A4, 8, want[i].tcp4 == R(TCPv4), "TCPv4");
        check(&u4, want[i].udp4, ms_key, A4, 8, want[i].udp4 == R(UDPv4), "UDPv4");
        check(&t6, want[i].tcp6, ms_key, A6, 32, want[i].tcp6 == R(TCPv6), "TCPv6");
        check(&u6, want[i].udp6, ms_key, A6, 32, want[i].udp6 == R(UDPv6), "UDPv6");
    }
}

static void case_headers(void)
{
    struct frame f;
    unsigned i;

    config(ms_key, ALL);
    T_CASE("IPv4: options are skipped, other protocols and every fragment use the addresses only");
    f = ipv4(0, 6, A4, PORTS, 10, 0);
    check(&f, R(TCPv4), ms_key, A4, 8, true, "10 words of options");
    f = ipv4(0, 6, A4, PORTS, 0, 0x4000);
    check(&f, R(TCPv4), ms_key, A4, 8, true, "Don't Fragment");
    f = ipv4(0, 1, A4, PORTS, 0, 0);
    check(&f, R(IPv4), ms_key, A4, 8, false, "ICMP");
    f = ipv4(0, 17, A4, PORTS, 0, 0x2000);
    check(&f, R(IPv4), ms_key, A4, 8, false, "first fragment");
    f = ipv4(0, 17, A4, PORTS, 0, 0x0001);
    check(&f, R(IPv4), ms_key, A4, 8, false, "last fragment, small offset");
    f = ipv4(0, 17, A4, PORTS, 0, 0x0100);
    check(&f, R(IPv4), ms_key, A4, 8, false, "last fragment, large offset");

    T_CASE("IPv6: extension headers are skipped, a fragment uses the addresses only");
    f = ipv6(0, 6, A6, PORTS, (const uint8_t *)"\x00\x2B\x3C\x33\xFF");
    check(&f, R(TCPv6), ms_key, A6, 32, true, "hop-by-hop, routing, destination, AH");
    f = ipv6(0, 17, A6, PORTS, (const uint8_t *)"\x00\x2C\xFF");
    check(&f, R(IPv6), ms_key, A6, 32, false, "fragment");
    f = ipv6(0, 59, A6, PORTS, NO_EXT);
    check(&f, R(IPv6), ms_key, A6, 32, false, "no next header");
    f = ipv6(0, 6, A6, PORTS, (const uint8_t *)"\x3C\x3C\x3C\x3C\x3C\x3C\x3C\x3C\xFF");
    check(&f, R(TCPv6), ms_key, A6, 32, true, "8 extension headers");
    f = ipv6(0, 6, A6, PORTS, (const uint8_t *)"\x3C\x3C\x3C\x3C\x3C\x3C\x3C\x3C\x3C\xFF");
    check(&f, R(IPv6), ms_key, A6, 32, false, "9 extension headers");

    T_CASE("VLAN tags do not change the hash; a third one and other protocols get no hash");
    for (i = 0; i <= 2; i++) {
        f = ipv4(i, 6, A4, PORTS, 0, 0);
        check(&f, R(TCPv4), ms_key, A4, 8, true, "tagged IPv4");
        f = ipv6(i, 17, A6, PORTS, NO_EXT);
        check(&f, R(UDPv6), ms_key, A6, 32, true, "tagged IPv6");
    }
    f = ipv4(3, 6, A4, PORTS, 0, 0);
    check(&f, R(NONE), ms_key, A4, 8, false, "three tags");
    f = ether(0x0806, 0);
    f.len += 46;
    check(&f, R(NONE), ms_key, A4, 8, false, "ARP");
}

/* 每种帧截成每一种长度。把帧放在分配的内存末尾，多读一个字节 ASan 就报告 */
static void case_truncated(void)
{
    struct frame whole[3] = {
        ipv4(1, 6, A4, PORTS, 2, 0), ipv6(2, 17, A6, PORTS, NO_EXT),
        ipv6(0, 6, A6, PORTS, (const uint8_t *)"\x00\x3C\xFF"),
    };
    static const unsigned addrs[3] = { 8, 32, 32 };
    static const unsigned ports_at[3] = { 28, 40, 40 + 8 + 16 };
    unsigned i, len;

    config(ms_key, ALL);
    T_CASE("truncated frames: no port means the addresses, no whole IP header means no hash");
    for (i = 0; i < 3; i++) {
        const uint8_t *a = i ? A6 : A4;
        unsigned ip = whole[i].ip, ip_len = i ? 40 : 20;

        for (len = 0; len <= whole[i].len; len++) {
            uint8_t *p = malloc(len ? len : 1), in[36];
            bool ports = len >= ip + ports_at[i] + 4, has_ip = len >= ip + ip_len;
            uint32_t h = 1, want = 0;
            uint16_t r;

            memcpy(p, whole[i].b, len);
            memcpy(in, a, addrs[i]);
            memcpy(in + addrs[i], PORTS, 4);
            if (has_ip)
                want = toeplitz_by_bits(ms_key, in, addrs[i] + (ports ? 4 : 0));
            r = rss_hash_frame(&g_c, p, len, &h);
            CHECK(h == want && !r == !has_ip, "frame %u cut to %u bytes: report %u hash 0x%x, "
                  "want 0x%x", i, len, r, h, want);
            free(p);
        }
    }

    T_CASE("a version or header length that contradicts the EtherType gets no hash");
    whole[0].b[whole[0].ip] = 0x65;
    check(&whole[0], R(NONE), ms_key, A4, 8, false, "version 6 in an IPv4 frame");
    whole[0].b[whole[0].ip] = 0x44;
    check(&whole[0], R(NONE), ms_key, A4, 8, false, "IHL 4");
    whole[1].b[whole[1].ip] = 0x40;
    check(&whole[1], R(NONE), ms_key, A6, 32, false, "version 4 in an IPv6 frame");
}

int main(int argc, char **argv)
{
    unsigned i;

    T_MAIN_BEGIN();
    for (i = 0; i < sizeof(A6); i++)
        A6[i] = (uint8_t)(0x20 + 7 * i);
    case_ms_vectors();
    case_types();
    case_headers();
    case_truncated();
    return T_SUMMARY();
}
