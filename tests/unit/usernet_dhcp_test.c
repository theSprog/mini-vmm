/* tests/unit/usernet_dhcp_test.c — 用户态协议栈的 DHCP 服务器
 *
 * 判据来源：
 *   - 消息的格式和选项：RFC 2131 第 2 节、RFC 2132。
 *   - 回答送到哪里、各字段和选项该不该出现：RFC 2131 4.1 和表 3。
 *   - 给哪个地址、什么时候 ACK、NAK 或不出声：RFC 2131 4.3.1 到 4.3.5。
 *   - discover 和 offer 两帧按这些格式拼成，由 tshark（打开 IP 和 UDP 的校验和检查）确认过。
 *
 * 其余的请求由这里的 msg、opt 和 send_msg 拼出来，回答由 take_reply 用自己的代码解析。每个回答都检
 * 查校验和、固定的字段，以及选项不多不少，所以各用例只需要说回答的类型、地址和租期。
 */
#include "usernet_harness.h"

static const uint8_t discover[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x01, 0x48, 0x00, 0x00, 0x00, 0x00, 0x40, 0x11,
    0x79, 0xa6, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x44,
    0x00, 0x43, 0x01, 0x34, 0x8b, 0x1f, 0x01, 0x01, 0x06, 0x00, 0x39, 0x03,
    0xf3, 0x26, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56,
    [278] =
    0x63, 0x82, 0x53, 0x63, 0x35, 0x01, 0x01, 0x3d, 0x07, 0x01, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56, 0x37, 0x04, 0x01, 0x03, 0x06, 0x0f, 0xff,
    [341] = 0x00,
};
static const uint8_t offer[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x01, 0x48, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
    0x21, 0x95, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x43,
    0x00, 0x44, 0x01, 0x34, 0x91, 0x2a, 0x02, 0x01, 0x06, 0x00, 0x39, 0x03,
    0xf3, 0x26, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00,
    0x02, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56,
    [278] =
    0x63, 0x82, 0x53, 0x63, 0x35, 0x01, 0x02, 0x36, 0x04, 0x0a, 0x00, 0x02,
    0x02, 0x33, 0x04, 0x00, 0x01, 0x51, 0x80, 0x01, 0x04, 0xff, 0xff, 0xff,
    0x00, 0x03, 0x04, 0x0a, 0x00, 0x02, 0x02, 0x06, 0x04, 0x0a, 0x00, 0x02,
    0x03, 0xff,
    [341] = 0x00,
};

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

/* 各字段在帧里的位置 */
enum {
    D_OP = 42, D_HTYPE = 43, D_HLEN = 44, D_XID = 46, D_FLAGS = 52, D_CIADDR = 54, D_YIADDR = 58,
    D_SIADDR = 62, D_GIADDR = 66, D_CHADDR = 70, D_SNAME = 86, D_FILE = 150, D_COOKIE = 278,
    D_OPTIONS = 282, D_END = 342,
};

#define FIRST  15                   /* 池里的第一个地址是 10.0.2.15 */
#define DAY    86400
#define START  1000000              /* fresh 设的时间 */

/* ------------------------------------------------------------------ */
/* 请求                                                                */
/* ------------------------------------------------------------------ */

/* MAC 以 host 结尾的客户端的一条消息，除了类型没有别的选项。它还没有地址，所以是广播 */
static void msg(uint8_t type, uint8_t host)
{
    BASE(discover);
    memset(g_f + D_OPTIONS, 0, D_END - D_OPTIONS);
    g_f[ETH_SRC + 5] = g_f[D_CHADDR + 5] = host;
    g_f[D_OPTIONS] = 53;
    g_f[D_OPTIONS + 1] = 1;
    g_f[D_OPTIONS + 2] = type;
    g_len = D_OPTIONS + 3;
}

static void opt(uint8_t code, const void *data, uint8_t len)
{
    g_f[g_len++] = code;
    g_f[g_len++] = len;
    memcpy(g_f + g_len, data, len);
    g_len += len;
}

static void opt_ip(uint8_t code, uint8_t host)
{
    opt(code, (uint8_t[]){ 10, 0, 2, host }, 4);
}

