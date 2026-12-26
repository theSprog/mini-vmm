/* tests/unit/usernet_accept_test.c — 用户态协议栈的 TCP：外面来连接 guest
 *
 * 判据来源：
 *   - SYN-SENT 时来的段、旧连接留下的确认、两边同时打开：RFC 9293 3.10.7.3 和 3.5 的图 8、图 9。
 *   - SYN 里的窗口不移位：RFC 7323 2.2。没有答应的选项不能用：RFC 7323 1.3、RFC 2018 第 2 节。
 *   - SYN 重传之后的 RTO 和初始窗口：RFC 6298 5.7、RFC 5681 3.1。ARP 请求的间隔：RFC 1122 2.3.2.1。
 *   - 参考帧按这些格式拼成，由 tshark（打开 IP 和 TCP 的校验和检查）确认过。
 */
#include "usernet_tcp_harness.h"

/* host 上的 127.0.0.1:50000 连接 guest 的 22 端口：guest 看到的是网关在连它 */
static const uint8_t syn_in[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x40, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x22, 0xa8, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0xc3, 0x50,
    0x00, 0x16, 0x0e, 0xe6, 0xb2, 0x80, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x02,
    0xff, 0xff, 0x56, 0xd1, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4, 0x01, 0x01,
    0x08, 0x0a, 0x00, 0x0f, 0x42, 0x40, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x04, 0x02, 0x01, 0x03, 0x03, 0x03,
};
static const uint8_t syn_ack_guest[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x22, 0xac, 0x0a, 0x00, 0x02, 0x0f, 0x0a, 0x00, 0x02, 0x02, 0x00, 0x16,
    0xc3, 0x50, 0x00, 0x00, 0x10, 0x00, 0x0e, 0xe6, 0xb2, 0x81, 0xa0, 0x12,
    0xfe, 0x88, 0x59, 0xec, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4, 0x04, 0x02,
    0x08, 0x0a, 0x00, 0x00, 0x00, 0x4d, 0x00, 0x0f, 0x42, 0x40, 0x01, 0x03,
    0x03, 0x07,
};
static const uint8_t ack_in[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x34, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x22, 0xb4, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0xc3, 0x50,
    0x00, 0x16, 0x0e, 0xe6, 0xb2, 0x81, 0x00, 0x00, 0x10, 0x01, 0x80, 0x10,
    0x80, 0x00, 0x07, 0x41, 0x00, 0x00, 0x01, 0x01, 0x08, 0x0a, 0x00, 0x0f,
    0x42, 0x40, 0x00, 0x00, 0x00, 0x4d,
};

#define LOOPBACK  IPV4(127, 0, 0, 1)
#define CLIENT    50000
#define SSH       22

static uint8_t g_content[20000];

/* from:port 连上了 host 的端口，它转到 guest 的 22 */
static bool outside_connects_to(uint32_t guest, uint32_t from, uint16_t port)
{
    struct usernet_stream *s = take_stream(addr_v4(from), port);

    s->connected = true;
    begin();
    s->conn = usernet_conn_accept(g_un, s, addr_v4(from), port, addr_v4(guest), SSH);
    if (!s->conn)
        return false;
    usernet_flush(g_un);
    return true;
}

static bool outside_connects(uint32_t from, uint16_t port)
{
    return outside_connects_to(GUEST, from, port);
}

/* 之后的 say 和 expect_seg 说的是网关的 50000 端口和 guest 的 22 */
static void start_inbound(bool wrap)
{
    start(wrap);
    g_sport = SSH;
    g_dst = UN_GATEWAY;
    g_dport = CLIENT;
}

static bool is_arp_request(unsigned i)
{
    return i < g_nr_out && g_out[i].data[ETH_TYPE + 1] == 6 && g_out[i].data[ARP_OP + 1] == 1;
}

/* guest 的 SYN 或者 SYN,ACK，opt 是里面的选项 */
static void say_open(unsigned flags, uint16_t wnd, const uint8_t *opt, size_t opt_len)
{
    g_opt = opt;
    g_opt_len = opt_len;
    say_data(flags, 0, 1, wnd, NULL, 0);
    g_opt_len = 0;
}

