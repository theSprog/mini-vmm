/* tests/unit/usernet_flow_test.c — 用户态协议栈的流：guest 的 UDP 和 ping 经 host 的 socket 出去
 *
 * 判据来源：
 *   - 映射、过滤、时限、差错不影响映射：RFC 4787（UDP）、RFC 5508（ping）的编号要求。
 *   - 转发减 TTL，减到 0 时由网关报告；差错消息里带着出错的包：RFC 792、RFC 1122 3.2.2。
 *   - 需要分片的消息里 MTU 的位置：RFC 1191 第 4 节。
 *   - 参考帧按这些格式拼成，由 tshark（打开 IP 和 UDP 的校验和检查）确认过。
 */
#include <errno.h>

#include "usernet_harness.h"

/* guest 发往外面的 192.0.2.7，和它的回答；路上的 198.51.100.1 报告的差错 */
static const uint8_t udp_out[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x24, 0xbe, 0xef, 0x40, 0x00, 0x05, 0x11,
    0xe8, 0xc3, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07, 0x9c, 0x40,
    0x27, 0x0f, 0x00, 0x10, 0xb3, 0xa7, 0x71, 0x75, 0x65, 0x73, 0x74, 0x69,
    0x6f, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t udp_in[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x22, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
    0x6c, 0xb5, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x27, 0x0f,
    0x9c, 0x40, 0x00, 0x0e, 0x34, 0x14, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t ttl_expired[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x40, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x04, 0x7a, 0xc6, 0x33, 0x64, 0x01, 0x0a, 0x00, 0x02, 0x0f, 0x0b, 0x00,
    0xc3, 0x37, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x24, 0x00, 0x00,
    0x40, 0x00, 0x40, 0x11, 0x6c, 0xb3, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00,
    0x02, 0x07, 0x9c, 0x40, 0x27, 0x0f, 0x00, 0x10, 0xb3, 0xa7, 0x71, 0x75,
    0x65, 0x73, 0x74, 0x69, 0x6f, 0x6e,
};
static const uint8_t too_big[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x38, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x04, 0x82, 0xc6, 0x33, 0x64, 0x01, 0x0a, 0x00, 0x02, 0x0f, 0x03, 0x04,
    0xc5, 0xb3, 0x00, 0x00, 0x05, 0x78, 0x45, 0x00, 0x00, 0x1c, 0x00, 0x00,
    0x40, 0x00, 0x40, 0x11, 0x6c, 0xbb, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00,
    0x02, 0x07, 0x9c, 0x40, 0x27, 0x0f, 0x00, 0x08, 0x6e, 0x78,
};
static const uint8_t ping_out[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x25, 0xbe, 0xef, 0x40, 0x00, 0x05, 0x01,
    0xe8, 0xd2, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07, 0x08, 0x00,
    0x24, 0x1b, 0x12, 0x34, 0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64,
    0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t ping_in[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x25, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x6c, 0xc2, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00,
    0x2c, 0x1b, 0x12, 0x34, 0x00, 0x07, 0x70, 0x69, 0x6e, 0x67, 0x20, 0x64,
    0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t ping_expired[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x41, 0x00, 0x00, 0x40, 0x00, 0x40, 0x01,
    0x04, 0x79, 0xc6, 0x33, 0x64, 0x01, 0x0a, 0x00, 0x02, 0x0f, 0x0b, 0x00,
    0xf4, 0xff, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x25, 0x00, 0x00,
    0x40, 0x00, 0x40, 0x01, 0x6c, 0xc2, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00,
    0x02, 0x07, 0x08, 0x00, 0x24, 0x1b, 0x12, 0x34, 0x00, 0x07, 0x70, 0x69,
    0x6e, 0x67, 0x20, 0x64, 0x61, 0x74, 0x61,
};

#define GUEST      IPV4(10, 0, 2, 15)
#define OUTSIDE    IPV4(192, 0, 2, 7)
#define ROUTER     IPV4(198, 51, 100, 1)
#define RESOLVER   IPV4(203, 0, 113, 53)

/* flow 的 socket 收到了一个数据报 */
static void host_sends(struct usernet_socket *s, uint32_t addr, uint16_t port, const void *data,
                       size_t len)
{
    struct usernet_dgram d = { .addr = addr_v4(addr), .port = port, .data = data, .len = len };
    void *mem = malloc(len ? len : 1);

    if (!mem)
        exit(2);
    memcpy(mem, data, len);
    d.data = mem;
    begin();
    usernet_flow_input(g_un, s->flow, &d);
    free(mem);
}

/* 之前发往 addr 的 data 引来了 reporter 的一条差错 */
static void host_reports(struct usernet_socket *s, uint32_t reporter, uint8_t type, uint8_t code,
                         uint32_t addr, uint16_t port, const void *data, size_t len)
{
    struct usernet_error e = {
        .type = type, .code = code, .info = 1400, .reporter = addr_v4(reporter),
        .about = { .addr = addr_v4(addr), .port = port, .data = data, .len = len },
    };

    begin();
    usernet_flow_error(g_un, s->flow, &e);
}

/* guest 从 sport 发 "question" 到 dst 的 dport */
static void guest_sends(uint16_t sport, uint32_t dst, uint16_t dport)
{
    BASE(udp_out);
    put16(IP_DST, (uint16_t)(dst >> 16));
    put16(IP_DST + 2, (uint16_t)dst);
    put16(UDP_SPORT, sport);
    put16(UDP_DPORT, dport);
    fix_ip();
    fix_udp();
    input(g_f, g_len);
}

static uint32_t out_src(void)
{
    const uint8_t *p = g_out[0].data + IP_SRC;

    return IPV4(p[0], p[1], p[2], p[3]);
}

/* 上一次输入引出了恰好一条 ICMP 消息，之前丢了一个包（want 是 -1 表示没有） */
static void expect_icmp(int want, uint32_t from, uint8_t type, uint8_t code, const char *what)
{
    expect_drop(want, what);
    CHECK_U64(g_nr_out, 1, "%s: frames sent", what);
    CHECK_U64(out_src(), from, "%s: sender", what);
    CHECK_U64(g_out[0].data[ICMP_HDR], type, "%s: type", what);
    CHECK_U64(g_out[0].data[ICMP_HDR + 1], code, "%s: code", what);
}

static void start(void)
{
    fresh();
    INPUT(arp_request);
}

/* ------------------------------------------------------------------ */
/* 一条流                                                              */
/* ------------------------------------------------------------------ */

static void case_udp(void)
{
    struct usernet_socket *s;

    T_CASE("flow: a datagram to another host goes to a socket, one hop less to live");
    start();
    INPUT(udp_out);
    expect_sent(addr_v4(OUTSIDE), 9999, "question", 8, "first datagram");
    s = g_sent.sock;
    CHECK_U64(s->protocol, IPPROTO_UDP, "protocol");
    CHECK_U64(g_sent.d.ttl, 4, "TTL");
    CHECK(g_sent.d.dont_fragment, "DF is passed on");
    BASE(udp_out);
    put16(IP_FRAG, 0);
    fix_ip();
    input(g_f, g_len);
    CHECK(!g_sent.d.dont_fragment, "no DF is passed on");

    T_CASE("flow: the answer reaches the address and port that asked");
    host_sends(s, OUTSIDE, 9999, "answer", 6);
    EXPECT_ONE(udp_in, "answer");
    CHECK_U64(delta(USERNET_FLOW_RX), 1, "flow.rx");
    host_sends(s, OUTSIDE, 9999, "", 0);
    CHECK_U64(g_nr_out, 1, "an empty datagram is one, too");

    T_CASE("flow: one endpoint of the guest is one socket, wherever it sends to");
    guest_sends(40000, IPV4(198, 51, 100, 9), 7);
    expect_sent(addr_v4(IPV4(198, 51, 100, 9)), 7, "question", 8, "another host");
    CHECK_PTR(g_sent.sock, s, "same socket");
    CHECK_U64(g_nr_socks, 1, "sockets");
    guest_sends(40001, OUTSIDE, 9999);
    CHECK(g_sent.sock != s, "another port has its own socket");
    BASE(udp_out);
    g_f[IP_SRC + 3] = 16;
    fix_ip();
    fix_udp();
    input(g_f, g_len);
    CHECK(g_sent.sock != s, "another address has its own socket");
    CHECK_U64(g_nr_socks, 3, "sockets");

    T_CASE("flow: anybody may send to it, a sender that cannot exist for the guest may not");
    host_sends(s, IPV4(203, 0, 113, 200), 1, "hello", 5);
    CHECK_U64(g_nr_out, 1, "from a stranger");
    CHECK_U64(out_src(), IPV4(203, 0, 113, 200), "its address");
    host_sends(s, IPV4(10, 0, 2, 77), 1, "hello", 5);
    expect_dropped(USERNET_FLOW_BAD_SENDER, "an address of the guest's own network");
    host_sends(s, IPV4(224, 0, 0, 1), 1, "hello", 5);
    expect_dropped(USERNET_FLOW_BAD_SENDER, "a multicast address");
}

static void case_gateway(void)
{
    struct usernet_socket *s;

    T_CASE("flow: the gateway stands for the loopback address of the host");
    start();
    BASE(udp_out);
    memcpy(g_f + IP_DST, "\x0a\0\2\2", 4);
    g_f[IP_HOPS] = 1;                /* 不经过转发，所以够用 */
    fix_ip();
    fix_udp();
    input(g_f, g_len);
    expect_sent(addr_v4(INADDR_LOOPBACK), 9999, "question", 8, "to the gateway");
    CHECK(g_sent.d.ttl > 1, "TTL %u", g_sent.d.ttl);
    s = g_sent.sock;
    host_sends(s, INADDR_LOOPBACK, 9999, "answer", 6);
    CHECK_U64(g_nr_out, 1, "answer");
    CHECK_U64(out_src(), UN_GATEWAY, "the answer comes from the gateway");
    host_sends(s, IPV4(127, 0, 1, 1), 9999, "answer", 6);
    CHECK_U64(out_src(), UN_GATEWAY, "so does one from another loopback address");
}

static void case_ping(void)
{
    static const uint8_t unreachable[8] = { 3 };
    struct usernet_socket *s;
    uint8_t reply[17];

    T_CASE("flow: a ping to another host goes out, the reply gets the guest's id back");
    start();
    INPUT(ping_out);
    expect_sent(addr_v4(OUTSIDE), 0, ping_out + ICMP_HDR, 17, "ping");
    s = g_sent.sock;
    CHECK_U64(s->protocol, IPPROTO_ICMP, "protocol");
    CHECK_U64(g_sent.d.ttl, 4, "TTL");
    /* host 的内核给每个 ping socket 另外分配标识 */
    memcpy(reply, ping_in + ICMP_HDR, 17);
    reply[4] = 0xab;
    reply[5] = 0xcd;
    host_sends(s, OUTSIDE, 0, reply, 17);
    EXPECT_ONE(ping_in, "reply");

    T_CASE("flow: a ping has its own flow even when a UDP port has the same number");
    guest_sends(0x1234, OUTSIDE, 9);
    CHECK(g_sent.sock != s && g_sent.sock->protocol == IPPROTO_UDP, "UDP socket");

    T_CASE("flow: anything else on a ping socket is dropped");
    host_sends(s, OUTSIDE, 0, unreachable, 8);
    expect_dropped(USERNET_FLOW_BAD_DATA, "not a reply");
    host_sends(s, OUTSIDE, 0, reply, 7);
    expect_dropped(USERNET_FLOW_BAD_DATA, "7 bytes");
}

/* ------------------------------------------------------------------ */
/* DNS                                                                 */
/* ------------------------------------------------------------------ */

static void case_dns(void)
{
    struct usernet_socket *dns, *direct;

    T_CASE("DNS: a query to 10.0.2.3 goes to the resolver of the host, the answer comes back");
    start();
    guest_sends(5000, UN_DNS, 53);
    expect_sent(addr_v4(RESOLVER), 53, "question", 8, "query");
    dns = g_sent.sock;
    host_sends(dns, RESOLVER, 53, "answer", 6);
    CHECK_U64(g_nr_out, 1, "answer");
    CHECK_U64(out_src(), UN_DNS, "from the address that was asked");

    T_CASE("DNS: the same port may also ask the resolver directly");
    guest_sends(5000, RESOLVER, 53);
    expect_sent(addr_v4(RESOLVER), 53, "question", 8, "direct query");
    direct = g_sent.sock;
    CHECK(direct != dns, "kept apart from the other query");
    host_sends(direct, RESOLVER, 53, "answer", 6);
    CHECK_U64(out_src(), RESOLVER, "direct answer");

    T_CASE("DNS: only the resolver may answer");
    host_sends(dns, RESOLVER, 54, "answer", 6);
    expect_dropped(USERNET_FLOW_BAD_SENDER, "another port");
    host_sends(dns, OUTSIDE, 53, "answer", 6);
    expect_dropped(USERNET_FLOW_BAD_SENDER, "another host");

    T_CASE("DNS: a new resolver is used from the next query on");
    g_resolver = V4(127, 0, 0, 53);
    guest_sends(5000, UN_DNS, 53);
    expect_sent(g_resolver, 53, "question", 8, "query");
    CHECK_PTR(g_sent.sock, dns, "same socket");
    host_sends(dns, addr_to_v4(g_resolver), 53, "answer", 6);
    CHECK_U64(out_src(), UN_DNS, "a resolver on the host itself");
    host_sends(dns, RESOLVER, 53, "answer", 6);
    expect_dropped(USERNET_FLOW_BAD_SENDER, "the old resolver");

    T_CASE("DNS: a host without a resolver");
    g_resolver = (struct in6_addr){ 0 };
    guest_sends(5000, UN_DNS, 53);
    expect_icmp(USERNET_FLOW_NO_SOCKET, UN_DNS, 3, 3, "no resolver");
    CHECK_U64(g_sent.nr, 0, "nothing sent");
}

/* ------------------------------------------------------------------ */
/* 数量与时限                                                          */
/* ------------------------------------------------------------------ */

/* 从 START_MS 起空闲到 idle 毫秒的前一刻还在，那一刻收回 */
static void expect_idle(uint64_t idle, const char *what)
{
    CHECK_U64(usernet_deadline(g_un), START_MS + idle, "%s: deadline", what);
    usernet_set_time(g_un, START_MS + idle - 1);
    usernet_expire(g_un);
    CHECK_U64(g_nr_socks, 1, "%s: a moment before", what);
    usernet_set_time(g_un, START_MS + idle);
    usernet_expire(g_un);
    CHECK_U64(g_nr_socks, 0, "%s: closed", what);
    CHECK_U64(usernet_deadline(g_un), UINT64_MAX, "%s: nothing to wait for", what);
}

static void case_idle(void)
{
    struct usernet_socket *s;

    T_CASE("flow: closed after 5 minutes, DNS after 30 seconds, ping after 1 minute");
    start();
    CHECK_U64(usernet_deadline(g_un), UINT64_MAX, "nothing to wait for");
    INPUT(udp_out);
    expect_idle(300000, "UDP");
    start();
    guest_sends(5000, UN_DNS, 53);
    expect_idle(30000, "DNS");
    start();
    INPUT(ping_out);
    expect_idle(60000, "ping");
    start();
    INPUT(udp_out);
    guest_sends(5000, UN_DNS, 53);
    INPUT(ping_out);
    CHECK_U64(usernet_deadline(g_un), START_MS + 30000, "the earliest of three");

    T_CASE("flow: a datagram in either direction keeps it, an error does not");
    start();
    INPUT(udp_out);
    s = g_sent.sock;
    usernet_set_time(g_un, START_MS + 100);
    INPUT(udp_out);
    CHECK_U64(usernet_deadline(g_un), START_MS + 300100, "sent");
    usernet_set_time(g_un, START_MS + 200);
    host_sends(s, OUTSIDE, 9999, "answer", 6);
    CHECK_U64(usernet_deadline(g_un), START_MS + 300200, "received");
    usernet_set_time(g_un, START_MS + 300);
    host_reports(s, ROUTER, 11, 0, OUTSIDE, 9999, "question", 8);
    CHECK_U64(usernet_deadline(g_un), START_MS + 300200, "error");
    CHECK_U64(g_nr_socks, 1, "and an error does not end it");
}

static void case_limit(void)
{
    struct usernet_socket *oldest = NULL;
    unsigned i;

    T_CASE("flow: when there are too many the one unused for longest makes room");
    start();
    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        usernet_set_time(g_un, START_MS + i);
        guest_sends((uint16_t)(1000 + i), OUTSIDE, 9);
        if (i == 1)
            oldest = g_sent.sock;
    }
    CHECK_U64(g_nr_socks, FLOW_TABLE_SIZE, "sockets");
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_EVICTED), 0, "none closed so far");
    guest_sends(1000, OUTSIDE, 9);          /* 第一个又用了一次，最旧的变成第二个 */
    guest_sends(999, OUTSIDE, 9);
    expect_sent(addr_v4(OUTSIDE), 9, "question", 8, "one more");
    CHECK_PTR(g_sent.sock, oldest, "the socket of the second one was closed and reused");
    CHECK_U64(delta(USERNET_FLOW_EVICTED), 1, "flow.evicted");
    CHECK_U64(g_nr_socks, FLOW_TABLE_SIZE, "sockets");

    T_CASE("flow: when the host has no socket left the guest is told");
    start();
    g_no_socket = true;
    INPUT(udp_out);
    expect_icmp(USERNET_FLOW_NO_SOCKET, UN_GATEWAY, 3, 13, "no socket");
    g_no_socket = false;
    INPUT(udp_out);
    expect_sent(addr_v4(OUTSIDE), 9999, "question", 8, "later");
}

/* ------------------------------------------------------------------ */
/* 差错                                                                */
/* ------------------------------------------------------------------ */

static void case_ttl(void)
{
    unsigned ttl;

    T_CASE("forwarding: a packet that has no hop left is reported by the gateway");
    start();
    for (ttl = 0; ttl < 2; ttl++) {
        BASE(udp_out);
        g_f[IP_HOPS] = (uint8_t)ttl;
        fix_ip();
        input(g_f, g_len);
        expect_icmp(USERNET_IP_TTL_EXPIRED, UN_GATEWAY, 11, 0, "TTL used up");
        CHECK(!memcmp(g_out[0].data + ICMP_HDR + 8, g_f + IP_HDR, 36), "quoted packet");
        CHECK_U64(g_sent.nr, 0, "nothing sent");
    }
    CHECK_U64(g_nr_socks, 0, "no socket opened");

    T_CASE("forwarding: no error about an error");
    BASE(ping_out);
    g_f[ICMP_HDR] = 3;
    g_f[IP_HOPS] = 1;
    fix_ip();
    fix_icmp(17);
    input(g_f, g_len);
    expect_dropped(USERNET_IP_TTL_EXPIRED, "destination unreachable without a hop left");
    g_f[IP_HOPS] = 2;
    fix_ip();
    input(g_f, g_len);
    expect_dropped(USERNET_ICMP_UNKNOWN_TYPE, "destination unreachable for another host");
}

static void case_send_failed(void)
{
    static const struct { int err; int code; const char *what; } fails[] = {
        { -EMSGSIZE, 4, "too big" },
        { -ENETUNREACH, 0, "no route" },
        { -EADDRNOTAVAIL, 0, "no address to send from" },
        { -EHOSTUNREACH, 1, "unreachable" },
        { -EACCES, 13, "a broadcast address" },
        { -EPERM, 13, "firewall" },
    };
    size_t i;

    T_CASE("flow: what the kernel says to a datagram becomes the message a router would send");
    start();
    g_send_mtu = 1300;
    for (i = 0; i < sizeof(fails) / sizeof(fails[0]); i++) {
        g_send_result = fails[i].err;
        INPUT(udp_out);
        expect_icmp(USERNET_FLOW_SEND_FAILED, UN_GATEWAY, 3, (uint8_t)fails[i].code,
                    fails[i].what);
        CHECK_U64((g_out[0].data[ICMP_HDR + 6] << 8 | g_out[0].data[ICMP_HDR + 7]),
                  i ? 0 : 1300, "%s: MTU", fails[i].what);
    }
    g_send_result = -EAGAIN;
    INPUT(udp_out);
    expect_dropped(USERNET_FLOW_SEND_FAILED, "no room");
}

static void case_errors(void)
{
    static uint8_t big[1400];
    struct usernet_socket *udp, *ping;
    uint8_t echo[17];

    T_CASE("error: comes from whoever reported it and quotes what the guest had sent");
    start();
    INPUT(udp_out);
    udp = g_sent.sock;
    host_reports(udp, ROUTER, 11, 0, OUTSIDE, 9999, "question", 8);
    EXPECT_ONE(ttl_expired, "TTL used up on the way");
    host_reports(udp, ROUTER, 3, 4, OUTSIDE, 9999, NULL, 0);
    EXPECT_ONE(too_big, "too big, nothing quoted");

    T_CASE("error: about a ping");
    INPUT(ping_out);
    ping = g_sent.sock;
    memcpy(echo, ping_out + ICMP_HDR, 17);
    echo[4] = 0xab;
    echo[5] = 0xcd;
    host_reports(ping, ROUTER, 11, 0, OUTSIDE, 0, echo, 17);
    EXPECT_ONE(ping_expired, "TTL used up on the way");
    host_reports(ping, ROUTER, 11, 0, OUTSIDE, 0, echo, 7);
    expect_dropped(USERNET_FLOW_BAD_DATA, "header cut short");

    T_CASE("error: addresses are translated back");
    host_reports(udp, INADDR_LOOPBACK, 3, 3, INADDR_LOOPBACK, 9999, "question", 8);
    expect_icmp(-1, UN_GATEWAY, 3, 3, "closed port of the host");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR + 8 + 16, "\x0a\0\2\2", 4), "quoted destination");
    guest_sends(5000, UN_DNS, 53);
    host_reports(g_sent.sock, RESOLVER, 3, 3, RESOLVER, 53, "question", 8);
    expect_icmp(-1, UN_DNS, 3, 3, "resolver not running");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR + 8 + 16, "\x0a\0\2\3", 4), "quoted destination");
    host_reports(udp, GUEST, 3, 1, OUTSIDE, 9999, "question", 8);
    expect_icmp(-1, UN_GATEWAY, 3, 1, "reported by a host with the address of the guest");

    T_CASE("error: no longer than 576 bytes, checksums right");
    host_reports(udp, ROUTER, 11, 0, OUTSIDE, 9999, big, sizeof(big));
    CHECK_U64(g_out[0].len, 14 + 576, "length");
    CHECK_U64(ref_checksum(g_out[0].data + ICMP_HDR, 556), 0, "ICMP checksum");

    T_CASE("error: other messages are not passed on");
    host_reports(udp, ROUTER, 5, 1, OUTSIDE, 9999, "question", 8);
    expect_dropped(USERNET_FLOW_BAD_DATA, "redirect");
    host_reports(udp, ROUTER, 4, 0, OUTSIDE, 9999, "question", 8);
    expect_dropped(USERNET_FLOW_BAD_DATA, "source quench");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜死循环，正常是毫秒级 */
    T_HANG_GUARD(30);
    case_udp();
    case_gateway();
    case_ping();
    case_dns();
    case_idle();
    case_limit();
    case_ttl();
    case_send_failed();
    case_errors();
    usernet_destroy(g_un);
    CHECK_U64(g_nr_socks, 0, "sockets left after destroy");
    return T_SUMMARY();
}
