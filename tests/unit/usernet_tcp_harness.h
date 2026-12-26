/* tests/unit/usernet_tcp_harness.h — 扮演 guest 一端，和用户态协议栈的 TCP 说话
 *
 * say 发一个段，expect_seg 检查收到的段。两边的序号都从各自的起点算起，SYN 是 0，第一个字节是 1。
 * start(true) 让两个方向的序号在前几十个字节里就绕过 2^32。g_dst6 不是 NULL 时 guest 用 IPv6 连接它。
 */
#ifndef USERNET_TCP_HARNESS_H
#define USERNET_TCP_HARNESS_H

#include "usernet_ipv6_harness.h"
#include "usernet/tcp.h"

/* guest 连接 192.0.2.7 的 80 端口 */
__attribute__((unused))
static const uint8_t syn[] = {
    0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x00, 0x45, 0x00, 0x00, 0x3c, 0xbe, 0xef, 0x40, 0x00, 0x40, 0x06,
    0xad, 0xb6, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07, 0x9c, 0x40,
    0x00, 0x50, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa0, 0x02,
    0xfa, 0xf0, 0xd2, 0x67, 0x00, 0x00, 0x02, 0x04, 0x05, 0xb4, 0x04, 0x02,
    0x08, 0x0a, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x03,
    0x03, 0x07,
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
static const char *g_dst6;
static const uint8_t *g_opt;
static size_t g_opt_len;

static inline void put32(size_t off, uint32_t v)
{
    put16(off, (uint16_t)(v >> 16));
    put16(off + 2, (uint16_t)v);
}

enum { TCP_HDR = 34, TCP_FLAGS = 47, TCP_WND = 48, TCP_CSUM = 50, TCP_OPT = 54 };

/* 在 g_f 里填好从 TCP_HDR 开始的一个段，除了校验和 */
static inline void fill_segment(unsigned flags, uint32_t seq, uint32_t ack, uint16_t wnd,
                                const void *data, size_t len)
{
    memset(g_f + TCP_HDR, 0, sizeof(g_f) - TCP_HDR);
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
}

/* 在 g_f 里拼一个段 */
static inline void make(unsigned flags, uint32_t seq, uint32_t ack, uint16_t wnd, const void *data,
                        size_t len)
{
    size_t tcp_len = 20 + g_opt_len + len;

    fill_segment(flags, seq, ack, wnd, data, len);
    if (g_dst6) {
        uint8_t segment[USERNET_FRAME_MAX];

        memcpy(segment, g_f + TCP_HDR, tcp_len);
        make6(GUEST6, g_dst6, P_TCP, 64, segment, tcp_len, P_TCP, 0);
        return;
    }
    memcpy(g_f, syn, TCP_HDR);
    put16(IP_LEN, (uint16_t)(20 + tcp_len));
    put32(IP_DST, g_dst);
    fix_ip();
    put16(TCP_CSUM, (uint16_t)~ref_sum(ref_sum(6 + (uint32_t)tcp_len, g_f + IP_SRC, 8),
                                       g_f + TCP_HDR, tcp_len));
    g_len = TCP_HDR + tcp_len < 60 ? 60 : TCP_HDR + tcp_len;
}

static inline void say_data(unsigned flags, uint32_t seq, uint32_t ack, uint16_t wnd, const void *data,
                     size_t len)
{
    make(flags, seq, ack, wnd, data, len);
    input(g_f, g_len);
}

/* 平常的窗口。协商了扩大时是它的 128 倍 */
#define WND  500

static inline void say(unsigned flags, uint32_t seq, uint32_t ack)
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

static inline uint32_t get32(const uint8_t *p)
{
    return IPV4(p[0], p[1], p[2], p[3]);
}

/* 第 i 帧里的 TCP 段，长度给 *tcp_len。检查 IP 首部和校验和 */
static inline const uint8_t *out_tcp(unsigned i, size_t *tcp_len, const char *what)
{
    const uint8_t *f = g_out[i].data, *t = f + TCP_HDR;
    size_t total = (size_t)(f[IP_LEN] << 8 | f[IP_LEN + 1]);
    struct out6 o;

    if (g_dst6) {
        o = out6(i, what);
        CHECK(o.next == P_TCP && o.len <= 1460, "%s: header", what);
        check_addr(o.src, ADDR(g_dst6), what);
        check_addr(o.dst, ADDR(GUEST6), what);
        *tcp_len = o.len;
        return o.data;
    }
    *tcp_len = total - 20;
    CHECK(f[IP_PROTO] == 6 && total <= 1500, "%s: header", what);
    CHECK_U64(get32(f + IP_SRC), g_dst, "%s: source", what);
    CHECK_U64(get32(f + IP_DST), GUEST, "%s: destination", what);
    CHECK_U64(ref_sum(ref_sum(6 + (uint32_t)*tcp_len, f + IP_SRC, 8), t, *tcp_len), 0xffff,
              "%s: checksum", what);
    return t;
}

/* 上一次输入引出的第 i 帧。顺便检查每一段都该满足的 */
static inline struct seg out_seg(unsigned i, const char *what)
{
    const uint8_t *t;
    size_t tcp_len, hdr;

    CHECK(i < g_nr_out, "%s: only %u frames sent", what, g_nr_out);
    if (i >= g_nr_out)
        return (struct seg){ 0 };
    t = out_tcp(i, &tcp_len, what);
    hdr = (t[12] >> 4) * 4u;
    CHECK(hdr >= 20 && hdr <= tcp_len, "%s: length of the header", what);
    CHECK((t[0] << 8 | t[1]) == g_dport && (t[2] << 8 | t[3]) == g_sport, "%s: ports", what);
    return (struct seg){
        .flags = t[13], .seq = get32(t + 4) - g_iss, .ack = get32(t + 8) - g_isn,
        .wnd = (uint32_t)(t[14] << 8 | t[15]),
        .len = tcp_len - hdr, .opt_len = hdr - 20, .data = t + hdr, .opt = t + 20,
    };
}

/* 上一次输入恰好引出一段 */
static inline struct seg expect_seg(unsigned flags, uint32_t seq, uint32_t ack, size_t len,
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

static inline void expect_silence(const char *what)
{
    CHECK_U64(g_nr_out, 0, "%s: segments", what);
}

/* ------------------------------------------------------------------ */
/* host 一侧                                                           */
/* ------------------------------------------------------------------ */

static inline void connected(int err)
{
    begin();
    g_stream->connected = !err;
    usernet_conn_connected(g_un, g_stream->conn, err);
    usernet_flush(g_un);
}

/* 告诉协议栈 socket 上有了变化 */
static inline void ready(void)
{
    begin();
    usernet_conn_ready(g_un, g_stream->conn);
    usernet_flush(g_un);
}

static inline void host_sends(const void *data, size_t len)
{
    g_stream->in = data;
    g_stream->in_len = len;
    ready();
}

static inline void host_closes(void)
{
    g_stream->in_eof = true;
    ready();
}

static inline void host_fails(int err)
{
    g_stream->error = err;
    ready();
}

static inline void later(uint64_t ms)
{
    g_now += ms;
    begin();
    usernet_set_time(g_un, g_now);
    usernet_expire(g_un);
}

/* ------------------------------------------------------------------ */
/* 起点                                                                */
/* ------------------------------------------------------------------ */

__attribute__((unused))
static const uint8_t linux_opt[] = { 2, 4, 5, 0xb4, 1, 3, 3, 7 };       /* MSS 1460，左移 7 位 */

/* wrap 时两边的第一个序号都离 2^32 只有几十。协议栈的来自时钟 */
static inline void start(bool wrap)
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
    g_dst6 = NULL;
    g_opt = NULL;
    g_opt_len = 0;
    INPUT(arp_request);
}

static inline void say_syn(const uint8_t *opt, size_t len, uint16_t wnd)
{
    g_opt = opt;
    g_opt_len = len;
    say_data(SYN, 0, 0, wnd, NULL, 0);
    g_opt_len = 0;
}

static inline void open_conn(void)
{
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    say(ACK, 1, 1);
}

/* 表里唯一的那条连接，没有时是 NULL */
static inline struct usernet_conn *the_conn(void)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++)
        if (g_un->conns[i])
            return g_un->conns[i];
    return NULL;
}

/* 同上，但是一定要有：没有时报告失败，给一个空的，后面的用例接着跑 */
static inline struct usernet_conn *conn(void)
{
    static struct usernet_conn none;

    CHECK(the_conn() != NULL, "the connection is gone");
    return the_conn() ? the_conn() : &none;
}

/* 让拥塞窗口不起作用，剩下的只有 guest 的窗口 */
static inline void no_congestion(void)
{
    conn()->cc.cwnd = 1 << 20;
}

/* 没有连接时说成 "gone" */
static inline const char *state(void)
{
    return the_conn() ? tcp_state_name(the_conn()->state) : "gone";
}

static inline void expect_state(const char *want, const char *what)
{
    CHECK(!strcmp(state(), want), "%s: state is %s, want %s", what, state(), want);
}

#endif /* USERNET_TCP_HARNESS_H */