static void open_inbound(bool wrap)
{
    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say_open(SYN | ACK, 64240, linux_opt, sizeof(linux_opt));
}

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

static void case_reference(void)
{
    T_CASE("accept: the handshake, compared with frames tshark has checked");
    start(false);
    CHECK(outside_connects(LOOPBACK, CLIENT), "accepted");
    EXPECT_ONE(syn_in, "SYN");
    expect_state("SYN-SENT", "SYN");
    INPUT(syn_ack_guest);
    EXPECT_ONE(ack_in, "ACK");
    expect_state("ESTABLISHED", "SYN,ACK");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_ACCEPTED), 1, "accepted");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_OPENED), 0, "opened by the guest");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_CONNECTED), 1, "connected");
}

static void case_transfer(bool wrap)
{
    T_CASE(wrap ? "accept: data and the end in both directions, sequence numbers wrap"
                : "accept: data and the end in both directions");
    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    host_sends("hello", 5);
    expect_silence("nothing is read before the guest has agreed");
    CHECK_U64(g_stream->in_len, 5, "still with the host");
    say_open(SYN | ACK, 64240, linux_opt, sizeof(linux_opt));
    expect_seg(ACK | PSH, 1, 1, 5, "the ACK takes the data along");
    say_data(ACK, 1, 6, WND, "welcome", 7);
    expect_seg(ACK, 6, 8, 0, "answer of the guest");
    CHECK(g_stream->out_len == 7 && !memcmp(g_stream->out, "welcome", 7), "what the host got");
    host_closes();
    expect_seg(FIN | ACK, 6, 8, 0, "the outside is done");
    say(FIN | ACK, 8, 7);
    expect_seg(ACK, 7, 9, 0, "the guest is done");
    CHECK(!g_stream->open && !g_stream->reset, "closed in order");
    expect_state("TIME-WAIT", "the one who closes first waits");
}

static void case_options(void)
{
    struct seg s;

    T_CASE("accept: only what the guest agrees to is used");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    say_open(SYN | ACK, 4000, NULL, 0);
    s = expect_seg(ACK, 1, 1, 0, "no options");
    CHECK_U64(s.opt_len, 0, "options");
    CHECK_U64(s.wnd, 65535, "the window is not scaled");
    CHECK(!conn()->sack_ok && !conn()->ts_ok, "SACK or timestamps");
    host_sends(g_content, 3000);
    s = out_seg(0, "data");
    CHECK_U64(s.len, 536, "a guest that says nothing takes segments of 536 bytes");

    T_CASE("accept: the window of a SYN,ACK is not scaled");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    say_open(SYN | ACK, 1000, linux_opt, sizeof(linux_opt));
    host_sends(g_content, 5000);
    expect_seg(ACK, 1, 1, 1000, "as much as fits");

    T_CASE("accept: data in a SYN,ACK is not acknowledged, the guest sends it again");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    g_opt = linux_opt;
    g_opt_len = sizeof(linux_opt);
    say_data(SYN | ACK, 0, 1, 64240, "abc", 3);
    g_opt_len = 0;
    expect_seg(ACK, 1, 1, 0, "only the SYN");
    say_data(ACK, 1, 1, WND, "abc", 3);
    CHECK(g_stream->out_len == 3 && !memcmp(g_stream->out, "abc", 3), "what the host got");
}