static void opt_lease(uint32_t s)
{
    uint8_t be[4] = { (uint8_t)(s >> 24), (uint8_t)(s >> 16), (uint8_t)(s >> 8), (uint8_t)s };

    opt(51, be, 4);
}

/* 客户端已经有地址 10.0.2.<host>，直接和服务器说话 */
static void from(uint8_t host)
{
    uint8_t ip[4] = { 10, 0, 2, host };

    memcpy(g_f + ETH_DST, "\x52\x55\x0a\0\2\2", 6);
    memcpy(g_f + IP_SRC, ip, 4);
    memcpy(g_f + IP_DST, "\x0a\0\2\2", 4);
    memcpy(g_f + D_CIADDR, ip, 4);
}

/* 填好长度和校验和，不加 END */
static void send_unfinished(void)
{
    put16(IP_LEN, (uint16_t)(g_len - IP_HDR));
    put16(UDP_LEN, (uint16_t)(g_len - UDP_HDR));
    fix_ip();
    fix_udp();
    input(g_f, g_len);
}

static void send_msg(void)
{
    g_f[g_len++] = 255;
    send_unfinished();
}

/* ------------------------------------------------------------------ */
/* 回答                                                                */
/* ------------------------------------------------------------------ */

static const uint8_t *g_opt[256];   /* 上一个回答里每个选项的内容，没有时是 NULL */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* 解析上一帧输出，检查每种回答都一样的部分。没有回答时返回 NULL */
static const uint8_t *take_reply(const char *what)
{
    const uint8_t *f = g_out[0].data, *p = f + D_OPTIONS;
    unsigned type;

    memset(g_opt, 0, sizeof(g_opt));
    expect_drop(-1, what);
    CHECK_U64(g_nr_out, 1, "%s: frames sent", what);
    if (g_nr_out != 1)
        return NULL;
    CHECK_U64(g_out[0].len, D_END, "%s: length", what);
    CHECK_U64(ref_udp_checksum(f), 0, "%s: UDP checksum", what);
    CHECK(!memcmp(f + UDP_HDR, "\0\x43\0\x44", 4), "%s: ports", what);
    CHECK(!memcmp(f + IP_SRC, "\x0a\0\2\2", 4), "%s: from the gateway", what);
    CHECK(!memcmp(f + D_OP, "\2\1\6\0", 4), "%s: op, htype, hlen, hops", what);
    CHECK(!memcmp(f + D_XID, g_f + D_XID, 4), "%s: xid", what);
    CHECK(!memcmp(f + D_FLAGS, g_f + D_FLAGS, 2), "%s: flags", what);
    CHECK_U64(rd32(f + D_SIADDR), 0, "%s: siaddr", what);
    CHECK(!memcmp(f + D_CHADDR, g_f + D_CHADDR, 16), "%s: chaddr", what);
    CHECK(!memcmp(f + D_COOKIE, "\x63\x82\x53\x63", 4), "%s: cookie", what);
    for (; p < f + D_END && *p != 255; p += 2 + p[1]) {
        CHECK(!g_opt[*p], "%s: option %u twice", what, *p);
        g_opt[*p] = p + 2;
    }
    CHECK(p < f + D_END, "%s: no end option", what);
    type = g_opt[53] ? g_opt[53][0] : 0;
    CHECK(g_opt[54] && rd32(g_opt[54]) == UN_GATEWAY, "%s: server identifier", what);
    CHECK(!g_opt[50] && !g_opt[55] && !g_opt[61], "%s: options only a client sends", what);
    if (type != NAK) {
        CHECK(g_opt[1] && rd32(g_opt[1]) == 0xffffff00, "%s: subnet mask", what);
        CHECK(g_opt[3] && rd32(g_opt[3]) == UN_GATEWAY, "%s: router", what);
        CHECK(g_opt[6] && rd32(g_opt[6]) == UN_DNS, "%s: DNS server", what);
    }
    return f;
}

