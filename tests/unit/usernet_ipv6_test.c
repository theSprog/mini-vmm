/* tests/unit/usernet_ipv6_test.c — 用户态协议栈的 IPv6：首部、扩展首部、分片、ICMPv6，和经过它的 UDP
 *
 * 判据来源：
 *   - 首部、扩展首部的次序和不认识时怎么办、分片（重叠的整个作废）、伪首部：RFC 8200 3、4、8.1；只有
 *     一片的包：RFC 6946。
 *   - 差错消息的类型、代码、指针、带回多少、什么时候不报告：RFC 4443 2.4、3。
 *   - 地址的分类：RFC 4291 2.5、2.7，链路本地的源地址不能转发：RFC 4007 第 9 节。
 *   - 参考帧按这些格式拼成，由 tshark 解析并确认过校验和。
 */
#include "usernet_ipv6_harness.h"

static const uint8_t ping6[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x21, 0x3a, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x80, 0x00, 0xae, 0x4b, 0x12, 0x34,
    0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64, 0x61, 0x74, 0x61, 0x20,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x20, 0x6f,
    0x64, 0x64, 0x2e,
};
static const uint8_t pong6[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x21, 0x3a, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54,
    0x00, 0xff, 0xfe, 0x12, 0x34, 0x56, 0x81, 0x00, 0xad, 0x4b, 0x12, 0x34,
    0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64, 0x61, 0x74, 0x61, 0x20,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x20, 0x6f,
    0x64, 0x64, 0x2e,
};
static const uint8_t ping_all[] = {
    0x33, 0x33, 0x00, 0x00, 0x00, 0x01, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x08, 0x3a, 0x01, 0xfe, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x80, 0x00, 0xfe, 0x79, 0x00, 0x01,
    0x00, 0x01,
};
static const uint8_t pong_all[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x08, 0x3a, 0x40, 0xfe, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50, 0x54,
    0x00, 0xff, 0xfe, 0x12, 0x34, 0x56, 0x81, 0x00, 0xfd, 0xfa, 0x00, 0x01,
    0x00, 0x01,
};
static const uint8_t question6[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x10, 0x11, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x9c, 0x40, 0x27, 0x0f, 0x00, 0x10,
    0xef, 0x65, 0x71, 0x75, 0x65, 0x73, 0x74, 0x69, 0x6f, 0x6e,
};
static const uint8_t answer6[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x11, 0x40, 0x20, 0x01,
    0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x07, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54,
    0x00, 0xff, 0xfe, 0x12, 0x34, 0x56, 0x27, 0x0f, 0x9c, 0x40, 0x00, 0x0e,
    0x6f, 0xd2, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72,
};
static const uint8_t probe_port6[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x0d, 0x11, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x9c, 0x40, 0x82, 0x9a, 0x00, 0x0d,
    0x56, 0xae, 0x70, 0x72, 0x6f, 0x62, 0x65,
};
static const uint8_t port_unreachable6[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x3d, 0x3a, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54,
    0x00, 0xff, 0xfe, 0x12, 0x34, 0x56, 0x01, 0x04, 0x47, 0xdf, 0x00, 0x00,
    0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0x0d, 0x11, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x9c, 0x40, 0x82, 0x9a, 0x00, 0x0d,
    0x56, 0xae, 0x70, 0x72, 0x6f, 0x62, 0x65,
};
static const uint8_t no_route6[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x86, 0xdd, 0x60, 0x00, 0x00, 0x00, 0x00, 0x40, 0x3a, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0xfd, 0x6d, 0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54,
    0x00, 0xff, 0xfe, 0x12, 0x34, 0x56, 0x01, 0x00, 0x47, 0xe0, 0x00, 0x00,
    0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0x10, 0x11, 0x40, 0xfd, 0x6d,
    0x76, 0x6d, 0x6d, 0x00, 0x00, 0x00, 0x50, 0x54, 0x00, 0xff, 0xfe, 0x12,
    0x34, 0x56, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x9c, 0x40, 0x27, 0x0f, 0x00, 0x10,
    0xef, 0x65, 0x71, 0x75, 0x65, 0x73, 0x74, 0x69, 0x6f, 0x6e,
};

/* ------------------------------------------------------------------ */
/* ping 和首部                                                         */
/* ------------------------------------------------------------------ */

