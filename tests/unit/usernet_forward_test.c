/* tests/unit/usernet_forward_test.c — 用户态协议栈：外面发给 guest 的 UDP，和 guest 能不能访问 host 自己
 *
 * 判据来源：
 *   - 每个对方看到的都是同一个端口在回答它，互不相干：RFC 4787 REQ-1、REQ-8。时限：REQ-5。
 *   - 差错消息里带着 guest 当初发的包：RFC 792。没有人的端口：RFC 1122 3.2.2.1、RFC 9293 3.5.2。
 *   - 参考帧按这些格式拼成，由 tshark（打开 IP 和 UDP 的校验和检查）确认过。
 */
#include "usernet_tcp_harness.h"

/* host 上的 127.0.0.1:50000 发给 guest 的 53 端口，和它的回答 */
static const uint8_t query_in[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x24, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
    0x22, 0xb9, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0xc3, 0x50,
    0x00, 0x35, 0x00, 0x10, 0x69, 0x77, 0x71, 0x75, 0x65, 0x73, 0x74, 0x69,
    0x6f, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t reply_guest[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x22, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x11,
    0x63, 0xcb, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x02, 0x00, 0x35,
    0xc3, 0x50, 0x00, 0x0e, 0xe9, 0xe3, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

#define LOOPBACK  IPV4(127, 0, 0, 1)
#define FAR       IPV4(198, 51, 100, 9)
#define CLIENT    50000
#define DNS       53

/* host 上转发的端口。协议栈只该用它发送，从不关闭它 */
static struct usernet_socket g_fwd[2] = { { .open = true }, { .open = true } };

static void arrives_at(struct usernet_socket *s, uint32_t from, uint16_t port, uint32_t local,
                       const void *data, size_t len)
{
    struct usernet_dgram d = { .addr = addr_v4(from), .port = port, .local = addr_v4(local), .len = len };
    uint8_t *mem = malloc(len ? len : 1);

    if (!mem)
        exit(2);
    memcpy(mem, data, len);
    d.data = mem;
    begin();
    usernet_forward_input(g_un, s, addr_v4(GUEST), DNS, &d);
    free(mem);
}

static void arrives(uint32_t from, uint16_t port)
{
    arrives_at(&g_fwd[0], from, port, LOOPBACK, "question", 8);
}

/* guest 从 sport 发 "answer" 到 dst 的 dport */
static void guest_answers(uint16_t sport, uint32_t dst, uint16_t dport)
{
    BASE(reply_guest);
    put32(IP_DST, dst);
    put16(UDP_SPORT, sport);
    put16(UDP_DPORT, dport);
    fix_ip();
    fix_udp();
    input(g_f, g_len);
}

/* 上一次输入给了 guest 恰好一个数据报 */
static void expect_from(uint32_t addr, uint16_t port, const char *what)
{
    const uint8_t *f = g_out[0].data;

    expect_drop(-1, what);
    CHECK_U64(g_nr_out, 1, "%s: frames", what);
    CHECK_U64(get32(f + IP_SRC), addr, "%s: address", what);
    CHECK_U64(f[UDP_SPORT] << 8 | f[UDP_SPORT + 1], port, "%s: port", what);
    CHECK_U64(f[UDP_DPORT] << 8 | f[UDP_DPORT + 1], DNS, "%s: destination", what);
}

static void expect_answer(uint32_t addr, uint16_t port, uint32_t local, const char *what)
{
    expect_sent(addr_v4(addr), port, "answer", 6, what);
    CHECK_PTR(g_sent.sock, &g_fwd[0], "%s: socket", what);
    check_addr(g_sent.d.local, addr_v4(local), what);
}

static void begin_test(void)
{
    start(false);
    CHECK(g_fwd[0].open && g_fwd[1].open, "a forwarded port was closed");
}

/* ------------------------------------------------------------------ */

static void case_forward(void)
{
    static uint8_t big[65535];

    T_CASE("forward: a question and its answer, compared with frames tshark has checked");
    begin_test();
    arrives(LOOPBACK, CLIENT);
    EXPECT_ONE(query_in, "question");
    INPUT(reply_guest);
    expect_answer(LOOPBACK, CLIENT, LOOPBACK, "answer");
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_ACCEPTED), 1, "accepted");
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_OPENED), 0, "opened by the guest");
    CHECK_U64(g_nr_socks, 0, "sockets");

    T_CASE("forward: every client gets its own answers");
    arrives(FAR, 1234);
    expect_from(FAR, 1234, "another host");
    arrives(IPV4(127, 0, 0, 9), CLIENT);
    expect_from(UN_GATEWAY, CLIENT + 1, "looks like the first one, has another port");
    arrives(IPV4(10, 0, 2, 77), CLIENT);
    expect_from(UN_GATEWAY, CLIENT + 2, "one more");
    arrives(LOOPBACK, CLIENT);
    expect_from(UN_GATEWAY, CLIENT, "the first one again");
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_ACCEPTED), 4, "clients");
    guest_answers(DNS, UN_GATEWAY, CLIENT + 2);
    expect_answer(IPV4(10, 0, 2, 77), CLIENT, LOOPBACK, "fourth");
    guest_answers(DNS, UN_GATEWAY, CLIENT + 1);
    expect_answer(IPV4(127, 0, 0, 9), CLIENT, LOOPBACK, "third");
    guest_answers(DNS, FAR, 1234);
    expect_answer(FAR, 1234, LOOPBACK, "second");

    T_CASE("forward: the answer leaves from the address the client knows");
    arrives_at(&g_fwd[0], FAR, 1234, IPV4(192, 168, 1, 5), "question", 8);
    guest_answers(DNS, FAR, 1234);
    expect_answer(FAR, 1234, IPV4(192, 168, 1, 5), "after it has asked elsewhere");

    T_CASE("forward: what the guest starts itself is something else");
    guest_answers(DNS, FAR, 1235);
    CHECK(g_nr_socks == 1 && g_sent.sock == &g_socks[0], "another port of the client");
    guest_answers(DNS + 1, UN_GATEWAY, CLIENT);
    CHECK(g_nr_socks == 2 && g_sent.sock == &g_socks[1], "another port of the guest");
    CHECK(addr_equal(g_sent.d.addr, addr_v4(LOOPBACK)) && g_sent.d.port == CLIENT &&
          addr_is_none(g_sent.d.local), "to the host");

    T_CASE("forward: a datagram that is too long");
    arrives_at(&g_fwd[0], FAR, 1234, 0, big, sizeof(big));
    expect_dropped(USERNET_FLOW_BAD_DATA, "65535 bytes");
}