/* 回答是 type，给出 10.0.2.<host>，直接送给客户端的网卡 */
static void expect_lease(unsigned type, uint8_t host, uint32_t lease_s, const char *what)
{
    const uint8_t *f = take_reply(what);

    if (!f)
        return;
    CHECK_U64(g_opt[53] ? g_opt[53][0] : 0, type, "%s: type", what);
    CHECK_U64(rd32(f + D_YIADDR), UN_NET + host, "%s: yiaddr", what);
    CHECK_U64(rd32(f + D_CIADDR), type == ACK ? rd32(g_f + D_CIADDR) : 0, "%s: ciaddr", what);
    CHECK_U64(g_opt[51] ? rd32(g_opt[51]) : 0, lease_s, "%s: lease time", what);
    CHECK_U64(rd32(f + IP_DST), UN_NET + host, "%s: IP destination", what);
    CHECK(!memcmp(f + ETH_DST, g_f + D_CHADDR, 6), "%s: MAC destination", what);
    CHECK_U64(delta(USERNET_DHCP_ACK), type == ACK, "%s: dhcp.ack", what);
}

/* 回答是 NAK。客户端可能连地址都没有，也可能以为自己在别的网络里，所以总是广播 */
static void expect_nak(const char *what)
{
    const uint8_t *f = take_reply(what);
    int c;

    if (!f)
        return;
    CHECK_U64(g_opt[53] ? g_opt[53][0] : 0, NAK, "%s: type", what);
    CHECK(!rd32(f + D_YIADDR) && !rd32(f + D_CIADDR), "%s: no addresses", what);
    CHECK_U64(rd32(f + IP_DST), 0xffffffff, "%s: IP destination", what);
    CHECK(!memcmp(f + ETH_DST, "\xff\xff\xff\xff\xff\xff", 6), "%s: MAC destination", what);
    for (c = 0; c < 256; c++)
        CHECK(!g_opt[c] || c == 53 || c == 54 || c == 56, "%s: option %d", what, c);
    CHECK_U64(delta(USERNET_DHCP_NAK), 1, "%s: dhcp.nak", what);
}

static void expect_silence(const char *what)
{
    expect_drop(-1, what);
    CHECK_U64(g_nr_out, 0, "%s: frames sent", what);
    CHECK_U64(delta(USERNET_DHCP_RX), 1, "%s: dhcp.rx", what);
}

/* ------------------------------------------------------------------ */
/* 几段常用的对话。client 是 MAC 的最后一个字节                        */
/* ------------------------------------------------------------------ */

static void discover_expect(uint8_t client, uint8_t host, const char *what)
{
    msg(DISCOVER, client);
    send_msg();
    expect_lease(OFFER, host, DAY, what);
}

static void request(uint8_t client, uint8_t host)
{
    msg(REQUEST, client);
    opt_ip(54, 2);
    opt_ip(50, host);
    send_msg();
}

/* 走完四步，得到 10.0.2.<host>，租期是 lease_s */
static void get_lease(uint8_t client, uint8_t host, uint32_t lease_s)
{
    msg(DISCOVER, client);
    opt_lease(lease_s);
    send_msg();
    expect_lease(OFFER, host, lease_s, "offer");
    msg(REQUEST, client);
    opt_ip(54, 2);
    opt_ip(50, host);
    opt_lease(lease_s);
    send_msg();
    expect_lease(ACK, host, lease_s, "ack");
}

static void renew(uint8_t client, uint8_t host, uint32_t lease_s)
{
    msg(REQUEST, client);
    from(host);
    opt_lease(lease_s);
    send_msg();
}