static void case_ping(void)
{
    T_CASE("IPv6: a ping and its answer, compared with frames tshark has checked");
    fresh6();
    INPUT(ping6);
    EXPECT_ONE(pong6, "the gateway");
    CHECK_U64(delta(USERNET_IPV6_RX), 1, "ipv6.rx");
    CHECK_U64(delta(USERNET_IPV4_RX), 0, "ipv4.rx");
    INPUT(ping_all);
    EXPECT_ONE(pong_all, "whoever is on the link");
    send6(GUEST6, DNS6, P_ICMP6, 64, ping6 + IP6_DATA, sizeof(ping6) - IP6_DATA);
    CHECK_U64(g_nr_out, 1, "the name server");
    check_addr(out6(0, "the name server").src, ADDR(DNS6), "the name server");
    send6(GUEST_LL, GATEWAY_LL, P_ICMP6, 1, ping6 + IP6_DATA, sizeof(ping6) - IP6_DATA);
    CHECK_U64(g_nr_out, 1, "the link-local address, with a hop limit of 1");
    check_addr(out6(0, "link-local").src, ADDR(GATEWAY_LL), "link-local");
    send6("::", "ff02::1", P_ICMP6, 64, ping6 + IP6_DATA, sizeof(ping6) - IP6_DATA);
    expect_dropped(USERNET_ICMP_BROADCAST, "from a host that cannot be answered");
}

static void case_header(void)
{
    static const struct { size_t off; uint8_t value; int want; const char *what; } bad[] = {
        { IP6_HDR, 0x45, USERNET_IPV6_BAD_VERSION, "version 4" },
        { IP6_LEN + 1, 34, USERNET_IPV6_BAD_LENGTH, "one byte more than received" },
        { IP6_LEN, 0x80, USERNET_IPV6_BAD_LENGTH, "much more than received" },
        { ETH_DST, 0x33, USERNET_ETH_NOT_FOR_US, "to another MAC address" },
    };
    size_t i;

    T_CASE("IPv6: version and length");
    fresh6();
    make6(GUEST6, GATEWAY6, P_NONE, 64, "", 0, P_NONE, 0);
    g_f[IP6_LEN + 1] = 1;
    input(g_f, g_len);
    expect_dropped(USERNET_IPV6_BAD_LENGTH, "one byte claimed, none received");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        BASE(ping6);
        g_f[bad[i].off] = bad[i].value;
        input(g_f, g_len);
        expect_dropped(bad[i].want, bad[i].what);
    }
    input(ping6, IP6_DATA - 1);
    expect_dropped(USERNET_IPV6_BAD_LENGTH, "header cut short");

    T_CASE("IPv6: padding is not part of the packet, the addresses are part of the checksum");
    BASE(ping6);
    memset(g_f + g_len, 0xee, 20);
    input(g_f, g_len + 20);
    EXPECT_ONE(pong6, "padded");
    for (i = 0; i < 32 * 8; i++) {
        BASE(ping6);
        g_f[IP6_SRC + i / 8] ^= (uint8_t)(1 << i % 8);
        input(g_f, g_len);
        CHECK_U64(g_nr_out, 0, "bit %zu of the addresses flipped: frames", i);
    }
}

static void case_addresses(void)
{
    static const struct { const char *src, *dst; int want; const char *what; } bad[] = {
        { GATEWAY6, GATEWAY6, USERNET_IP_BAD_SOURCE, "from the gateway itself" },
        { GATEWAY_LL, GATEWAY6, USERNET_IP_BAD_SOURCE, "from its link-local address" },
        { DNS6, GATEWAY6, USERNET_IP_BAD_SOURCE, "from the name server" },
        { "fd6d:766d:6d00::", GATEWAY6, USERNET_IP_BAD_SOURCE, "from any router" },
        { FAR6, GATEWAY6, USERNET_IP_BAD_SOURCE, "from another network" },
        { "ff02::1", GATEWAY6, USERNET_IP_BAD_SOURCE, "from a group" },
        { "::1", GATEWAY6, USERNET_IP_BAD_SOURCE, "from the loopback address" },
        { "::", GATEWAY6, USERNET_IP_BAD_SOURCE, "from no address to one host" },
        { GUEST6, "fd6d:766d:6d00::9", USERNET_IP_NOT_FOR_US, "to another host" },
        { GUEST6, "fe80::9", USERNET_IP_NOT_FOR_US, "to another link-local host" },
        { GUEST6, "::1", USERNET_IP_NOT_FOR_US, "to the loopback address" },
        { GUEST6, "::", USERNET_IP_NOT_FOR_US, "to no address" },
        { GUEST6, "::7f00:1", USERNET_IP_NOT_FOR_US, "to an IPv4-compatible address" },
        { GUEST6, "ff02::16", USERNET_IP_NOT_FOR_US, "to a group nobody here is in" },
        { GUEST6, "ff05::1", USERNET_IP_NOT_FOR_US, "to a group of a larger network" },
        { GUEST6, "::ffff:127.0.0.1", USERNET_IPV6_MAPPED, "to 127.0.0.1" },
        { GUEST6, "::ffff:10.0.2.2", USERNET_IPV6_MAPPED, "to the IPv4 gateway" },
        { "::ffff:10.0.2.15", GATEWAY6, USERNET_IPV6_MAPPED, "from the IPv4 guest" },
        { "::ffff:0.0.0.0", "ff02::1", USERNET_IPV6_MAPPED, "from no IPv4 address" },
    };
    size_t i;

    T_CASE("IPv6: which addresses are taken");
    fresh6();
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        send6(bad[i].src, bad[i].dst, P_ICMP6, 64, ping6 + IP6_DATA, sizeof(ping6) - IP6_DATA);
        expect_dropped(bad[i].want, bad[i].what);
    }
    BASE(ping6);
    memcpy(g_f, "\x33\x33\0\0\0\1", 6);
    input(g_f, g_len);
    expect_dropped(USERNET_IP_LINK_GROUP, "to one host in a frame for a group");

    T_CASE("IPv6: a link-local source goes nowhere else");
    send6(GUEST_LL, FAR6, P_UDP, 64, question6 + IP6_DATA, sizeof(question6) - IP6_DATA);
    expect_error6(USERNET_IP_BAD_SOURCE, GATEWAY_LL, 1, 2, 0, "beyond the scope of the source");
}

