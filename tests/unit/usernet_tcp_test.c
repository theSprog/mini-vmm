/* tests/unit/usernet_tcp_test.c — 用户态协议栈的 TCP：guest 和它之间的连接
 *
 * 判据来源：
 *   - 状态转移、段的接受、回应的序号：RFC 9293 3.3.2 的状态图和 3.10.7。
 *   - 收发两边避免小窗口：RFC 9293 3.8.6.2。MSS 和窗口扩大选项：RFC 9293 3.7.1、RFC 7323 第 2 节。
 *   - RST 和 SYN 的挑战 ACK、确认号的范围：RFC 5961。空闲时限：RFC 5382 REQ-5。
 *   - 参考帧按这些格式拼成，由 tshark（打开 IP 和 TCP 的校验和检查）确认过。
 *
 * guest 这一端由测试扮演：say 发一个段，expect_seg 检查收到的段。两边的序号都从各自的起点算起，SYN
 * 是 0，第一个字节是 1。大部分用例从两组起点各跑一次，第二组让两个方向的序号在前几十个字节里就绕过
 * 2^32。
 */
#include "usernet_harness.h"
#include "usernet/tcp.h"

/* guest 连接 192.0.2.7 的 80 端口，发 "GET /"，得到 "hello, guest" */
static const uint8_t syn[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x3c, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x06,
    0xad, 0xb6, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07, 0x9c, 0x40,
    0x00, 0x50, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa0, 0x02,
    0xfa, 0xf0, 0xd2, 0x67, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4, 0x04, 0x02,
    0x08, 0x0a, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x03,
    0x03, 0x07,
};
static const uint8_t syn_ack[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x30, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x6c, 0xb2, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x50,
    0x9c, 0x40, 0x0e, 0xe6, 0xb2, 0x80, 0x00, 0x00, 0x10, 0x01, 0x70, 0x12,
    0xff, 0xff, 0x47, 0xff, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4, 0x01, 0x03,
    0x03, 0x02,
};
static const uint8_t request[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x2d, 0xbe, 0xf0, 0x40, 0x00, 0x40, 0x06,
    0xad, 0xc4, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07, 0x9c, 0x40,
    0x00, 0x50, 0x00, 0x00, 0x10, 0x01, 0x0e, 0xe6, 0xb2, 0x81, 0x50, 0x18,
    0x01, 0xf6, 0xa7, 0x5c, 0x00, 0x00, 0x47, 0x45, 0x54, 0x20, 0x2f, 0x00,
};
static const uint8_t request_ack[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x28, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x6c, 0xba, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x50,
    0x9c, 0x40, 0x0e, 0xe6, 0xb2, 0x81, 0x00, 0x00, 0x10, 0x06, 0x50, 0x10,
    0x7f, 0xfe, 0xf3, 0xc1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t answer[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x34, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x6c, 0xae, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x50,
    0x9c, 0x40, 0x0e, 0xe6, 0xb2, 0x81, 0x00, 0x00, 0x10, 0x06, 0x50, 0x18,
    0x7f, 0xfe, 0xa6, 0x6e, 0x00, 0x00, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x2c,
    0x20, 0x67, 0x75, 0x65, 0x73, 0x74,
};
static const uint8_t refused[] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x28, 0x00, 0x00, 0x40, 0x00, 0x40, 0x06,
    0x6c, 0xba, 0xc0, 0x00, 0x02, 0x07, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x50,
    0x9c, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x01, 0x50, 0x14,
    0x00, 0x00, 0x35, 0x29, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

#define GUEST    IPV4(10, 0, 2, 15)
#define OUTSIDE  IPV4(192, 0, 2, 7)
#define SPORT    40000
#define DPORT    80

enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16, URG = 32 };

/* ------------------------------------------------------------------ */
/* guest 发送                                                          */
/* ------------------------------------------------------------------ */

static uint32_t g_isn;                  /* guest 的 SYN 的序号 */
static uint32_t g_iss;                  /* 协议栈的 */
static uint64_t g_now;
static uint16_t g_sport = SPORT, g_dport = DPORT;
static uint32_t g_dst = OUTSIDE;
static const uint8_t *g_opt;
static size_t g_opt_len;

static void put32(size_t off, uint32_t v)
{
    put16(off, (uint16_t)(v >> 16));
    put16(off + 2, (uint16_t)v);
}

enum { TCP_HDR = 34, TCP_FLAGS = 47, TCP_WND = 48, TCP_CSUM = 50, TCP_OPT = 54 };

/* 在 g_f 里拼一个段 */
static void make(unsigned flags, uint32_t seq, uint32_t ack, uint16_t wnd, const void *data,
                 size_t len)
{
    size_t tcp_len = 20 + g_opt_len + len;

    BASE(syn);
    memset(g_f + TCP_HDR, 0, sizeof(g_f) - TCP_HDR);
    put16(IP_LEN, (uint16_t)(20 + tcp_len));
    put32(IP_DST, g_dst);
    fix_ip();
    put16(TCP_HDR, g_sport);
    put16(TCP_HDR + 2, g_dport);
    put32(TCP_HDR + 4, g_isn + seq);
    put32(TCP_HDR + 8, flags & ACK ? g_iss + ack : 0);
    g_f[TCP_HDR + 12] = (uint8_t)((20 + g_opt_len) / 4 << 4);
    g_f[TCP_FLAGS] = (uint8_t)flags;
    put16(TCP_WND, wnd);
    if (g_opt_len)
        memcpy(g_f + TCP_OPT, g_opt, g_opt_len);
    if (len)
        memcpy(g_f + TCP_OPT + g_opt_len, data, len);
    put16(TCP_CSUM, (uint16_t)~ref_sum(ref_sum(6 + (uint32_t)tcp_len, g_f + IP_SRC, 8),
                                       g_f + TCP_HDR, tcp_len));
    g_len = TCP_HDR + tcp_len < 60 ? 60 : TCP_HDR + tcp_len;
}

static void say_data(unsigned flags, uint32_t seq, uint32_t ack, uint16_t wnd, const void *data,
                     size_t len)
{
    make(flags, seq, ack, wnd, data, len);
    input(g_f, g_len);
}

/* 平常的窗口。协商了扩大时是它的 128 倍 */
#define WND  500