static void at(uint64_t seconds)
{
    usernet_set_time(g_un, START + seconds * 1000);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_four_steps(void)
{
    T_CASE("DHCP: discover, offer, request, ack");
    fresh();
    INPUT(discover);
    EXPECT_ONE(offer, "offer");
    msg(REQUEST, 0x56);
    opt_ip(54, 2);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(ACK, FIRST, DAY, "ack");

    T_CASE("DHCP: each client gets its own address, and the same one every time");
    discover_expect(2, FIRST + 1, "the second client");
    discover_expect(3, FIRST + 2, "the third client");
    discover_expect(0x56, FIRST, "the first client again");
    discover_expect(2, FIRST + 1, "the second client again");
}

/* 四种 REQUEST：RFC 2131 4.3.2 */
static void case_request(void)
{
    T_CASE("DHCP: after an offer, a request for anything else is refused");
    fresh();
    get_lease(1, FIRST, DAY);
    discover_expect(2, FIRST + 1, "offer for 2");
    request(2, FIRST);
    expect_nak("somebody else's address");
    request(2, FIRST + 2);
    expect_nak("a free address that was not offered");
    request(2, 99);
    expect_nak("an address outside of the pool");
    request(9, FIRST + 5);
    expect_nak("without an offer");
    request(2, FIRST + 1);
    expect_lease(ACK, FIRST + 1, DAY, "the offered one");

    T_CASE("DHCP: a rebooted client may keep its address, or is told that it is not its own");
    msg(REQUEST, 1);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(ACK, FIRST, DAY, "its own");
    msg(REQUEST, 1);
    opt_ip(50, FIRST + 1);
    send_msg();
    expect_nak("somebody else's");
    msg(REQUEST, 1);
    opt(50, "\xc0\xa8\1\5", 4);
    send_msg();
    expect_nak("from another network");

    T_CASE("DHCP: silence towards an unknown client, unless it is in the wrong network");
    msg(REQUEST, 9);
    opt_ip(50, FIRST + 5);
    send_msg();
    expect_dropped(USERNET_DHCP_UNKNOWN_CLIENT, "this network");
    msg(REQUEST, 9);
    opt(50, "\xc0\xa8\1\5", 4);
    send_msg();
    expect_nak("another network");
    msg(REQUEST, 1);
    send_msg();
    expect_dropped(USERNET_DHCP_BAD_MESSAGE, "no address at all");
}

static void case_renew(void)
{
    T_CASE("DHCP: a renewed lease starts anew, a lease ends on time");
    fresh();
    get_lease(1, FIRST, 100);
    at(50);
    renew(1, FIRST, 100);
    expect_lease(ACK, FIRST, 100, "renewed");
    usernet_set_time(g_un, START + 149999);
    msg(DISCOVER, 2);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST + 1, DAY, "one millisecond before the end");
    at(150);
    msg(DISCOVER, 3);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "at the end");
    renew(1, FIRST, 100);
    expect_dropped(USERNET_DHCP_UNKNOWN_CLIENT, "the old client comes too late");

    T_CASE("DHCP: an expired lease can be renewed as long as nobody else has the address");
    fresh();
    get_lease(1, FIRST, 100);
    at(5000);
    renew(1, FIRST, 100);
    expect_lease(ACK, FIRST, 100, "late");
    renew(1, FIRST + 1, 100);
    expect_nak("wrong address");

    T_CASE("DHCP: asking again does not shorten a lease");
    fresh();
    get_lease(1, FIRST, 1000);
    discover_expect(1, FIRST, "asks again");
    at(999);
    msg(DISCOVER, 2);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST + 1, DAY, "still held");
}

static void case_lease_time(void)
{
    static const struct { uint32_t wants, gets; } t[] = {
        { 0, DAY }, { 1, 10 }, { 9, 10 }, { 10, 10 }, { 3600, 3600 }, { DAY, DAY },
        { DAY + 1, DAY }, { 0xffffffff, DAY },
    };
    size_t i;

    T_CASE("DHCP: the client may ask for a shorter lease, within limits");
    fresh();
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        msg(DISCOVER, 1);
        opt_lease(t[i].wants);
        send_msg();
        expect_lease(OFFER, FIRST, t[i].gets, "lease time");
    }
}