static void case_errors(void)
{
    struct usernet_error e = {
        .type = 3, .code = 3, .reporter = addr_v4(LOOPBACK),
        .about = { .addr = V4(127, 0, 0, 9), .port = CLIENT, .data = "answer", .len = 6 },
    };
    const uint8_t *f = g_out[0].data;

    T_CASE("forward: a client that is gone, the guest learns which one");
    begin_test();
    arrives(LOOPBACK, CLIENT);
    arrives(IPV4(127, 0, 0, 9), CLIENT);
    guest_answers(DNS, UN_GATEWAY, CLIENT + 1);
    begin();
    usernet_forward_error(g_un, &g_fwd[0], &e);
    expect_drop(-1, "error");
    CHECK_U64(g_nr_out, 1, "frames");
    CHECK(f[ICMP_HDR] == 3 && f[ICMP_HDR + 1] == 3, "type %u code %u", f[ICMP_HDR], f[ICMP_HDR + 1]);
    CHECK_U64(get32(f + 42 + 16), UN_GATEWAY, "sent to");
    CHECK_U64(f[42 + 20] << 8 | f[42 + 21], DNS, "sent from port");
    CHECK_U64(f[42 + 22] << 8 | f[42 + 23], CLIENT + 1, "sent to port");

    T_CASE("forward: an error about somebody who never asked");
    e.about.port++;
    begin();
    usernet_forward_error(g_un, &g_fwd[0], &e);
    expect_dropped(USERNET_FLOW_BAD_DATA, "wrong port");
    e.about.port--;
    begin();
    usernet_forward_error(g_un, &g_fwd[1], &e);
    expect_dropped(USERNET_FLOW_BAD_DATA, "wrong socket");
}