/* 图 8：两边同时打开 */
static void case_simultaneous(bool wrap)
{
    T_CASE(wrap ? "accept: both sides open at once, sequence numbers wrap"
                : "accept: both sides open at once");
    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say_open(SYN, 64240, linux_opt, sizeof(linux_opt));
    expect_seg(SYN | ACK, 0, 1, 0, "SYN of the guest");
    expect_state("SYN-RECEIVED", "SYN of the guest");
    say_open(SYN, 64240, linux_opt, sizeof(linux_opt));
    expect_seg(SYN | ACK, 0, 1, 0, "the same SYN again");
    say_open(SYN | ACK, 64000, linux_opt, sizeof(linux_opt));
    expect_state("ESTABLISHED", "its SYN,ACK");
    expect_silence("nothing left to say");
    CHECK_U64(conn()->snd_wnd, 64000, "window, a multiple of the scale");
    host_sends("hello", 5);
    expect_seg(ACK | PSH, 1, 1, 5, "data");

    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say_open(SYN, 64240, linux_opt, sizeof(linux_opt));
    say(ACK, 1, 1);
    expect_state("ESTABLISHED", "an ACK alone will do");
}

/* ------------------------------------------------------------------ */
/* 打不开                                                              */
/* ------------------------------------------------------------------ */

static void case_refused(bool wrap)
{
    T_CASE(wrap ? "accept: a port nobody listens on, sequence numbers wrap"
                : "accept: a port nobody listens on");
    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say(RST | ACK, 0, 2);
    expect_dropped(USERNET_TCP_UNACCEPTABLE, "reset of something never sent");
    say(RST | ACK, 0, 0);
    expect_dropped(USERNET_TCP_UNACCEPTABLE, "reset of something old");
    say(RST, 0, 0);
    expect_dropped(USERNET_TCP_UNACCEPTABLE, "reset that proves nothing");
    say(FIN, 0, 0);
    expect_dropped(USERNET_TCP_UNACCEPTABLE, "neither SYN nor ACK");
    expect_state("SYN-SENT", "goes on");
    say(RST | ACK, 0, 1);
    expect_silence("refused");
    expect_state("gone", "refused");
    CHECK(!g_stream->open && g_stream->reset, "the outside is cut off");
}

/* 图 9：guest 还记得同一对地址端口上的旧连接 */
static void case_old_connection(bool wrap)
{
    T_CASE(wrap ? "accept: the guest remembers an old connection, sequence numbers wrap"
                : "accept: the guest remembers an old connection");
    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say(ACK, 5000, 700);
    expect_drop(USERNET_TCP_UNACCEPTABLE, "ACK of something old");
    expect_seg(RST, 700, 0, 0, "makes the guest forget it");
    say_open(SYN, 64240, linux_opt, sizeof(linux_opt));
    expect_state("SYN-RECEIVED", "the attempt had gone on");

    start_inbound(wrap);
    outside_connects(LOOPBACK, CLIENT);
    say(ACK, 5000, 0);
    expect_seg(RST, 0, 0, 0, "an ACK that does not cover the SYN");
    later(1000);
    expect_seg(SYN, 0, 0, 0, "SYN sent again");
    say_open(SYN | ACK, 64240, linux_opt, sizeof(linux_opt));
    expect_state("ESTABLISHED", "second attempt");
}