static void case_hops(void)
{
    static const uint8_t data[1400];

    T_CASE("IPv6: the last hop is reported, by the gateway");
    fresh6();
    send6(GUEST6, FAR6, P_UDP, 1, question6 + IP6_DATA, sizeof(question6) - IP6_DATA);
    expect_error6(USERNET_IP_TTL_EXPIRED, GATEWAY6, 3, 0, 0, "hop limit used up");

    T_CASE("IPv6: an error quotes as much as fits into the smallest MTU");
    send6(GUEST6, FAR6, P_UDP, 1, data, sizeof(data));
    expect_drop(USERNET_IP_TTL_EXPIRED, "1400 bytes");
    CHECK_U64(out6(0, "1400 bytes").len, 1280 - 40, "length");

    T_CASE("IPv6: protocols nobody knows");
    send6(GUEST6, GATEWAY6, 253, 64, data, 8);
    expect_error6(USERNET_IP_UNKNOWN_PROTO, GATEWAY6, 4, 1, 6, "protocol 253");
    send6(GUEST6, FAR6, 253, 64, data, 8);
    expect_error6(USERNET_IP_UNKNOWN_PROTO, GATEWAY6, 1, 1, 0, "to another network");
    send6(GUEST6, GATEWAY6, 1, 64, data, 8);
    expect_error6(USERNET_IP_UNKNOWN_PROTO, GATEWAY6, 4, 1, 6, "ICMP for IPv4");
    send6(GUEST6, GATEWAY6, P_NONE, 64, data, 0);
    expect_dropped(USERNET_IP_UNKNOWN_PROTO, "nothing inside");
    send6(GUEST6, "ff02::1", 253, 64, data, 8);
    expect_dropped(USERNET_IP_UNKNOWN_PROTO, "to a group");
}

/* ------------------------------------------------------------------ */
/* 扩展首部                                                            */
/* ------------------------------------------------------------------ */

/* 从 GUEST6 发往 dst：第一个首部是 first，chain 后面接着一个 UDP 包 question */
static void send_chain(const char *dst, uint8_t first, const void *chain, size_t len)
{
    uint8_t data[256];

    memcpy(data, chain, len);
    memcpy(data + len, question6 + IP6_DATA, sizeof(question6) - IP6_DATA);
    make6(GUEST6, dst, first, 64, data, len + sizeof(question6) - IP6_DATA, P_UDP, len);
    input(g_f, g_len);
}

#define CHAIN(dst, first, ...)                                                  \
    do {                                                                        \
        const uint8_t chain_[] = { __VA_ARGS__ };                               \
        send_chain(dst, first, chain_, sizeof(chain_));                         \
    } while (0)