static void say(unsigned flags, uint32_t seq, uint32_t ack)
{
    say_data(flags, seq, ack, WND, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* guest 收到                                                          */
/* ------------------------------------------------------------------ */

struct seg {
    unsigned       flags;
    uint32_t       seq, ack, wnd;       /* seq 和 ack 从起点算起 */
    size_t         len, opt_len;
    const uint8_t *data, *opt;
};

static uint32_t get32(const uint8_t *p)
{
    return IPV4(p[0], p[1], p[2], p[3]);
}

/* 上一次输入引出的第 i 帧。顺便检查每一段都该满足的：地址、校验和、长度 */
static struct seg out_seg(unsigned i, const char *what)
{
    const uint8_t *f = g_out[i].data, *t = f + TCP_HDR;
    size_t total = (size_t)(f[IP_LEN] << 8 | f[IP_LEN + 1]), tcp_len = total - 20;
    size_t hdr = (t[12] >> 4) * 4u;

    CHECK(i < g_nr_out, "%s: only %u frames sent", what, g_nr_out);
    if (i >= g_nr_out)
        return (struct seg){ 0 };
    CHECK(f[IP_PROTO] == 6 && total <= 1500 && hdr >= 20 && hdr <= tcp_len, "%s: header", what);
    CHECK_U64(get32(f + IP_SRC), g_dst, "%s: source", what);
    CHECK_U64(get32(f + IP_DST), GUEST, "%s: destination", what);
    CHECK((t[0] << 8 | t[1]) == g_dport && (t[2] << 8 | t[3]) == g_sport, "%s: ports", what);
    CHECK_U64(ref_sum(ref_sum(6 + (uint32_t)tcp_len, f + IP_SRC, 8), t, tcp_len), 0xffff,
              "%s: checksum", what);
    return (struct seg){
        .flags = t[13], .seq = get32(t + 4) - g_iss, .ack = get32(t + 8) - g_isn,
        .wnd = (uint32_t)(t[14] << 8 | t[15]),
        .len = tcp_len - hdr, .opt_len = hdr - 20, .data = t + hdr, .opt = t + 20,
    };
}

/* 上一次输入恰好引出一段 */
static struct seg expect_seg(unsigned flags, uint32_t seq, uint32_t ack, size_t len,
                             const char *what)
{
    struct seg s;

    CHECK_U64(g_nr_out, 1, "%s: segments", what);
    if (!g_nr_out)
        return (struct seg){ 0 };
    s = out_seg(0, what);
    CHECK_U64(s.flags, flags, "%s: flags", what);
    CHECK_U64(s.seq, seq, "%s: sequence number", what);
    if (flags & ACK)
        CHECK_U64(s.ack, ack, "%s: acknowledgment number", what);
    CHECK_U64(s.len, len, "%s: length", what);
    return s;
}

static void expect_silence(const char *what)
{
    CHECK_U64(g_nr_out, 0, "%s: segments", what);
}

/* ------------------------------------------------------------------ */
/* host 一侧                                                           */
/* ------------------------------------------------------------------ */

static void connected(int err)
{
    begin();
    g_stream->connected = !err;
    usernet_conn_connected(g_un, g_stream->conn, err);
    usernet_flush(g_un);
}

/* 告诉协议栈 socket 上有了变化 */
static void ready(void)
{
    begin();
    usernet_conn_ready(g_un, g_stream->conn);
    usernet_flush(g_un);
}

static void host_sends(const void *data, size_t len)
{
    g_stream->in = data;
    g_stream->in_len = len;
    ready();
}

static void host_closes(void)
{
    g_stream->in_eof = true;
    ready();
}

static void host_fails(int err)
{
    g_stream->error = err;
    ready();
}

static void later(uint64_t ms)
{
    g_now += ms;
    begin();
    usernet_set_time(g_un, g_now);
    usernet_expire(g_un);
}

/* ------------------------------------------------------------------ */
/* 起点                                                                */
/* ------------------------------------------------------------------ */

static const uint8_t linux_opt[] = { 2, 4, 5, 0xb4, 1, 3, 3, 7 };       /* MSS 1460，左移 7 位 */

/* wrap 时两边的第一个序号都离 2^32 只有几十。协议栈的来自时钟 */
static void start(bool wrap)
{
    fresh();
    g_now = wrap ? 17179869 : START_MS;
    g_isn = wrap ? 0xfffffff0 : 0x1000;
    g_iss = (uint32_t)(g_now * 250);
    CHECK(!wrap || g_iss > 0xffffffc0, "initial sequence number %x does not wrap", g_iss);
    usernet_set_time(g_un, g_now);
    g_sport = SPORT;
    g_dport = DPORT;
    g_dst = OUTSIDE;
    g_opt = NULL;
    g_opt_len = 0;
    INPUT(arp_request);
}

static void say_syn(const uint8_t *opt, size_t len, uint16_t wnd)
{
    g_opt = opt;
    g_opt_len = len;
    say_data(SYN, 0, 0, wnd, NULL, 0);
    g_opt_len = 0;
}

static void open_conn(void)
{
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    say(ACK, 1, 1);
}

/* 表里唯一的那条连接，没有时是 NULL */
static struct usernet_conn *the_conn(void)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++)
        if (g_un->conns[i])
            return g_un->conns[i];
    return NULL;
}

/* 同上，但是一定要有：没有时报告失败，给一个空的，后面的用例接着跑 */
static struct usernet_conn *conn(void)
{
    static struct usernet_conn none;

    CHECK(the_conn() != NULL, "the connection is gone");
    return the_conn() ? the_conn() : &none;
}

/* 没有连接时说成 "gone" */
static const char *state(void)
{
    return the_conn() ? tcp_state_name(the_conn()->state) : "gone";
}

static void expect_state(const char *want, const char *what)
{
    CHECK(!strcmp(state(), want), "%s: state is %s, want %s", what, state(), want);
}

/* ------------------------------------------------------------------ */
/* 参考帧                                                              */
/* ------------------------------------------------------------------ */

static void case_order(void)
{
    static const uint32_t from[] = { 0, 1000, 0x7ffffff0, 0xfffffff0 };
    size_t i;

    T_CASE("tcp: the order of sequence numbers is that of their distance");
    for (i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
        uint32_t a = from[i], b = a + 100;

        CHECK(seq_lt(a, b) && !seq_lt(b, a) && !seq_lt(a, a), "%x before %x", a, b);
        CHECK(seq_le(a, b) && !seq_le(b, a) && seq_le(a, a), "%x not after %x", a, b);
    }
}

static void case_reference(void)
{
    T_CASE("tcp: nobody answers for the other host before it has answered");
    start(false);
    INPUT(syn);
    expect_silence("SYN");
    expect_state("LISTEN", "SYN");
    CHECK_U64(g_stream->addr, OUTSIDE, "connects to");
    CHECK_U64(g_stream->port, 80, "port");
    INPUT(syn);
    expect_silence("SYN sent again");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_OPENED), 1, "connections after the same SYN");

    T_CASE("tcp: a request and an answer, compared with frames tshark has checked");
    connected(0);
    EXPECT_ONE(syn_ack, "SYN,ACK");
    say(ACK, 1, 1);
    expect_silence("handshake done");
    INPUT(request);
    EXPECT_ONE(request_ack, "request");
    CHECK(g_stream->out_len == 5 && !memcmp(g_stream->out, "GET /", 5), "what the host got");
    host_sends("hello, guest", 12);
    EXPECT_ONE(answer, "answer");

    T_CASE("tcp: a refused connection gets a reset the guest accepts");
    start(false);
    INPUT(syn);
    connected(-ECONNREFUSED);
    EXPECT_ONE(refused, "refused");
    expect_state("gone", "refused");
}

/* ------------------------------------------------------------------ */
/* 状态图                                                              */
/* ------------------------------------------------------------------ */

/* 到达一个状态的步骤，都从 ESTABLISHED 开始。每个字符是一个事件，和下面 happen 里的一样 */
static const struct {
    const char *state, *path;
    uint32_t    seq, ack;               /* 之后 guest 发送用的序号和确认号 */
} ways[] = {
    { "ESTABLISHED", "",     1, 1 },
    { "FIN-WAIT-1",  "e",    1, 2 },
    { "FIN-WAIT-2",  "ea",   1, 2 },
    { "CLOSE-WAIT",  "f",    2, 1 },
    { "CLOSING",     "eo",   2, 2 },
    { "LAST-ACK",    "fe",   2, 2 },
    { "TIME-WAIT",   "eaf",  2, 2 },
};
#define NR_WAYS (sizeof(ways) / sizeof(ways[0]))