static void case_lifetime(void)
{
    unsigned i;

    T_CASE("forward: a client is forgotten after 5 minutes, the port stays open");
    begin_test();
    arrives(FAR, 1234);
    later(200000);
    guest_answers(DNS, FAR, 1234);
    later(299999);
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_EXPIRED), 0, "expired a moment before");
    later(1);
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_EXPIRED), 1, "expired");
    INPUT(arp_request);                 /* 太久了，协议栈不再相信记下的 MAC */
    arrives(FAR, 1234);
    expect_from(FAR, 1234, "comes back");
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_ACCEPTED), 2, "as a new one");

    T_CASE("forward: too many clients, the one unused for longest makes room");
    begin_test();
    for (i = 0; i < FLOW_TABLE_SIZE; i++) {
        later(1);
        arrives(FAR, (uint16_t)(2000 + i));
    }
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_EVICTED), 0, "evicted while there is room");
    arrives(FAR, 5000);
    CHECK_U64(usernet_counter(g_un, USERNET_FLOW_EVICTED), 1, "evicted");
    guest_answers(DNS, FAR, 5000);
    expect_answer(FAR, 5000, LOOPBACK, "the new one");
    guest_answers(DNS, FAR, 2001);
    expect_answer(FAR, 2001, LOOPBACK, "the second");
    guest_answers(DNS, FAR, 2000);
    CHECK(g_sent.sock != &g_fwd[0], "the first is still known");

    T_CASE("forward: a port that is closed is not used any more");
    begin_test();
    arrives(FAR, 1234);
    arrives_at(&g_fwd[1], FAR, 1235, 0, "question", 8);
    begin();
    usernet_forward_closed(g_un, &g_fwd[0]);
    guest_answers(DNS, FAR, 1235);
    CHECK_PTR(g_sent.sock, &g_fwd[1], "the other port");
    guest_answers(DNS, FAR, 1234);
    CHECK_PTR(g_sent.sock, &g_socks[0], "a flow of the guest instead");
}

static void case_host_loopback(void)
{
    T_CASE("host loopback off: a connection to the gateway is refused");
    begin_test();
    usernet_set_host_loopback(g_un, false);
    g_dst = UN_GATEWAY;
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    CHECK_U64(g_nr_out, 1, "frames");
    CHECK_U64(out_seg(0, "SYN").flags, RST | ACK, "flags");
    CHECK_U64(g_nr_streams, 0, "sockets");
    g_dst = OUTSIDE;
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    CHECK_U64(g_nr_streams, 1, "sockets, another host");

    T_CASE("host loopback off: a datagram to the gateway finds nobody");
    guest_answers(DNS, UN_GATEWAY, CLIENT);
    expect_drop(USERNET_FLOW_NO_SOCKET, "datagram");
    CHECK_U64(g_nr_socks, 0, "sockets");
    CHECK(g_nr_out == 1 && g_out[0].data[ICMP_HDR] == 3 && g_out[0].data[ICMP_HDR + 1] == 3,
          "no port unreachable");
    guest_answers(DNS, UN_DNS, DNS);
    check_addr(g_sent.d.addr, g_resolver, "the name server still works");

    T_CASE("host loopback off: whoever asks from there still gets an answer");
    arrives(LOOPBACK, CLIENT);
    expect_from(UN_GATEWAY, CLIENT, "question");
    guest_answers(DNS, UN_GATEWAY, CLIENT);
    expect_answer(LOOPBACK, CLIENT, LOOPBACK, "answer");
}

static void case_report(void)
{
    char text[1024] = "";
    FILE *f = fmemopen(text, sizeof(text), "w");

    if (!f)
        exit(2);
    T_CASE("forward: the report shows who talks to whom");
    begin_test();
    arrives(LOOPBACK, CLIENT);
    later(7000);
    guest_answers(4000, FAR, 9);
    guest_answers(4001, UN_DNS, DNS);
    usernet_report(g_un, f);
    fclose(f);
    CHECK(!strcmp(text, "udp 10.0.2.15:53 <- 10.0.2.2:50000 idle 7 s\n"
                  "udp 10.0.2.15:4000 -> * idle 0 s\n"
                  "udp 10.0.2.15:4001 -> 10.0.2.3:53 idle 0 s\n"), "%s", text);

    T_CASE("which addresses a guest can have");
    CHECK(usernet_is_guest(addr_v4(USERNET_FIRST_GUEST)) && usernet_is_guest(V4(10, 0, 2, 200)),
          "guests");
    CHECK(!usernet_is_guest(addr_v4(UN_GATEWAY)) && !usernet_is_guest(addr_v4(UN_DNS)) &&
          !usernet_is_guest(V4(10, 0, 2, 255)) && !usernet_is_guest(addr_v4(OUTSIDE)), "others");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_forward();
    case_errors();
    case_lifetime();
    case_host_loopback();
    case_report();
    usernet_destroy(g_un);
    CHECK_U64(g_nr_socks + g_nr_streams, 0, "sockets left after destroy");
    CHECK(g_fwd[0].open && g_fwd[1].open, "a forwarded port was closed");
    return T_SUMMARY();
}