static void case_extensions(void)
{
    T_CASE("IPv6: the chain of headers is followed to its end");
    fresh6();
    CHAIN(FAR6, P_HOP_BY_HOP,
          P_DST_OPTS, 0, 5, 2, 0, 0, 1, 0,                              /* router alert、PadN */
          P_ROUTING, 1, 0x1e, 3, 9, 9, 9, 0, 0, 1, 5, 0, 0, 0, 0, 0,    /* 不认识，可以跳过 */
          P_UDP, 0, 0, 0, 0, 0, 0, 0);
    expect_sent(ADDR(FAR6), 9999, "question", 8, "four headers");
    CHECK_U64(delta(USERNET_IPV6_RX), 1, "ipv6.rx");

    T_CASE("IPv6: hop-by-hop options can only be the first header");
    CHAIN(FAR6, P_DST_OPTS, P_HOP_BY_HOP, 0, 1, 4, 0, 0, 0, 0, P_UDP, 0, 1, 4, 0, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 1, 40, "second");
    CHAIN(FAR6, P_HOP_BY_HOP, P_HOP_BY_HOP, 0, 1, 4, 0, 0, 0, 0, P_UDP, 0, 1, 4, 0, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 1, 40, "twice");

    T_CASE("IPv6: a route the packet has not finished is refused");
    CHAIN(GATEWAY6, P_ROUTING, P_UDP, 0, 0, 1, 0, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 0, 42, "one segment left");

    T_CASE("IPv6: the pointer names the header that led to an unknown protocol");
    CHAIN(GATEWAY6, P_DST_OPTS, 253, 0, 1, 4, 0, 0, 0, 0);
    expect_error6(USERNET_IP_UNKNOWN_PROTO, GATEWAY6, 4, 1, 40, "behind an extension header");

    T_CASE("IPv6: a chain that is cut off");
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 9, 1, 4, 0, 0, 0, 0);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "longer than the packet");
    send6(GUEST6, GATEWAY6, P_DST_OPTS, 64, "\x11\0\1\3\0\0\0", 7);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "seven bytes");
    send6(GUEST6, GATEWAY6, P_FRAGMENT, 64, "\x11\0\0\1\0\0\0", 7);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "seven bytes of a fragment header");
}

/* 不认识的选项怎么办，由它的类型的最高两位决定 */
static void case_options(void)
{
    T_CASE("IPv6: an unknown option says itself what is to be done");
    fresh6();
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 0, 0x5e, 1, 9, 0, 0, 0);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "discard");
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 0, 0, 0x9e, 1, 9, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 2, 43, "discard and report");
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 0, 0xde, 1, 9, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 2, 42, "report unless it was a group");
    CHAIN("ff02::1", P_DST_OPTS, P_UDP, 0, 0x9e, 1, 9, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 2, 42, "a group, report anyway");
    CHAIN("ff02::1", P_DST_OPTS, P_UDP, 0, 0xde, 1, 9, 0, 0, 0);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "a group, no report");

    T_CASE("IPv6: an option that does not fit its header");
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 0, 0x1e, 5, 0, 0, 0, 0);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 0, 42, "one byte too long");
    CHAIN(GATEWAY6, P_DST_OPTS, P_UDP, 0, 0, 0, 0, 0, 0, 0x1e);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 0, 47, "without a length");
}

/* ------------------------------------------------------------------ */
/* 分片                                                                */
/* ------------------------------------------------------------------ */

static uint8_t g_msg[UINT16_MAX + 1];       /* 一个 ping，从 ICMPv6 首部开始 */

static void make_ping(size_t len)
{
    struct in6_addr a[2] = { ADDR(GUEST6), ADDR(GATEWAY6) };
    uint16_t sum;
    size_t i;

    memcpy(g_msg, "\x80\0\0\0\x12\x34\0\7", 8);
    for (i = 8; i < len; i++)
        g_msg[i] = (uint8_t)(i * 7 + i / 256);
    sum = ref_checksum6(a[0].s6_addr, P_ICMP6, g_msg, len);
    g_msg[2] = (uint8_t)(sum >> 8);
    g_msg[3] = (uint8_t)sum;
}