static void happen(char event)
{
    switch (event) {
    case 'e': host_closes(); break;                     /* 外面不再发送 */
    case 'a': say(ACK, 1, 2); break;                    /* 确认了协议栈的 FIN */
    case 'f': say(FIN | ACK, 1, conn()->fin_sent ? 2 : 1); break;   /* guest 不再发送 */
    case 'o': say(FIN | ACK, 1, 1); break;              /* 同上，还没有看到协议栈的 FIN */
    }
}

static void reach(size_t way, bool wrap)
{
    const char *p;

    start(wrap);
    open_conn();
    for (p = ways[way].path; *p; p++)
        happen(*p);
    expect_state(ways[way].state, "on the way");
}

/* 图上的每一条边。fin 是 guest 的 FIN 确认了协议栈的 FIN，crossing 是没有确认 */
static void case_diagram(bool wrap)
{
    T_CASE(wrap ? "tcp: opening, sequence numbers wrap" : "tcp: opening");
    start(wrap);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    expect_state("LISTEN", "SYN");
    connected(0);
    expect_seg(SYN | ACK, 0, 1, 0, "connected");
    expect_state("SYN-RECEIVED", "connected");
    say(ACK, 1, 1);
    expect_silence("ACK of the SYN");
    expect_state("ESTABLISHED", "ACK of the SYN");

    T_CASE(wrap ? "tcp: the guest closes first, sequence numbers wrap"
                : "tcp: the guest closes first");
    say(FIN | ACK, 1, 1);
    expect_seg(ACK, 1, 2, 0, "FIN of the guest");
    expect_state("CLOSE-WAIT", "FIN of the guest");
    CHECK(g_stream->shut && g_stream->open, "the host socket is half closed");
    host_closes();
    expect_seg(FIN | ACK, 1, 2, 0, "FIN of the outside");
    expect_state("LAST-ACK", "FIN of the outside");
    CHECK(!g_stream->open && !g_stream->reset, "the host socket is closed in the normal way");
    say(ACK, 2, 2);
    expect_silence("last ACK");
    expect_state("gone", "last ACK");

    T_CASE(wrap ? "tcp: the outside closes first, sequence numbers wrap"
                : "tcp: the outside closes first");
    reach(0, wrap);
    host_closes();
    expect_seg(FIN | ACK, 1, 1, 0, "FIN of the outside");
    expect_state("FIN-WAIT-1", "FIN of the outside");
    say(ACK, 1, 2);
    expect_silence("ACK of the FIN");
    expect_state("FIN-WAIT-2", "ACK of the FIN");
    CHECK(g_stream->open && !g_stream->shut, "the guest can still send");
    say(FIN | ACK, 1, 2);
    expect_seg(ACK, 2, 2, 0, "FIN of the guest");
    expect_state("TIME-WAIT", "FIN of the guest");
    CHECK(!g_stream->open && !g_stream->reset, "the host socket is closed in the normal way");
    CHECK(!conn()->tx.mem && !conn()->rx.mem, "TIME-WAIT holds no buffers");

    T_CASE(wrap ? "tcp: FIN and the ACK of a FIN in one segment, sequence numbers wrap"
                : "tcp: FIN and the ACK of a FIN in one segment");
    reach(1, wrap);
    say(FIN | ACK, 1, 2);
    expect_seg(ACK, 2, 2, 0, "FIN,ACK");
    expect_state("TIME-WAIT", "FIN,ACK");

    T_CASE(wrap ? "tcp: both sides close at once, sequence numbers wrap"
                : "tcp: both sides close at once");
    reach(1, wrap);
    say(FIN | ACK, 1, 1);
    expect_seg(ACK, 2, 2, 0, "crossing FIN");
    expect_state("CLOSING", "crossing FIN");
    say(ACK, 2, 2);
    expect_silence("ACK of the FIN");
    expect_state("TIME-WAIT", "ACK of the FIN");

    T_CASE(wrap ? "tcp: a FIN that completes the handshake, sequence numbers wrap"
                : "tcp: a FIN that completes the handshake");
    start(wrap);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    say(FIN | ACK, 1, 1);
    expect_seg(ACK, 1, 2, 0, "FIN in SYN-RECEIVED");
    expect_state("CLOSE-WAIT", "FIN in SYN-RECEIVED");
}

/* 每个状态下都一样的三件事：RST，不该有的 SYN，外面断开了 */
static void case_every_state(bool wrap)
{
    size_t i;

    T_CASE(wrap ? "tcp: a reset ends every state, sequence numbers wrap"
                : "tcp: a reset ends every state");
    for (i = 0; i < NR_WAYS; i++) {
        reach(i, wrap);
        say(RST, ways[i].seq, 0);
        expect_silence(ways[i].state);
        expect_state("gone", ways[i].state);
        CHECK(!g_stream->open, "%s: the host socket is closed", ways[i].state);
        /* 两个方向都结束之后才来的，外面已经正常结束了 */
        CHECK_U64(g_stream->reset, i <= 3, "%s: the outside is told", ways[i].state);
    }
    start(wrap);
    say_syn(NULL, 0, 1000);
    connected(0);
    say(RST, 1, 0);
    expect_silence("SYN-RECEIVED");
    expect_state("gone", "SYN-RECEIVED");
    CHECK(g_stream->reset, "SYN-RECEIVED: the outside is told");

    T_CASE(wrap ? "tcp: a SYN on a live connection gets an ACK, sequence numbers wrap"
                : "tcp: a SYN on a live connection gets an ACK");
    for (i = 0; i < NR_WAYS; i++) {
        struct seg s;

        if (!strcmp(ways[i].state, "TIME-WAIT"))
            continue;
        reach(i, wrap);
        say(SYN, ways[i].seq + 5, 0);
        s = expect_seg(ACK, conn()->snd_nxt - g_iss, ways[i].seq, 0, ways[i].state);
        expect_state(ways[i].state, ways[i].state);
        /* 重启过的 guest 不认识这个 ACK，照它的确认号发来 RST */
        say(RST, s.ack, 0);
        expect_state("gone", ways[i].state);
    }

    T_CASE(wrap ? "tcp: the outside breaks off, sequence numbers wrap"
                : "tcp: the outside breaks off");
    for (i = 0; i < NR_WAYS; i++) {
        uint32_t nxt;

        reach(i, wrap);
        if (!g_stream->open)
            continue;
        nxt = conn()->snd_nxt - g_iss;
        g_stream->error = -ECONNRESET;
        if (g_stream->in_eof)               /* 已经读到头的，写的时候才知道 */
            say_data(ACK, ways[i].seq, ways[i].ack, WND, "x", 1);
        else
            ready();
        expect_seg(RST | ACK, nxt, ways[i].seq + g_stream->in_eof, 0, ways[i].state);
        expect_state("gone", ways[i].state);
    }
}