static void case_lost_syn(void)
{
    static const uint8_t with_ts[] = { 2, 4, 5, 0xb4, 1, 1, 8, 10, 0, 0, 0, 9, 0, 0, 0, 0 };
    uint8_t opt[sizeof(with_ts)];
    unsigned i;

    T_CASE("accept: a lost SYN is sent again, later data starts slowly");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    later(999);
    expect_silence("a moment before");
    later(1);
    expect_seg(SYN, 0, 0, 0, "after 1 second");
    later(1999);
    expect_silence("a moment before");
    later(1);
    expect_seg(SYN, 0, 0, 0, "after 2 more");
    later(100);
    say_open(SYN | ACK, 64240, linux_opt, sizeof(linux_opt));
    CHECK(!conn()->rtt_valid, "which SYN was answered is unknown");
    host_sends(g_content, sizeof(g_content));
    expect_seg(ACK, 1, 1, 1460, "one segment");
    CHECK_U64(usernet_deadline(g_un), g_now + 3000, "RTO");

    T_CASE("accept: the silence before the handshake does not count later");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    later(1000);
    say_open(SYN | ACK, 64240, linux_opt, sizeof(linux_opt));
    later(16 * 60000);                  /* 比放弃的时限长 */
    INPUT(arp_request);
    host_sends("hello", 5);
    expect_seg(ACK | PSH, 1, 1, 5, "after a long quiet time");
    later(usernet_deadline(g_un) - g_now);
    expect_seg(ACK | PSH, 1, 1, 5, "sent again, not given up");

    T_CASE("accept: a timestamp tells which SYN was answered");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    later(1000);
    later(50);
    memcpy(opt, with_ts, sizeof(opt));
    for (i = 0; i < 4; i++)
        opt[12 + i] = (uint8_t)((g_now - 50) >> (24 - 8 * i));
    say_open(SYN | ACK, 64240, opt, sizeof(opt));
    CHECK(conn()->rtt_valid && conn()->srtt == 50, "round trip of %f ms", conn()->srtt);

    T_CASE("accept: a guest that never answers is given up after 4 minutes");
    start_inbound(false);
    outside_connects(LOOPBACK, CLIENT);
    for (i = 0; the_conn() && i < 100; i++) {
        CHECK(usernet_deadline(g_un) > g_now, "deadline");
        later(usernet_deadline(g_un) - g_now);
        /* 它还活着，只是不管这条连接 */
        if (is_arp_request(0))
            INPUT(arp_request);
    }
    CHECK(g_now - START_MS >= 239000 && g_now - START_MS <= 240000, "after %llu ms",
          (unsigned long long)(g_now - START_MS));
    CHECK(!g_stream->open && g_stream->reset, "the outside is told");
    expect_silence("the guest is not told, it never answered");
}

/* ------------------------------------------------------------------ */
/* 找不到 guest                                                        */
/* ------------------------------------------------------------------ */

static void case_no_guest(void)
{
    unsigned i;

    T_CASE("accept: the guest is asked for its MAC address every second");
    start_inbound(false);
    fresh();
    usernet_set_time(g_un, g_now);
    CHECK(outside_connects(LOOPBACK, CLIENT), "accepted");
    CHECK(g_nr_out == 1 && is_arp_request(0), "asked at once");
    CHECK_U64(usernet_deadline(g_un), g_now + 1000, "somebody has to remind us");
    later(999);
    expect_silence("a moment before");
    later(1);
    CHECK(g_nr_out == 1 && is_arp_request(0), "asked again");
    INPUT(arp_request);
    g_iss = conn()->iss;
    CHECK_U64(g_nr_out, 2, "an answer to its question, and the SYN");
    CHECK_U64(out_seg(1, "the guest is there").flags, SYN, "flags");
    CHECK_U64(usernet_deadline(g_un), g_now + 1000, "only the SYN has a timer");

    T_CASE("accept: nobody answers for 5 seconds");
    for (i = 0; i < 2; i++) {
        /* 第二次的表项里还记着第一次的失败，不能因此马上放弃 */
        if (!i)
            fresh();
        usernet_set_time(g_un, g_now);
        CHECK(outside_connects(LOOPBACK, (uint16_t)(CLIENT + i)), "accepted");
        later(4999);
        expect_state("SYN-SENT", "a moment before");
        later(1);
        expect_state("gone", "after 5 seconds");
        CHECK(!g_stream->open && g_stream->reset, "the outside is told");
        g_now += 60000;
    }

    T_CASE("accept: a guest that has vanished is not waited for to tell it the end");
    open_inbound(false);
    later(600000);
    host_sends("hello", 5);
    for (i = 0; i < 6; i++)
        later(1000);
    host_fails(-ECONNRESET);
    expect_state("gone", "its MAC address is not known any more");

    T_CASE("accept: a full link does not keep the timer busy");
    open_inbound(false);
    outside_connects_to(IPV4(10, 0, 2, 16), LOOPBACK, CLIENT);
    CHECK(is_arp_request(0), "second guest is asked for");
    g_streams[0].in = g_content;
    g_streams[0].in_len = 100;
    g_out_room = 0;
    usernet_conn_ready(g_un, g_streams[0].conn);
    later(1000);
    CHECK(usernet_deadline(g_un) > g_now, "deadline %llu is over",
          (unsigned long long)usernet_deadline(g_un));
    g_out_room = UINT_MAX;
    begin();
    usernet_flush(g_un);
    CHECK_U64(g_nr_out, 2, "the data and the question");
    CHECK(is_arp_request(0) || is_arp_request(1), "the question");
}