/* 分片首部里写着 next，内容是 data 的 [first, first + len) */
static void send_fragment(const char *dst, uint8_t next, uint32_t id, const uint8_t *data,
                          size_t first, size_t len, bool more)
{
    uint8_t f[USERNET_FRAME_MAX] = {
        next, 0, (uint8_t)(first >> 8), (uint8_t)(first | more),
        (uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id,
    };

    memcpy(f + 8, data + first, len);
    make6(GUEST6, dst, P_FRAGMENT, 64, f, 8 + len, P_NONE, 0);
    input(g_f, g_len);
}

/* 上一次输入引出的分片拼起来是 g_msg 的回答 */
static void expect_long_pong(size_t len, const char *what)
{
    static uint8_t got[UINT16_MAX];
    struct in6_addr a[2] = { ADDR(GATEWAY6), ADDR(GUEST6) };
    size_t at = 0;
    unsigned i;

    expect_drop(-1, what);
    CHECK_U64(g_nr_out, (len + 1447) / 1448, "%s: fragments", what);
    for (i = 0; i < g_nr_out; i++) {
        struct out6 o = out6(i, what);
        const uint8_t *h = o.data;
        bool more = i + 1 < g_nr_out;

        check_addr(o.src, a[0], what);
        check_addr(o.dst, a[1], what);
        CHECK(o.next == P_FRAGMENT && h[0] == P_ICMP6 && !h[1], "%s: header of %u", what, i);
        CHECK_U64(h[2] << 8 | h[3], at | more, "%s: position of %u", what, i);
        CHECK(!memcmp(h + 4, out6(0, what).data + 4, 4), "%s: identification of %u", what, i);
        CHECK(!more || o.len == 1456, "%s: length of %u is %zu", what, i, o.len);
        if (at + o.len - 8 <= sizeof(got))
            memcpy(got + at, h + 8, o.len - 8);
        at += o.len - 8;
    }
    CHECK_U64(at, len, "%s: length", what);
    CHECK_U64(got[0], 129, "%s: type", what);
    CHECK(!memcmp(got + 4, g_msg + 4, len - 4), "%s: content", what);
    CHECK_U64(ref_checksum6(a[0].s6_addr, P_ICMP6, got, len), 0, "%s: checksum", what);
}

static void case_fragments(void)
{
    const size_t whole[] = { 3000, 65535 };
    size_t i, at;

    T_CASE("IPv6: fragments in any order become one packet, the answer is fragmented too");
    for (i = 0; i < 2; i++) {
        fresh6();
        make_ping(whole[i]);
        for (at = 1448; at < whole[i]; at += 1448)
            send_fragment(GATEWAY6, P_ICMP6, 0x12345678, g_msg, at,
                          whole[i] - at < 1448 ? whole[i] - at : 1448, at + 1448 < whole[i]);
        CHECK_U64(g_nr_out, 0, "incomplete");
        send_fragment(GATEWAY6, P_ICMP6, 0x12345678, g_msg, 0, 1448, true);
        expect_long_pong(whole[i], i ? "65535 bytes" : "3000 bytes");
    }

    T_CASE("IPv6: the protocol of the later fragments does not matter");
    make_ping(3000);
    send_fragment(GATEWAY6, P_UDP, 1, g_msg, 1448, 1552 - 104, true);
    send_fragment(GATEWAY6, P_ICMP6, 1, g_msg, 0, 1448, true);
    send_fragment(GATEWAY6, 253, 1, g_msg, 2896, 104, false);
    expect_long_pong(3000, "three protocols");

    T_CASE("IPv6: a packet of one fragment has nothing to do with others");
    make_ping(100);
    send_fragment(GATEWAY6, P_ICMP6, 2, g_msg, 1000, 8, true);
    send_fragment(GATEWAY6, P_ICMP6, 2, g_msg, 0, 100, false);
    CHECK_U64(g_nr_out, 1, "answered");
    CHECK(!memcmp(out6(0, "answer").data + 4, g_msg + 4, 96), "content");
    CHECK_U64(delta(USERNET_FRAG_RX), 0, "not counted as a fragment");

    T_CASE("IPv6: who cuts a packet allows the host to cut it again");
    CHAIN(FAR6, P_FRAGMENT, P_UDP, 0, 0, 0, 0, 0, 0, 9);
    expect_sent(ADDR(FAR6), 9999, "question", 8, "a packet of one fragment");
    CHECK(!g_sent.d.dont_fragment, "must not be cut");
}

static void case_overlap(void)
{
    T_CASE("IPv6: overlapping fragments spoil the whole packet");
    fresh6();
    make_ping(64);
    send_fragment(GATEWAY6, P_ICMP6, 3, g_msg, 0, 32, true);
    send_fragment(GATEWAY6, P_ICMP6, 3, g_msg, 24, 16, true);
    expect_dropped(USERNET_FRAG_BAD, "eight bytes twice");
    send_fragment(GATEWAY6, P_ICMP6, 3, g_msg, 40, 24, false);
    expect_dropped(-1, "the start of a new one");
    CHECK_U64(delta(USERNET_FRAG_REASSEMBLED), 0, "reassembled");

    T_CASE("IPv6: fragments that touch do not overlap");
    send_fragment(GATEWAY6, P_ICMP6, 4, g_msg, 0, 8, true);
    send_fragment(GATEWAY6, P_ICMP6, 4, g_msg, 16, 8, true);
    send_fragment(GATEWAY6, P_ICMP6, 4, g_msg, 8, 8, true);
    send_fragment(GATEWAY6, P_ICMP6, 4, g_msg, 24, 40, false);
    CHECK_U64(g_nr_out, 1, "answered");
}

static void case_bad_fragments(void)
{
    static const uint8_t inner[16] = { P_ICMP6, 0, 0, 1 };

    T_CASE("IPv6: impossible fragments are reported with the field that is wrong");
    fresh6();
    make_ping(1000);
    send_fragment(GATEWAY6, P_ICMP6, 5, g_msg, 0, 15, true);
    expect_error6(USERNET_FRAG_BAD, GATEWAY6, 4, 0, 4, "15 bytes, more follow");
    send_fragment(GATEWAY6, P_ICMP6, 5, g_msg, 65528, 8, false);
    expect_error6(USERNET_FRAG_BAD, GATEWAY6, 4, 0, 42, "ends at 65536");
    send_fragment(GATEWAY6, P_ICMP6, 5, g_msg, 8, 0, true);
    expect_dropped(USERNET_FRAG_BAD, "empty");

    T_CASE("IPv6: what cannot be inside a fragment");
    send_fragment(GATEWAY6, P_FRAGMENT, 6, inner, 0, 8, true);
    send_fragment(GATEWAY6, P_FRAGMENT, 6, inner, 8, 8, false);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "another fragment");
    send_fragment(GATEWAY6, P_FRAGMENT, 6, inner, 0, 16, false);
    expect_dropped(USERNET_IPV6_BAD_EXTENSION, "another one, in a packet of one fragment");
    send_fragment(GATEWAY6, P_HOP_BY_HOP, 6, inner, 0, 16, false);
    expect_error6(USERNET_IPV6_BAD_EXTENSION, GATEWAY6, 4, 1, 40, "hop-by-hop options");
    send_fragment(GATEWAY6, P_HOP_BY_HOP, 6, inner, 0, 8, true);
    send_fragment(GATEWAY6, P_HOP_BY_HOP, 6, inner, 8, 8, false);
    expect_drop(USERNET_IPV6_BAD_EXTENSION, "hop-by-hop options in two fragments");
    CHECK_U64(g_nr_out, 1, "reported");
    CHECK(!memcmp(out6(0, "two fragments").data, "\4\1", 2), "type 4, code 1");

    T_CASE("IPv6: a packet that stays incomplete is reported after 60 seconds");
    send_fragment(GATEWAY6, P_ICMP6, 7, g_msg, 0, 104, true);
    CHECK_U64(usernet_deadline(g_un), START_MS + 60000, "deadline");
    usernet_set_time(g_un, START_MS + 30000);
    INPUT(who_is_gateway);              /* 免得到时候还要问它的 MAC */
    begin();
    usernet_set_time(g_un, START_MS + 60000);
    usernet_expire(g_un);
    expect_drop(USERNET_FRAG_TIMEOUT, "timeout");
    CHECK_U64(g_nr_out, 1, "reported");
    CHECK(!memcmp(out6(0, "timeout").data, "\3\1", 2), "type 3, code 1");
    CHECK(!memcmp(out6(0, "timeout").data + 48, g_msg, 104), "with the first fragment");
}