static void case_time_wait(void)
{
    uint32_t old_iss;

    T_CASE("tcp: TIME-WAIT lasts a minute, a repeated FIN starts it over");
    reach(6, false);
    later(59999);
    expect_state("TIME-WAIT", "a moment before");
    say(FIN | ACK, 1, 2);
    expect_seg(ACK, 2, 2, 0, "FIN again");
    later(59999);
    expect_state("TIME-WAIT", "started over");
    CHECK_U64(usernet_deadline(g_un), g_now + 1, "deadline");
    later(1);
    expect_state("gone", "a minute later");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_CLOSED),
              usernet_counter(g_un, USERNET_TCP_OPENED), "closed connections");

    T_CASE("tcp: TIME-WAIT makes way for a new connection with later sequence numbers");
    reach(6, false);
    say(SYN, 1, 0);
    expect_seg(ACK, 2, 2, 0, "SYN from before");
    expect_state("TIME-WAIT", "SYN from before");
    old_iss = g_iss;
    say(SYN, 3, 0);
    expect_silence("new SYN");
    expect_state("LISTEN", "new SYN");
    g_isn += 3;
    connected(0);
    CHECK(g_nr_out == 1 && get32(g_out[0].data + TCP_HDR + 4) - old_iss > 2 &&
          get32(g_out[0].data + TCP_HDR + 4) - old_iss < 1u << 31,
          "the new sequence numbers do not come after the old ones");

    T_CASE("tcp: a guest that gives up connecting and starts over");
    start(false);
    say_syn(NULL, 0, 1000);
    g_isn += 77;
    say_syn(NULL, 0, 1000);
    CHECK_U64(g_nr_streams, 1, "sockets");
    CHECK(!g_streams[0].open || !g_streams[1].open, "the first attempt is dropped");
    connected(0);
    expect_seg(SYN | ACK, 0, 1, 0, "second attempt");
}

/* ------------------------------------------------------------------ */
/* 选项                                                                */
/* ------------------------------------------------------------------ */

static uint8_t g_data[TCP_BUF_SIZE * 3];

static void case_options(void)
{
    static const struct {
        const char *what;
        uint8_t     opt[12];
        size_t      opt_len;
        size_t      mss;                /* 之后每段最多这么长 */
        int         shift;              /* guest 的窗口左移几位，-1 表示没有协商 */
    } tests[] = {
        { "no options",            { 0 }, 0, 536, -1 },
        { "MSS",                   { 2, 4, 5, 0x78 }, 4, 1400, -1 },
        { "MSS above ours",        { 2, 4, 0x23, 0 }, 4, 1460, -1 },
        { "MSS 0",                 { 2, 4, 0, 0 }, 4, 64, -1 },
        { "window scale",          { 3, 3, 7, 1 }, 4, 536, 7 },
        { "window scale 0",        { 3, 3, 0, 1 }, 4, 536, 0 },
        { "window scale 15",       { 3, 3, 15, 1 }, 4, 536, 14 },
        { "unknown option first",  { 99, 6, 2, 4, 1, 1, 2, 4, 5, 0x78, 1, 1 }, 12, 1400, -1 },
        { "end of the list",       { 0, 2, 4, 5, 0x78, 1, 1, 1 }, 8, 536, -1 },
        { "MSS of a wrong length", { 2, 3, 5, 1 }, 4, 536, -1 },
        { "length 0",              { 99, 0, 2, 4, 5, 0x78, 1, 1 }, 8, 536, -1 },
        { "length past the end",   { 1, 1, 2, 4 }, 4, 536, -1 },
        { "no room for a length",  { 1, 1, 1, 2 }, 4, 536, -1 },
    };
    size_t i;

    T_CASE("tcp: options of the SYN");
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        static const uint8_t mss_only[] = { 2, 4, 5, 0xb4 };
        static const uint8_t with_scale[] = { 2, 4, 5, 0xb4, 1, 3, 3, 2 };
        const char *what = tests[i].what;
        bool scaled = tests[i].shift >= 0;
        struct seg s;

        start(false);
        say_syn(tests[i].opt, tests[i].opt_len, 1000);
        connected(0);
        s = expect_seg(SYN | ACK, 0, 1, 0, what);
        CHECK_U64(s.opt_len, scaled ? 8 : 4, "%s: options sent", what);
        CHECK(!memcmp(s.opt, scaled ? with_scale : mss_only, s.opt_len), "%s: options", what);
        CHECK_U64(s.wnd, 65535, "%s: the window of a SYN,ACK is not scaled", what);
        /* 两个段的窗口：第二段更短，说明窗口按预期的位数移了 */
        say_data(ACK, 1, 1, (uint16_t)(tests[i].mss + 400), NULL, 0);
        CHECK_U64(conn()->snd_wnd, (tests[i].mss + 400) << (scaled ? tests[i].shift : 0),
                  "%s: window", what);
        host_sends(g_data, 3000);
        CHECK(g_nr_out > 0 && out_seg(0, what).len == tests[i].mss, "%s: first segment", what);
    }

    T_CASE("tcp: options after the SYN are ignored");
    reach(0, false);
    g_opt = linux_opt;
    g_opt_len = sizeof(linux_opt);
    ((uint8_t *)memcpy(g_data, linux_opt, sizeof(linux_opt)))[7] = 1;
    g_opt = g_data;
    say_data(ACK, 1, 1, 100, NULL, 0);
    g_opt_len = 0;
    CHECK_U64(conn()->snd_wnd, 100 << 7, "window");
}

/* ------------------------------------------------------------------ */
/* 段的接受                                                            */
/* ------------------------------------------------------------------ */

/* 每一行从刚建立的连接开始，guest 已经发过 "0123456789"（序号 1 到 10），协议栈发过 100 个字节、
 * 都确认了。之后来一个段 */