static void case_choice(void)
{
    static const uint8_t not_in_pool[] = { 0, 2, 3, FIRST - 1, FIRST + DHCP_POOL_SIZE, 255 };
    size_t i;

    T_CASE("DHCP: a wanted address is given if it is in the pool and free");
    fresh();
    msg(DISCOVER, 1);
    opt_ip(50, FIRST + 7);
    send_msg();
    expect_lease(OFFER, FIRST + 7, DAY, "free");
    msg(DISCOVER, 2);
    opt_ip(50, FIRST + 7);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "offered to somebody else");
    msg(DISCOVER, 2);
    opt_ip(50, FIRST + 3);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "the current address goes first");
    msg(DISCOVER, 3);
    opt_ip(50, FIRST + DHCP_POOL_SIZE - 1);
    send_msg();
    expect_lease(OFFER, FIRST + DHCP_POOL_SIZE - 1, DAY, "the last one of the pool");
    for (i = 0; i < sizeof(not_in_pool); i++) {
        fresh();
        msg(DISCOVER, 1);
        opt_ip(50, not_in_pool[i]);
        send_msg();
        expect_lease(OFFER, FIRST, DAY, "outside of the pool");
    }
}

static void case_pool_empty(void)
{
    uint8_t i;

    T_CASE("DHCP: when all addresses are taken nobody else gets one, until an offer is given up");
    fresh();
    for (i = 0; i < DHCP_POOL_SIZE; i++) {
        usernet_set_time(g_un, START + i);
        discover_expect(i, FIRST + i, "a free one");
    }
    msg(DISCOVER, 100);
    send_msg();
    expect_dropped(USERNET_DHCP_NO_ADDRESS, "none left");
    /* 第一个 OFFER 的保留时间到了，但是第一个客户端刚才又问了一次 */
    usernet_set_time(g_un, START + 59999);
    discover_expect(0, FIRST, "the first one asks again");
    msg(DISCOVER, 100);
    send_msg();
    expect_dropped(USERNET_DHCP_NO_ADDRESS, "one millisecond early");
    usernet_set_time(g_un, START + 60010);
    discover_expect(100, FIRST + 1, "the offer given up longest ago");
}

static void case_release(void)
{
    T_CASE("DHCP: a released address is free, but kept for its last user while others are unused");
    fresh();
    get_lease(1, FIRST, DAY);
    msg(RELEASE, 1);
    from(FIRST);
    opt_ip(54, 2);
    send_msg();
    expect_silence("release");
    discover_expect(2, FIRST + 1, "a new client");
    discover_expect(1, FIRST, "the old client");
    msg(RELEASE, 1);
    from(FIRST);
    opt_ip(54, 2);
    send_msg();
    msg(DISCOVER, 3);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "somebody who wants it");
    discover_expect(1, FIRST + 2, "the old client comes too late");

    T_CASE("DHCP: only the user of an address can release it");
    fresh();
    get_lease(1, FIRST, DAY);
    get_lease(2, FIRST + 1, DAY);
    msg(RELEASE, 2);
    from(FIRST);
    send_msg();
    expect_silence("release of another address");
    msg(DISCOVER, 3);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST + 2, DAY, "the first is still held");
    msg(DISCOVER, 4);
    opt_ip(50, FIRST + 1);
    send_msg();
    expect_lease(OFFER, FIRST + 3, DAY, "the second too");
}

static void case_decline(void)
{
    T_CASE("DHCP: an address in use by somebody else is not given out for ten minutes");
    fresh();
    get_lease(1, FIRST, DAY);
    msg(DECLINE, 1);
    opt_ip(54, 2);
    opt_ip(50, FIRST + 1);
    send_msg();
    expect_silence("decline of another address");
    discover_expect(1, FIRST, "nothing happened");
    msg(DECLINE, 1);
    opt_ip(54, 2);
    opt_ip(50, FIRST);
    send_msg();
    expect_silence("decline");
    discover_expect(1, FIRST + 1, "the client gets another one");
    at(599);
    msg(DISCOVER, 2);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST + 2, DAY, "still avoided");
    at(600);
    msg(DISCOVER, 3);
    opt_ip(50, FIRST);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "ten minutes later");
}