/* ------------------------------------------------------------------ */
/* UDP 和流                                                            */
/* ------------------------------------------------------------------ */

static void case_udp(void)
{
    T_CASE("UDP over IPv6: a question to another host and its answer");
    fresh6();
    INPUT(question6);
    expect_sent(ADDR(FAR6), 9999, "question", 8, "question");
    CHECK(g_sent.d.ttl == 63 && g_sent.d.dont_fragment, "TTL %u", g_sent.d.ttl);
    begin();
    usernet_flow_input(g_un, g_sent.sock->flow, &(struct usernet_dgram){
        .addr = ADDR(FAR6), .port = 9999, .data = "answer", .len = 6 });
    EXPECT_ONE(answer6, "answer");

    T_CASE("UDP over IPv6: a port nobody listens on");
    INPUT(probe_port6);
    expect_sent(in6addr_loopback, 33434, "probe", 5, "the gateway is the host itself");
    CHECK_U64(g_sent.d.ttl, 255, "TTL");
    usernet_set_host_loopback(g_un, false);
    INPUT(probe_port6);
    expect_drop(USERNET_FLOW_NO_SOCKET, "loopback off");
    expect_out(0, port_unreachable6, sizeof(port_unreachable6), "loopback off");

    T_CASE("UDP over IPv6: the checksum is not optional");
    BASE(question6);
    put16(IP6_DATA + 6, 0);
    input(g_f, g_len);
    expect_dropped(USERNET_UDP_BAD_CHECKSUM, "without one");
}