static void case_acceptance(bool wrap)
{
    static const struct {
        const char *what;
        unsigned    flags;
        uint32_t    seq, ack;
        const char *data;
        int         drop;               /* 因为什么丢掉，-1 表示没有 */
        const char *taken;              /* 交给 host 的内容 */
        bool        answer;             /* 立刻回 ACK */
    } tests[] = {
        { "in order",                    ACK, 11, 101, "abc", -1, "abc", true },
        { "all of it old",               ACK, 6, 101, "56789", USERNET_TCP_UNACCEPTABLE, "", true },
        { "the first part old",          ACK, 6, 101, "56789abc", -1, "abc", true },
        { "a gap before it",             ACK, 12, 101, "bc", USERNET_TCP_OUT_OF_ORDER, "", true },
        { "a keep-alive probe",          ACK, 10, 101, "", USERNET_TCP_UNACCEPTABLE, "", true },
        { "past the window",             ACK, 11 + TCP_BUF_SIZE, 101, "x", USERNET_TCP_UNACCEPTABLE, "", true },
        { "nothing, at the end of the window", ACK, 1 + TCP_BUF_SIZE, 101, "", USERNET_TCP_UNACCEPTABLE, "", true },
        { "the last byte of the window", ACK, TCP_BUF_SIZE, 101, "x", USERNET_TCP_OUT_OF_ORDER, "", true },
        { "far behind",                  ACK, 11 - 0x40000000u, 101, "x", USERNET_TCP_UNACCEPTABLE, "", true },
        { "no ACK bit",                  0, 11, 0, "abc", -1, "", false },
        { "acknowledges the future",     ACK, 11, 102, "abc", USERNET_TCP_UNACCEPTABLE, "", true },
        { "acknowledges the far past",   ACK, 11, 101 - 70000, "abc", USERNET_TCP_UNACCEPTABLE, "", true },
        { "an old acknowledgment",       ACK, 11, 50, "abc", -1, "abc", true },
        { "nothing but an ACK",          ACK, 11, 101, "", -1, "", false },
        { "urgent data",                 ACK | URG, 11, 101, "abc", -1, "abc", true },
        { "a FIN after a gap",           ACK | FIN, 12, 101, "", USERNET_TCP_OUT_OF_ORDER, "", true },
        { "a reset ahead of time",       RST, 12, 0, "", -1, "", true },
        { "a reset past the window",     RST, 11 + TCP_BUF_SIZE, 0, "", USERNET_TCP_UNACCEPTABLE, "", false },
        { "an old reset",                RST, 10, 0, "", USERNET_TCP_UNACCEPTABLE, "", false },
    };
    size_t i;

    T_CASE(wrap ? "tcp: which segments are acceptable, sequence numbers wrap"
                : "tcp: which segments are acceptable");
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        const char *what = tests[i].what;
        size_t n = strlen(tests[i].taken);

        reach(0, wrap);
        say_data(ACK, 1, 1, WND, "0123456789", 10);
        host_sends(g_data, 100);
        say(ACK, 11, 101);
        g_stream->out_len = 0;
        say_data(tests[i].flags, tests[i].seq, tests[i].ack, WND, tests[i].data,
                 strlen(tests[i].data));
        expect_drop(tests[i].drop, what);
        CHECK(g_stream->out_len == n && !memcmp(g_stream->out, tests[i].taken, n),
              "%s: the host got %zu bytes", what, g_stream->out_len);
        expect_state("ESTABLISHED", what);
        if (tests[i].answer)
            expect_seg(ACK, 101, 11 + (uint32_t)n, 0, what);
        else
            expect_silence(what);
    }
}

static void case_strangers(void)
{
    static const struct {
        const char *what;
        unsigned    flags;
        const char *data;
        unsigned    answer;             /* 0 表示没有回应 */
        uint32_t    seq, ack;
    } tests[] = {
        { "ACK",            ACK, "", RST, 5000, 0 },
        { "data",           ACK | PSH, "abc", RST, 5000, 0 },
        { "SYN,ACK",        SYN | ACK, "", RST, 5000, 0 },
        { "no flags",       0, "abc", RST | ACK, 0, 103 },
        { "FIN",            FIN, "ab", RST | ACK, 0, 103 },
        { "reset",          RST, "", 0, 0, 0 },
        { "SYN with reset", SYN | RST, "", 0, 0, 0 },
    };
    size_t i;

    T_CASE("tcp: a segment of no connection is answered with a reset, unless it is one");
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        const char *what = tests[i].what;

        start(false);
        g_iss = 0;
        say_data(tests[i].flags, 100, 5000, WND, tests[i].data, strlen(tests[i].data));
        expect_drop(USERNET_TCP_NO_CONNECTION, what);
        CHECK_U64(g_nr_streams, 0, "%s: sockets", what);
        if (tests[i].answer)
            expect_seg(tests[i].answer, tests[i].seq, tests[i].ack, 0, what);
        else
            expect_silence(what);
    }

    T_CASE("tcp: an ACK while the host is still connecting is reset, the attempt goes on");
    start(false);
    say_syn(NULL, 0, 1000);
    g_iss = 0;
    say(ACK, 1, 7);
    expect_seg(RST, 7, 0, 0, "ACK in LISTEN");
    expect_state("LISTEN", "ACK in LISTEN");
    say(RST, 1, 0);
    expect_state("LISTEN", "RST in LISTEN");

    T_CASE("tcp: a wrong acknowledgment of the handshake is reset, the handshake goes on");
    start(false);
    say_syn(NULL, 0, 1000);
    connected(0);
    host_sends(g_data, 5);
    expect_silence("data of the outside");
    say(ACK, 1, 2);
    expect_seg(RST, 2, 0, 0, "ACK of nothing");
    CHECK_U64(g_stream->in_len, 5, "bytes left with the host before the handshake is done");
    say(ACK, 1, 0);
    expect_seg(RST, 0, 0, 0, "ACK of the time before the SYN");
    expect_state("SYN-RECEIVED", "wrong ACKs");

    T_CASE("tcp: malformed and broadcast segments get no answer");
    start(false);
    make(SYN, 0, 0, WND, NULL, 0);
    g_f[TCP_CSUM] ^= 1;
    input(g_f, g_len);
    expect_dropped(USERNET_TCP_BAD_CHECKSUM, "checksum");
    make(SYN, 0, 0, WND, NULL, 0);
    g_f[TCP_HDR + 12] = 4 << 4;
    input(g_f, g_len);
    expect_dropped(USERNET_TCP_BAD_HEADER, "header of 16 bytes");
    make(SYN, 0, 0, WND, NULL, 0);
    g_f[TCP_HDR + 12] = 6 << 4;
    input(g_f, g_len);
    expect_dropped(USERNET_TCP_BAD_HEADER, "header longer than the packet");
    make(SYN, 0, 0, WND, NULL, 0);
    put16(IP_LEN, 39);
    fix_ip();
    input(g_f, g_len);
    expect_dropped(USERNET_TCP_BAD_HEADER, "19 bytes");
    g_dst = IPV4(10, 0, 2, 255);
    say(SYN, 0, 0);
    expect_dropped(USERNET_TCP_BROADCAST, "broadcast");
    CHECK_U64(g_nr_streams, 0, "sockets");
}

/* ------------------------------------------------------------------ */
/* 流量控制                                                            */
/* ------------------------------------------------------------------ */

/* 从 g_data 的第 seq - 1 个字节起发 n 个，每段最多 1460 */
static void say_bulk(uint32_t seq, uint32_t ack, size_t n)
{
    size_t len;

    for (; n; n -= len, seq += (uint32_t)len) {
        len = n < 1460 ? n : 1460;
        say_data(ACK, seq, ack, WND, g_data + seq - 1, len);
    }
}

static void fill_data(void)
{
    size_t i;

    for (i = 0; i < sizeof(g_data); i++)
        g_data[i] = (uint8_t)(i * 7 + (i >> 8) * 13);
}