static void case_inform(void)
{
    const uint8_t *f;

    T_CASE("DHCP: a client with an address of its own gets the rest of the configuration");
    fresh();
    msg(INFORM, 1);
    from(99);
    send_msg();
    f = take_reply("inform");
    if (f) {
        CHECK_U64(g_opt[53] ? g_opt[53][0] : 0, ACK, "type");
        CHECK(!g_opt[51], "no lease time");
        CHECK_U64(rd32(f + D_YIADDR), 0, "yiaddr");
        CHECK_U64(rd32(f + D_CIADDR), UN_NET + 99, "ciaddr");
        CHECK_U64(rd32(f + IP_DST), UN_NET + 99, "IP destination");
    }
    CHECK_U64(delta(USERNET_DHCP_ACK), 0, "nothing was leased");
    msg(INFORM, 1);
    send_msg();
    expect_dropped(USERNET_DHCP_BAD_MESSAGE, "inform without an address");
}

static void case_client_id(void)
{
    static const uint8_t as_mac[7] = { 1, 0x52, 0x54, 0, 0x12, 0x34, 1 };
    uint8_t longest[255];

    T_CASE("DHCP: the client identifier decides who the client is, the MAC address stands in");
    fresh();
    discover_expect(1, FIRST, "no identifier");
    msg(DISCOVER, 1);
    opt(61, as_mac, 7);
    send_msg();
    expect_lease(OFFER, FIRST, DAY, "the MAC address as the identifier");
    msg(DISCOVER, 1);
    opt(61, "\xff\1\2\3", 4);
    send_msg();
    expect_lease(OFFER, FIRST + 1, DAY, "same MAC address, other identifier");
    msg(DISCOVER, 2);
    opt(61, "\xff\1\2\3", 4);
    send_msg();
    expect_lease(OFFER, FIRST + 1, DAY, "other MAC address, same identifier");
    msg(DISCOVER, 2);
    opt(61, "\xff\1\2", 3);
    send_msg();
    expect_lease(OFFER, FIRST + 2, DAY, "a prefix of it is another one");
    memset(longest, 0xaa, sizeof(longest));
    msg(DISCOVER, 2);
    opt(61, longest, 255);
    send_msg();
    expect_lease(OFFER, FIRST + 3, DAY, "255 bytes");
    longest[254] ^= 1;
    msg(DISCOVER, 2);
    opt(61, longest, 255);
    send_msg();
    expect_lease(OFFER, FIRST + 4, DAY, "the last byte differs");
}

static void case_broadcast_flag(void)
{
    const uint8_t *f;

    T_CASE("DHCP: a client that cannot take unicast yet gets broadcasts");
    fresh();
    msg(DISCOVER, 1);
    g_f[D_FLAGS] = 0x80;
    send_msg();
    f = take_reply("offer");
    if (f) {
        CHECK_U64(rd32(f + D_YIADDR), UN_NET + FIRST, "yiaddr");
        CHECK_U64(rd32(f + IP_DST), 0xffffffff, "IP destination");
        CHECK(!memcmp(f + ETH_DST, "\xff\xff\xff\xff\xff\xff", 6), "MAC destination");
    }
    msg(REQUEST, 1);
    from(FIRST);
    g_f[D_FLAGS] = 0x80;
    send_msg();
    expect_lease(ACK, FIRST, DAY, "a client with an address gets unicast");
}

static void case_overload(void)
{
    T_CASE("DHCP: options may continue in the file and sname fields");
    fresh();
    msg(DISCOVER, 1);
    memcpy(g_f + D_FILE, "\x32\4\x0a\0\2\x14\xff", 7);     /* 想要 10.0.2.20 */
    memcpy(g_f + D_SNAME, "\x33\4\0\0\1\0\xff", 7);         /* 租期 256 秒 */
    opt(52, "\1", 1);
    send_msg();
    expect_lease(OFFER, 20, DAY, "file");
    msg(DISCOVER, 2);
    memcpy(g_f + D_FILE, "\x32\4\x0a\0\2\x15\xff", 7);
    memcpy(g_f + D_SNAME, "\x33\4\0\0\1\0\xff", 7);
    opt(52, "\2", 1);
    send_msg();
    expect_lease(OFFER, FIRST, 256, "sname");
    msg(DISCOVER, 3);
    memcpy(g_f + D_FILE, "\x32\4\x0a\0\2\x15\xff", 7);
    memcpy(g_f + D_SNAME, "\x33\4\0\0\1\0\xff", 7);
    opt(52, "\3", 1);
    send_msg();
    expect_lease(OFFER, 21, 256, "both");
    msg(DISCOVER, 4);
    memcpy(g_f + D_FILE, "\x32\4\x0a\0\2\x16\xff", 7);
    send_msg();
    expect_lease(OFFER, FIRST + 1, DAY, "a file name is no option without the option");
}