static void case_no_ipv6(void)
{
    T_CASE("a host without IPv6: the guest learns at once that there is no route");
    fresh6();
    g_send_result = -ENETUNREACH;
    INPUT(question6);
    expect_drop(USERNET_FLOW_SEND_FAILED, "no route");
    CHECK_U64(g_nr_out, 1, "frames");
    expect_out(0, no_route6, sizeof(no_route6), "no route");

    T_CASE("IPv6: a packet too big for the path");
    g_send_result = -EMSGSIZE;
    g_send_mtu = 1400;
    BASE(question6);
    input(g_f, g_len);
    expect_error6(USERNET_FLOW_SEND_FAILED, GATEWAY6, 2, 0, 1400, "packet too big");
}

/* 之前发往 addr 的 data 引来了 ROUTER6 的一条差错 */
static void host_reports(struct in6_addr reporter, uint8_t type, uint8_t code, uint32_t info,
                         struct in6_addr addr, uint16_t port, const void *data, size_t len)
{
    struct usernet_error e = {
        .type = type, .code = code, .info = info, .reporter = reporter,
        .about = { .addr = addr, .port = port, .data = data, .len = len },
    };

    begin();
    usernet_flow_error(g_un, g_sent.sock->flow, &e);
}

static void case_errors(void)
{
    T_CASE("IPv6: an error from a router on the way reaches the guest");
    fresh6();
    BASE(question6);
    input(g_f, g_len);
    host_reports(ADDR(ROUTER6), 3, 0, 0, ADDR(FAR6), 9999, "question", 8);
    expect_error6(-1, ROUTER6, 3, 0, 0, "hop limit used up");
    host_reports(ADDR(ROUTER6), 2, 0, 1300, ADDR(FAR6), 9999, "question", 8);
    expect_error6(-1, ROUTER6, 2, 0, 1300, "packet too big");
    host_reports(ADDR("fe80::1"), 1, 0, 0, ADDR(FAR6), 9999, "question", 8);
    expect_error6(-1, GATEWAY6, 1, 0, 0, "a reporter the guest cannot know");
    host_reports(ADDR(ROUTER6), 137, 0, 0, ADDR(FAR6), 9999, "question", 8);
    expect_dropped(USERNET_FLOW_BAD_DATA, "not an error");

    T_CASE("IPv6: a ping to another host");
    send6(GUEST6, FAR6, P_ICMP6, 9, ping6 + IP6_DATA, sizeof(ping6) - IP6_DATA);
    expect_sent(ADDR(FAR6), 0, g_f + IP6_DATA, sizeof(ping6) - IP6_DATA, "request");
    CHECK_U64(g_sent.sock->protocol, P_ICMP6, "protocol of the socket");
    host_reports(ADDR(ROUTER6), 3, 0, 0, ADDR(FAR6), 0, g_sent.data, g_sent.d.len);
    CHECK_U64(g_nr_out, 1, "error about it");
    /* 带回的是网关转发出去之后的样子，只有 hop limit 不是 guest 当初写的 */
    g_f[IP6_HOPS] = 64;
    expect_error6(-1, ROUTER6, 3, 0, 0, "error about it");
    begin();
    g_sent.data[0] = 129;
    usernet_flow_input(g_un, g_sent.sock->flow, &(struct usernet_dgram){
        .addr = ADDR(FAR6), .data = g_sent.data, .len = g_sent.d.len });
    CHECK_U64(g_nr_out, 1, "answer");
    check_addr(out6(0, "answer").src, ADDR(FAR6), "answer");
    CHECK(!memcmp(out6(0, "answer").data + 4, ping6 + IP6_DATA + 4, 29), "content");

    T_CASE("IPv6: no error about an error");
    send6(GUEST6, FAR6, P_ICMP6, 1, "\3\0\0\0\0\0\0\0", 8);
    expect_dropped(USERNET_IP_TTL_EXPIRED, "time exceeded");
    make6(GUEST6, FAR6, P_DST_OPTS, 1, "\x3a\1\1\xc\0\0\0\0\0\0\0\0\0\0\0\0\3\0\0\0\0\0\0\0", 24, P_ICMP6, 16);
    input(g_f, g_len);
    expect_dropped(USERNET_IP_TTL_EXPIRED, "time exceeded, behind an extension header");
    make6(GUEST6, FAR6, P_DST_OPTS, 1, "\x3a\0\1\4\0\0\0\0\x80\0\0\0\0\0\0\0", 16, P_ICMP6, 8);
    input(g_f, g_len);
    expect_error6(USERNET_IP_TTL_EXPIRED, GATEWAY6, 3, 0, 0, "a ping behind one");
}