static void case_receive_window(bool wrap)
{
    struct seg s;
    size_t i;

    T_CASE(wrap ? "tcp: the window closes when the outside does not take the data, sequence numbers wrap"
                : "tcp: the window closes when the outside does not take the data");
    fill_data();
    reach(0, wrap);
    g_stream->room = 0;
    say_bulk(1, 1, TCP_BUF_SIZE);
    s = expect_seg(ACK, 1, 1 + TCP_BUF_SIZE, 0, "full");
    CHECK_U64(s.wnd, 0, "window when full");
    say_data(ACK, 1 + TCP_BUF_SIZE, 1, WND, "x", 1);
    s = expect_seg(ACK, 1, 1 + TCP_BUF_SIZE, 0, "a probe of the closed window");
    CHECK_U64(s.wnd, 0, "window after the probe");
    host_sends("y", 1);
    s = expect_seg(ACK | PSH, 1, 1 + TCP_BUF_SIZE, 1, "the other direction goes on");
    say(ACK, 1 + TCP_BUF_SIZE, 2);
    CHECK_U64(conn()->snd_una - g_iss, 2, "an ACK is accepted while the window is closed");

    T_CASE(wrap ? "tcp: the window opens by whole segments only, sequence numbers wrap"
                : "tcp: the window opens by whole segments only");
    g_stream->room = 1459;
    ready();
    expect_silence("room for less than a segment");
    g_stream->room = 1;
    ready();
    s = expect_seg(ACK, 2, 1 + TCP_BUF_SIZE, 0, "room for a segment");
    CHECK_U64(s.wnd, 1460 >> TCP_WND_SHIFT, "window");
    g_stream->room = sizeof(g_stream->out) - g_stream->out_len;
    ready();
    s = expect_seg(ACK, 2, 1 + TCP_BUF_SIZE, 0, "all taken");
    CHECK_U64(s.wnd, TCP_BUF_SIZE >> TCP_WND_SHIFT, "window");
    CHECK_U64(g_stream->out_len, TCP_BUF_SIZE, "bytes the host got");
    CHECK(!memcmp(g_stream->out, g_data, TCP_BUF_SIZE), "content");

    T_CASE(wrap ? "tcp: data past the window is cut off, sequence numbers wrap"
                : "tcp: data past the window is cut off");
    reach(0, wrap);
    g_stream->room = 0;
    say_bulk(1, 1, TCP_BUF_SIZE - 100);
    say_data(ACK | FIN, 1 + TCP_BUF_SIZE - 100, 1, WND, g_data + TCP_BUF_SIZE - 100, 300);
    s = expect_seg(ACK, 1, 1 + TCP_BUF_SIZE, 0, "too much");
    CHECK_U64(s.wnd, 0, "window");
    expect_state("ESTABLISHED", "a FIN behind the cut does not count");
    g_stream->room = sizeof(g_stream->out);
    ready();
    CHECK(g_stream->out_len == TCP_BUF_SIZE && !memcmp(g_stream->out, g_data, TCP_BUF_SIZE),
          "content, %zu bytes", g_stream->out_len);

    T_CASE("tcp: one ACK for a batch of segments");
    reach(0, wrap);
    begin();
    for (i = 0; i < 10; i++) {
        uint8_t *mem = malloc(USERNET_FRAME_ALIGN + sizeof(g_f));

        if (!mem)
            exit(2);
        make(ACK, 1 + (uint32_t)i * 100, 1, WND, g_data + i * 100, 100);
        memcpy(mem + USERNET_FRAME_ALIGN, g_f, g_len);
        usernet_input(g_un, mem + USERNET_FRAME_ALIGN, g_len);
        free(mem);
    }
    expect_silence("before the flush");
    usernet_flush(g_un);
    expect_seg(ACK, 1, 1001, 0, "after the flush");
}

/* 把上一次输入引出的段按顺序接在 *got 后面，内容要和 g_data 一致 */
static void collect(size_t *got, const char *what)
{
    unsigned i;

    for (i = 0; i < g_nr_out && i < MAX_OUT; i++) {
        struct seg s = out_seg(i, what);

        CHECK_U64(s.seq, 1 + *got, "%s: segment %u", what, i);
        CHECK(!memcmp(s.data, g_data + *got, s.len), "%s: content at %zu", what, *got);
        *got += s.len;
    }
}

static void case_send_window(bool wrap)
{
    size_t got = 0;
    struct seg s;

    T_CASE(wrap ? "tcp: sends no more than the window, sequence numbers wrap"
                : "tcp: sends no more than the window");
    fill_data();
    reach(0, wrap);                             /* 窗口是 500 << 7 */
    host_sends(g_data, sizeof(g_data));
    collect(&got, "first window");
    CHECK(got <= 64000 && got > 64000 - 1460, "%zu bytes sent into a window of 64000", got);
    CHECK_U64(conn()->tx.len, TCP_BUF_SIZE, "bytes held for the guest");
    CHECK_U64(g_stream->in_len, sizeof(g_data) - TCP_BUF_SIZE, "bytes left with the host");
    say_data(ACK, 1, 1 + (uint32_t)got, 0, NULL, 0);
    expect_silence("window closed");
    CHECK_U64(conn()->tx.len, TCP_BUF_SIZE, "acknowledged bytes make room for more");
    while (got < sizeof(g_data) && g_nr_out + 1) {
        size_t before = got;

        say(ACK, 1, 1 + (uint32_t)got);
        collect(&got, "next window");
        if (got == before)
            break;
    }
    CHECK_U64(got, sizeof(g_data), "bytes the guest got");
    s = out_seg(g_nr_out ? g_nr_out - 1 : 0, "last segment");
    CHECK_U64(s.flags, ACK | PSH, "flags of the last segment");
    say(ACK, 1, 1 + (uint32_t)got);
    CHECK_U64(conn()->tx.len, 0, "bytes held for the guest at the end");
    host_closes();
    expect_seg(FIN | ACK, 1 + (uint32_t)got, 1, 0, "FIN after all data");

    T_CASE(wrap ? "tcp: a FIN needs room in the window, sequence numbers wrap"
                : "tcp: a FIN needs room in the window");
    reach(0, wrap);
    say_data(ACK, 1, 1, 8, NULL, 0);            /* 1024 字节 */
    g_stream->in = g_data;
    g_stream->in_len = 1024;
    host_closes();
    expect_seg(ACK | PSH, 1, 1, 1024, "the data fills the window");
    say_data(ACK, 1, 513, 4, NULL, 0);
    expect_silence("still full");
    expect_state("ESTABLISHED", "still full");
    say(ACK, 1, 513);
    expect_seg(FIN | ACK, 1025, 1, 0, "room again");

    T_CASE(wrap ? "tcp: a small window is not used at once, sequence numbers wrap"
                : "tcp: a small window is not used at once");
    reach(0, wrap);
    say_data(ACK, 1, 1, 1, NULL, 0);            /* 128 字节 */
    host_sends(g_data, 1000);
    expect_silence("a window much smaller than before");
    CHECK_U64(usernet_deadline(g_un), g_now + 200, "deadline");
    later(199);
    expect_silence("199 ms");
    later(1);
    expect_seg(ACK, 1, 1, 128, "200 ms");
    say_data(ACK, 1, 129, 8, NULL, 0);          /* 1024 字节，剩下的都放得下 */
    expect_seg(ACK | PSH, 129, 1, 872, "enough for the rest");

    T_CASE("tcp: a guest whose window was never bigger gets small segments");
    start(wrap);
    say_syn(NULL, 0, 200);
    connected(0);
    say_data(ACK, 1, 1, 200, NULL, 0);
    host_sends(g_data, 1000);
    expect_seg(ACK, 1, 1, 200, "a window of 200");

    T_CASE("tcp: a window that shrinks below what is in flight");
    reach(0, wrap);
    host_sends(g_data, 3000);
    CHECK_U64(g_nr_out, 3, "segments");
    say_data(ACK, 1, 1461, 1, NULL, 0);
    host_sends(g_data, 1000);
    expect_silence("nothing fits");
    CHECK_U64(conn()->snd_nxt - g_iss, 3001, "sent so far");

    T_CASE("tcp: an old segment does not bring back its window");
    reach(0, wrap);
    say_data(ACK, 3, 1, 300, "c", 1);           /* 后发的先到 */
    say_data(ACK, 1, 1, 7, "ab", 2);
    CHECK_U64(conn()->snd_wnd, 300 << 7, "window from an older sequence number");
    host_sends(g_data, 100);
    say_data(ACK, 3, 101, 200, NULL, 0);
    say_data(ACK, 3, 50, 9, NULL, 0);
    CHECK_U64(conn()->snd_wnd, 200 << 7, "window with an older acknowledgment");
}