static void case_malformed(void)
{
    static const struct { int off; uint8_t v; int want; const char *what; } bad[] = {
        { D_OP, 2, USERNET_DHCP_BAD_MESSAGE, "a reply" },
        { D_HTYPE, 6, USERNET_DHCP_BAD_MESSAGE, "hardware type" },
        { D_HLEN, 16, USERNET_DHCP_BAD_MESSAGE, "hardware address length" },
        { D_CHADDR, 0x53, USERNET_DHCP_BAD_MESSAGE, "group MAC address" },
        { D_COOKIE + 3, 0, USERNET_DHCP_BAD_MESSAGE, "cookie" },
        { D_GIADDR, 10, USERNET_DHCP_RELAYED, "relayed" },
        { D_OPTIONS + 1, 0, USERNET_DHCP_BAD_MESSAGE, "type without a value" },
        { D_OPTIONS + 1, 255, USERNET_DHCP_BAD_MESSAGE, "option longer than the message" },
        { D_OPTIONS, 60, USERNET_DHCP_BAD_MESSAGE, "no type" },
        { D_OPTIONS + 2, 0, USERNET_DHCP_BAD_MESSAGE, "type 0" },
        { D_OPTIONS + 2, OFFER, USERNET_DHCP_BAD_MESSAGE, "an offer" },
        { D_OPTIONS + 2, ACK, USERNET_DHCP_BAD_MESSAGE, "an ack" },
        { D_OPTIONS + 2, NAK, USERNET_DHCP_BAD_MESSAGE, "a nak" },
        { D_OPTIONS + 2, 9, USERNET_DHCP_BAD_MESSAGE, "type 9" },
    };
    static const uint8_t fixed_len[] = { 50, 51, 52, 53, 54, 61 };
    size_t i;

    T_CASE("DHCP: malformed messages are dropped");
    fresh();
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        msg(DISCOVER, 1);
        g_f[bad[i].off] = bad[i].v;
        send_msg();
        expect_dropped(bad[i].want, bad[i].what);
    }
    for (i = 0; i < sizeof(fixed_len); i++) {
        msg(DISCOVER, 1);
        opt(fixed_len[i], "\1", fixed_len[i] == 52 || fixed_len[i] == 53 ? 0 : 1);
        send_msg();
        expect_dropped(USERNET_DHCP_BAD_MESSAGE, "wrong option length");
    }

    T_CASE("DHCP: a message may end anywhere, but not within an option");
    msg(DISCOVER, 1);
    g_len = D_OPTIONS - 1;
    send_unfinished();
    expect_dropped(USERNET_DHCP_BAD_MESSAGE, "within the cookie");
    msg(DISCOVER, 1);
    g_f[g_len++] = 50;
    send_unfinished();
    expect_dropped(USERNET_DHCP_BAD_MESSAGE, "after an option code");
    msg(DISCOVER, 1);
    opt_ip(50, 20);
    g_len--;
    send_unfinished();
    expect_dropped(USERNET_DHCP_BAD_MESSAGE, "within a value");
    msg(DISCOVER, 1);
    g_f[g_len++] = 0;
    send_unfinished();
    expect_lease(OFFER, FIRST, DAY, "after padding, without an end option");

    T_CASE("DHCP: a request meant for another server is none of our business");
    msg(REQUEST, 1);
    opt_ip(54, 77);
    opt_ip(50, FIRST);
    send_msg();
    expect_dropped(USERNET_DHCP_OTHER_SERVER, "10.0.2.77");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜死循环，正常是毫秒级 */
    T_HANG_GUARD(30);
    case_four_steps();
    case_request();
    case_renew();
    case_lease_time();
    case_choice();
    case_pool_empty();
    case_release();
    case_decline();
    case_inform();
    case_client_id();
    case_broadcast_flag();
    case_overload();
    case_malformed();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