/* ------------------------------------------------------------------ */
/* DNS                                                                 */
/* ------------------------------------------------------------------ */

static void ask_dns6(void)
{
    static const uint8_t query[] = { 0x9c, 0x40, 0, 53, 0, 13, 0, 0, 'q', 'u', 'e', 'r', 'y' };

    send6(GUEST6, DNS6, P_UDP, 64, query, sizeof(query));
}

static void answer_dns(void)
{
    begin();
    usernet_flow_input(g_un, g_sent.sock->flow, &(struct usernet_dgram){
        .addr = g_resolver, .port = 53, .data = "reply", .len = 5 });
}

static void case_dns(void)
{
    static const uint8_t query4[] = {
        0x9c, 0x40, 0x00, 0x35, 0x00, 0x0d, 0x00, 0x00, 'q', 'u', 'e', 'r', 'y',
    };

    T_CASE("DNS: a question over IPv6 for a name server that has IPv4");
    fresh6();
    ask_dns6();
    expect_sent(g_resolver, 53, "query", 5, "question");
    CHECK(!g_sent.d.dont_fragment, "the MTU of the guest says nothing about the other path");
    answer_dns();
    expect_drop(-1, "answer");
    CHECK_U64(g_nr_out, 1, "answer");
    check_addr(out6(0, "answer").src, ADDR(DNS6), "answer");
    CHECK(!memcmp(out6(0, "answer").data + 8, "reply", 5), "content");
    ask_dns6();
    host_reports(V4(198, 51, 100, 1), 3, 1, 0, g_resolver, 53, "query", 5);
    CHECK_U64(g_nr_out, 1, "error");
    CHECK(!memcmp(out6(0, "error").data, "\1\4\0", 2), "port unreachable");
    check_addr(out6(0, "error").src, ADDR(GATEWAY6), "error");

    T_CASE("DNS: the host changes to a name server that has IPv6");
    g_resolver = ADDR("2001:db8::53");
    ask_dns6();
    expect_sent(g_resolver, 53, "query", 5, "question");
    CHECK(g_nr_socks == 2 && g_sent.sock->ipv6, "a socket of its own");
    answer_dns();
    check_addr(out6(0, "answer").src, ADDR(DNS6), "answer");

    T_CASE("DNS: a question over IPv4 for a name server that has IPv6");
    INPUT(arp_request);
    BASE(arp_request);
    memcpy(g_f, un_gateway_mac, 6);
    put16(ETH_TYPE, 0x0800);
    memcpy(g_f + IP_HDR, "\x45\0\0\x21\0\0\0\0\x40\x11\0\0\x0a\0\2\x0f\x0a\0\2\3", 20);
    memcpy(g_f + UDP_HDR, query4, sizeof(query4));
    fix_ip();
    fix_udp();
    input(g_f, 60);
    expect_sent(g_resolver, 53, "query", 5, "question");
    answer_dns();
    expect_drop(-1, "answer");
    CHECK_U64(g_nr_out, 1, "answer");
    CHECK(!memcmp(g_out[0].data + IP_SRC, "\x0a\0\2\3", 4), "from 10.0.2.3");
}

/* ------------------------------------------------------------------ */

static void case_report(void)
{
    char text[512] = "";
    FILE *f = fmemopen(text, sizeof(text), "w");

    T_CASE("the report puts IPv6 addresses into brackets");
    fresh6();
    INPUT(question6);
    ask_dns6();
    usernet_report(g_un, f);
    fclose(f);
    CHECK(!strcmp(text, "udp [" GUEST6 "]:40000 -> * idle 0 s\n"
                  "udp [" GUEST6 "]:40000 -> [" DNS6 "]:53 idle 0 s\n"), "%s", text);

    T_CASE("which addresses are those of a host in this network");
    CHECK(usernet_is_guest(ADDR(GUEST6)) && usernet_is_guest(ADDR(GUEST_LL)), "guests");
    CHECK(!usernet_is_guest(ADDR(GATEWAY6)) && !usernet_is_guest(ADDR(FAR6)) &&
          !usernet_is_guest(ADDR("ff02::1")) && !usernet_is_guest(ADDR("::")), "others");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_ping();
    case_header();
    case_addresses();
    case_hops();
    case_extensions();
    case_options();
    case_fragments();
    case_overlap();
    case_bad_fragments();
    case_udp();
    case_no_ipv6();
    case_errors();
    case_dns();
    case_report();
    usernet_destroy(g_un);
    CHECK_U64(g_nr_socks, 0, "sockets left");
    return T_SUMMARY();
}