/* ------------------------------------------------------------------ */
/* 网线满了                                                            */
/* ------------------------------------------------------------------ */

static void flush(void)
{
    begin();
    usernet_flush(g_un);
}

static void case_link(void)
{
    static uint8_t other_host[sizeof(arp_request)];
    size_t got = 0, i;

    T_CASE("tcp: what the link does not take is sent later, nothing is lost");
    fill_data();
    start(false);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    g_out_room = 0;
    connected(0);
    expect_state("SYN-RECEIVED", "link full");
    g_out_room = UINT_MAX;
    flush();
    expect_seg(SYN | ACK, 0, 1, 0, "SYN,ACK");
    g_out_room = 0;
    say_data(ACK, 1, 1, WND, "abc", 3);
    g_out_room = UINT_MAX;
    flush();
    expect_seg(ACK, 1, 4, 0, "ACK");
    g_out_room = 0;
    host_sends(g_data, 5000);
    host_closes();
    expect_state("ESTABLISHED", "FIN not sent yet");
    g_out_room = UINT_MAX;
    flush();
    collect(&got, "data");
    CHECK_U64(got, 5000, "bytes");
    expect_state("FIN-WAIT-1", "FIN sent with the last data");
    flush();
    expect_silence("nothing left");

    T_CASE("tcp: a link that is always full serves every connection");
    reach(0, false);
    g_stream->in = g_data;
    g_stream->in_len = 60000;
    g_sport++;
    open_conn();
    CHECK_U64(g_nr_streams, 2, "sockets");
    g_out_room = 2;
    host_sends(g_data, 60000);
    usernet_conn_ready(g_un, g_streams[0].conn);
    for (i = 0; i < 2; i++) {
        g_out_room = 2;
        flush();
    }
    g_out_room = UINT_MAX;
    CHECK(g_un->conns[0]->snd_nxt != g_un->conns[0]->iss + 1 &&
          g_un->conns[1]->snd_nxt != g_un->conns[1]->iss + 1, "one of them got nothing");

    T_CASE("tcp: a reset waits for the link too");
    reach(0, false);
    g_out_room = 0;
    host_fails(-ECONNRESET);
    CHECK_U64(g_nr_streams, 0, "sockets");
    g_out_room = UINT_MAX;
    flush();
    expect_seg(RST | ACK, 1, 1, 0, "reset");
    expect_state("gone", "reset");

    T_CASE("tcp: a guest whose MAC address is not known is asked, others are not held up");
    reach(0, false);
    BASE(arp_request);
    g_f[ARP_SIP + 3] = 16;                      /* 第二台主机 */
    memcpy(other_host, g_f, sizeof(other_host));
    later(130000);
    host_sends(g_data, 10);                     /* 旧的还能用，同时去问 */
    CHECK_U64(g_nr_out, 2, "data and a question");
    later(60000);
    host_sends(g_data, 3000);
    CHECK_U64(g_nr_out, 1, "one question, no data");
    CHECK_U64(g_out[0].data[ETH_TYPE + 1], 6, "it is an ARP packet");
    INPUT(other_host);
    BASE(syn);
    put16(IP_SRC + 2, 0x0210);
    fix_ip();
    put16(TCP_CSUM, 0);
    put16(TCP_CSUM, (uint16_t)~ref_sum(ref_sum(6 + 40, g_f + IP_SRC, 8), g_f + TCP_HDR, 40));
    input(g_f, g_len);
    connected(0);
    CHECK(g_nr_out == 1 && g_out[0].data[IP_DST + 3] == 16, "the other host gets its SYN,ACK");
    INPUT(arp_request);
    CHECK_U64(g_nr_out, 1 + 3, "the answer brings the data");
}

/* ------------------------------------------------------------------ */
/* 半关闭                                                              */
/* ------------------------------------------------------------------ */

static void case_half_close(void)
{
    size_t got = 0;

    T_CASE("tcp: after its FIN the guest still receives");
    fill_data();
    reach(3, false);
    host_sends(g_data, 3000);
    collect(&got, "data in CLOSE-WAIT");
    CHECK_U64(got, 3000, "bytes");
    say(ACK, 2, 3001);
    host_closes();
    expect_seg(FIN | ACK, 3001, 2, 0, "FIN");

    T_CASE("tcp: after the FIN of the outside the guest still sends");
    reach(2, false);
    say_data(ACK, 1, 2, WND, "abc", 3);
    expect_seg(ACK, 2, 4, 0, "data in FIN-WAIT-2");
    CHECK_U64(g_stream->out_len, 3, "bytes the host got");
    say_data(ACK | FIN, 4, 2, WND, "def", 3);
    expect_seg(ACK, 2, 8, 0, "data with a FIN");
    CHECK(g_stream->out_len == 6 && !memcmp(g_stream->out, "abcdef", 6), "content");
    expect_state("TIME-WAIT", "FIN");

    T_CASE("tcp: data sent before the guest saw the FIN of the outside");
    reach(1, false);
    say_data(ACK, 1, 1, WND, "abc", 3);
    expect_seg(ACK, 2, 4, 0, "data in FIN-WAIT-1");
    CHECK_U64(g_stream->out_len, 3, "bytes the host got");
    expect_state("FIN-WAIT-1", "the FIN is not acknowledged");

    T_CASE("tcp: an ACK of the data is not one of the FIN behind it");
    reach(3, false);
    g_stream->in = g_data;
    g_stream->in_len = 100;
    host_closes();
    expect_seg(FIN | ACK | PSH, 1, 2, 100, "data with a FIN");
    say(ACK, 2, 51);
    expect_state("LAST-ACK", "half of the data");
    say(ACK, 2, 101);
    expect_state("LAST-ACK", "all of the data");
    say(ACK, 2, 102);
    expect_state("gone", "the FIN");

    T_CASE("tcp: the FIN of the guest reaches the outside after its data");
    reach(0, false);
    g_stream->room = 2;
    say_data(ACK | FIN, 1, 1, WND, "abcdef", 6);
    CHECK(!g_stream->shut, "told too early");
    g_stream->room = 100;
    ready();
    CHECK(g_stream->shut && g_stream->out_len == 6, "told after %zu bytes", g_stream->out_len);

    T_CASE("tcp: a connection that is over for the guest still delivers to the outside");
    reach(0, false);
    g_stream->room = 2;
    say_data(ACK | FIN, 1, 1, WND, "abcdef", 6);
    host_closes();
    say(ACK, 8, 2);
    expect_state("CLOSED", "over for the guest");
    CHECK(g_stream->open && !g_stream->shut, "the host socket stays");
    say_syn(linux_opt, sizeof(linux_opt), 1000);
    CHECK_U64(g_nr_streams, 2, "the ports can be used again");
    g_stream = &g_streams[0];
    g_stream->room = 100;
    ready();
    CHECK(!g_stream->open && !g_stream->reset && g_stream->shut && g_stream->out_len == 6,
          "closed after %zu bytes", g_stream->out_len);
}