/* ------------------------------------------------------------------ */
/* guest 看到谁                                                        */
/* ------------------------------------------------------------------ */

static void expect_peer(uint32_t addr, uint16_t port, const char *what)
{
    check_addr(g_stream->conn->peer, addr_v4(addr), what);
    CHECK_U64(g_stream->conn->peer_port, port, "%s: port", what);
}

static void case_peer(void)
{
    T_CASE("accept: the guest sees who connects, the gateway if that makes no sense to it");
    start(false);
    outside_connects(IPV4(198, 51, 100, 9), 1234);
    expect_peer(IPV4(198, 51, 100, 9), 1234, "another host");
    outside_connects(LOOPBACK, 1234);
    expect_peer(UN_GATEWAY, 1234, "loopback");

    T_CASE("accept: two that look the same to the guest get different ports");
    outside_connects(IPV4(10, 0, 2, 77), 1234);
    expect_peer(UN_GATEWAY, 1235, "a host with an address of this network");
    outside_connects(IPV4(127, 0, 0, 9), 1234);
    expect_peer(UN_GATEWAY, 1236, "third");
    outside_connects(LOOPBACK, UINT16_MAX);
    outside_connects(IPV4(127, 0, 0, 9), UINT16_MAX);
    expect_peer(UN_GATEWAY, 1024, "after the last port");
}

static void case_limits(void)
{
    unsigned i;

    T_CASE("accept: a full table takes nobody, the socket stays with the caller");
    start(false);
    for (i = 0; i < TCP_TABLE_SIZE; i++)
        CHECK(outside_connects(LOOPBACK, (uint16_t)(2000 + i)), "connection %u", i);
    CHECK(!outside_connects(LOOPBACK, 5000), "one too many");
    expect_drop(USERNET_TCP_TABLE_FULL, "one too many");
    CHECK(g_stream->open, "closed by the stack");
    fake_hangup(g_stream, true);

    T_CASE("accept: destroying the stack closes a socket whose guest has not answered");
    start(false);
    outside_connects(LOOPBACK, CLIENT);
    usernet_destroy(g_un);
    g_un = NULL;
    CHECK(!g_stream->open && g_stream->reset, "cut off");
}

static void case_report(void)
{
    char text[1024] = "";
    FILE *f = fmemopen(text, sizeof(text), "w");

    if (!f)
        exit(2);
    T_CASE("accept: the report shows both kinds of connections");
    open_inbound(false);
    host_sends("hello", 5);
    INPUT(syn);
    usernet_report(g_un, f);
    fclose(f);
    CHECK(strstr(text, "tcp 10.0.2.15:22 <- 10.0.2.2:50000 ESTABLISHED snd-wnd 64240 "
                 "rcv-wnd 262144 cwnd 4380 unacked 5 to-guest 5 to-host 0\n"), "inbound: %s", text);
    CHECK(strstr(text, "tcp 10.0.2.15:40000 -> 192.0.2.7:80 LISTEN "), "outbound: %s", text);
}

int main(int argc, char **argv)
{
    int wrap;

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_reference();
    for (wrap = 0; wrap < 2; wrap++) {
        case_transfer(wrap);
        case_simultaneous(wrap);
        case_refused(wrap);
        case_old_connection(wrap);
    }
    case_options();
    case_lost_syn();
    case_no_guest();
    case_peer();
    case_limits();
    case_report();
    usernet_destroy(g_un);
    CHECK_U64(g_nr_streams, 0, "sockets left after destroy");
    return T_SUMMARY();
}