/* ------------------------------------------------------------------ */
/* 连不上                                                              */
/* ------------------------------------------------------------------ */

static void case_connect_errors(void)
{
    static const struct {
        int     err;
        int     code;                   /* ICMP 目的不可达的代码，-1 是 RST，-2 是没有回应 */
    } tests[] = {
        { -ECONNREFUSED, -1 }, { -ECONNRESET, -1 }, { -ETIMEDOUT, -2 },
        { -ENETUNREACH, 0 }, { -EHOSTUNREACH, 1 }, { -EACCES, 13 }, { -EPERM, 13 }, { -EMFILE, 13 },
    };
    size_t i;
    int at_once;

    T_CASE("tcp: the guest gets the reason why the host cannot connect");
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        for (at_once = 0; at_once < 2; at_once++) {
            const uint8_t *icmp = g_out[0].data + ICMP_HDR;
            char what[32];

            snprintf(what, sizeof(what), "errno %d%s", -tests[i].err, at_once ? " at once" : "");
            start(false);
            g_iss = 0;
            g_connect_error = at_once ? tests[i].err : 0;
            say_syn(linux_opt, sizeof(linux_opt), 1000);
            if (!at_once)
                connected(tests[i].err);
            expect_state("gone", what);
            CHECK_U64(g_nr_streams, 0, "%s: sockets", what);
            if (tests[i].code == -1) {
                expect_seg(RST | ACK, 0, 1, 0, what);
            } else if (tests[i].code == -2) {
                expect_silence(what);
            } else {
                CHECK_U64(g_nr_out, 1, "%s: frames", what);
                CHECK(g_out[0].data[IP_PROTO] == 1 && icmp[0] == 3 && icmp[1] == tests[i].code,
                      "%s: ICMP type %u code %u", what, icmp[0], icmp[1]);
                /* guest 靠出错的包里的地址、端口和序号认出是哪个连接 */
                CHECK(get32(icmp + 8 + 12) == GUEST && get32(icmp + 8 + 16) == OUTSIDE &&
                      (icmp[28] << 8 | icmp[29]) == SPORT && (icmp[30] << 8 | icmp[31]) == DPORT &&
                      get32(icmp + 32) == g_isn, "%s: the packet in the message", what);
            }
        }
    }

    T_CASE("tcp: the gateway is the host itself, the name server is the one of the host");
    start(false);
    g_dst = UN_GATEWAY;
    say_syn(NULL, 0, 1000);
    CHECK_U64(g_stream->addr, INADDR_LOOPBACK, "address behind the gateway");
    connected(0);
    expect_seg(SYN | ACK, 0, 1, 0, "from the gateway");
    start(false);
    g_dst = UN_DNS;
    g_dport = 53;
    say_syn(NULL, 0, 1000);
    CHECK_U64(g_stream->addr, g_resolver, "address behind the name server");
    connected(0);
    expect_seg(SYN | ACK, 0, 1, 0, "from the name server");

    T_CASE("tcp: the name server has no other service, and none without a resolver");
    start(false);
    g_iss = 0;
    g_dst = UN_DNS;
    say_syn(NULL, 0, 1000);
    expect_seg(RST | ACK, 0, 1, 0, "port 80");
    g_dport = 53;
    g_resolver = 0;
    say_syn(NULL, 0, 1000);
    expect_seg(RST | ACK, 0, 1, 0, "no resolver");
    CHECK_U64(g_nr_streams, 0, "sockets");
}

/* ------------------------------------------------------------------ */
/* 上限和时限                                                          */
/* ------------------------------------------------------------------ */

static void case_limits(void)
{
    unsigned i;

    T_CASE("tcp: a full table refuses, connections in use are not touched");
    start(false);
    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        g_sport = (uint16_t)(1000 + i);
        open_conn();
    }
    CHECK_U64(g_nr_streams, TCP_TABLE_SIZE, "sockets");
    g_sport = SPORT;
    say_syn(NULL, 0, 1000);
    expect_drop(USERNET_TCP_TABLE_FULL, "one more");
    CHECK(g_nr_out == 1 && g_out[0].data[ICMP_HDR] == 3 && g_out[0].data[ICMP_HDR + 1] == 13,
          "the guest is told");
    CHECK_U64(g_nr_streams, TCP_TABLE_SIZE, "sockets after one more");

    T_CASE("tcp: the oldest TIME-WAIT makes way");
    for (i = 0; i < 2; i++) {                   /* 第 5 条先结束，第 3 条后结束 */
        g_now += 10;
        usernet_set_time(g_un, g_now);
        g_sport = (uint16_t)(1005 - i * 2);
        g_stream = &g_streams[5 - i * 2];
        host_closes();
        say(FIN | ACK, 1, 2);
    }
    CHECK_U64(g_nr_streams, TCP_TABLE_SIZE - 2, "sockets after two are done");
    g_sport = SPORT;
    say_syn(NULL, 0, 1000);
    expect_drop(-1, "one more");
    CHECK_U64(g_un->conns[5]->guest_port, SPORT, "the place of the oldest");
    CHECK(g_un->conns[3]->state == TCPS_TIME_WAIT, "the younger one stays");

    T_CASE("tcp: idle connections are given up, both sides are told");
    reach(0, false);
    later(124 * 60000 - 1);
    expect_state("ESTABLISHED", "a moment before");
    CHECK_U64(usernet_deadline(g_un), g_now + 1, "deadline");
    say(ACK, 1, 1);
    later(124 * 60000 - 1);
    expect_state("ESTABLISHED", "a segment starts it over");
    ready();
    later(124 * 60000 - 1);
    expect_state("ESTABLISHED", "the host starts it over");
    later(1);
    CHECK(g_stream->reset, "the outside is told");
    CHECK(out_seg(0, "RST").flags == (RST | ACK), "the guest is told");
    expect_state("gone", "idle");

    T_CASE("tcp: a connection that never comes about is given up after 4 minutes");
    start(false);
    say_syn(NULL, 0, 1000);
    later(4 * 60000 - 1);
    expect_state("LISTEN", "a moment before");
    later(1);
    expect_state("gone", "4 minutes");
    expect_silence("nothing to tell the guest");
    CHECK_U64(g_nr_streams, 0, "sockets");

    T_CASE("tcp: destroying the stack closes every socket");
    reach(0, false);
    g_stream->room = 0;
    say_data(ACK, 1, 1, WND, "abc", 3);
    usernet_destroy(g_un);
    g_un = NULL;
    CHECK(!g_stream->open && g_stream->reset, "cut off, not finished");
}

int main(int argc, char **argv)
{
    int wrap;

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_order();
    case_reference();
    for (wrap = 0; wrap < 2; wrap++) {
        case_diagram(wrap);
        case_every_state(wrap);
        case_acceptance(wrap);
        case_receive_window(wrap);
        case_send_window(wrap);
    }
    case_time_wait();
    case_options();
    case_strangers();
    case_link();
    case_half_close();
    case_connect_errors();
    case_limits();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
