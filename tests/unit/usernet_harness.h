/* tests/unit/usernet_harness.h — 用户态协议栈的单元测试共用的部分
 *
 * 协议栈的输出由 record_output 记下来；INPUT 喂一帧，之后的 expect_* 只说这一帧引出了什么。host 的
 * socket 也是替身：发送的数据报记下来，发送的结果由测试指定，外面来的东西由 HOST_SENDS 这样的宏
 * 直接交给协议栈。
 * 坏帧由好帧改一处得到（BASE 复制，put16 改，fix_* 重新填好校验和），改完要求恰好一个丢弃计数加
 * 一、没有任何输出：只看“没有回应”的话，被别的检查挡住的也算通过。
 *
 * 输入放在大小正好的堆内存里，多读一个字节 ASan 就会报告。
 */
#ifndef USERNET_HARNESS_H
#define USERNET_HARNESS_H

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "usernet/stack.h"
#include "harness.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    if (level > vmm_log_level)
        return;
    va_start(ap, fmt);
    fprintf(stderr, "       [log] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* 各字段在帧里的位置 */
enum {
    ETH_DST = 0, ETH_SRC = 6, ETH_TYPE = 12,
    ARP_HRD = 14, ARP_PRO = 16, ARP_HLN = 18, ARP_PLN = 19, ARP_OP = 20, ARP_SMAC = 22,
    ARP_SIP = 28, ARP_TIP = 38,
    IP_HDR = 14, IP_LEN = 16, IP_ID = 18, IP_FRAG = 20, IP_HOPS = 22, IP_PROTO = 23, IP_CSUM = 24, IP_SRC = 26, IP_DST = 30,
    ICMP_HDR = 34, ICMP_CSUM = 36, ICMP_ID = 38, ICMP_SEQ = 40,
    UDP_HDR = 34, UDP_SPORT = 34, UDP_DPORT = 36, UDP_LEN = 38, UDP_CSUM = 40, UDP_DATA = 42,
};

/* guest 是 10.0.2.15、52:54:00:12:34:56，在问网关的 MAC。协议栈由此学到 guest 的 */
__attribute__((unused))
static const uint8_t arp_request[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x52, 0x54,
    0x00, 0x12, 0x34, 0x56, 0x0a, 0x00, 0x02, 0x0f, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0a, 0x00, 0x02, 0x02,
};

#define V4(a, b, c, d)  addr_v4(IPV4(a, b, c, d))

static inline void check_addr(struct in6_addr got, struct in6_addr want, const char *what)
{
    CHECK(addr_equal(got, want), "%s: address is %s, want %s", what, ADDR_TEXT(got),
          ADDR_TEXT(want));
}

/* ------------------------------------------------------------------ */
/* 替身：guest 一侧的输出                                              */
/* ------------------------------------------------------------------ */

#define MAX_OUT  256                /* 放得下整个 TCP 窗口切成的段 */

/* 线上的帧：协议栈留下的事已经由 finish_frame 做完，所以检查它们的代码不用知道有没有 offload */
static struct {
    size_t  len;
    uint8_t data[USERNET_FRAME_MAX];
} g_out[MAX_OUT];
static unsigned g_nr_out;
/* 协议栈实际交出来的帧 */
static struct {
    size_t                 len;
    struct usernet_offload todo;
} g_raw[MAX_OUT];
static unsigned g_nr_raw;
static unsigned g_offload;              /* fresh 交给 usernet_set_offload 的 */
static unsigned g_out_room = UINT_MAX;  /* guest 还收得下多少帧 */
static struct usernet *g_un;
static uint64_t g_before[USERNET_NR_COUNTERS];

static inline uint16_t ref_sum(uint32_t sum, const uint8_t *p, size_t len);

static inline void record_frame(const uint8_t *frame, size_t len)
{
    CHECK(len >= 60 && len <= USERNET_FRAME_MAX, "output of %zu bytes", len);
    if (g_nr_out < MAX_OUT && len <= USERNET_FRAME_MAX) {
        memcpy(g_out[g_nr_out].data, frame, len);
        g_out[g_nr_out].len = len;
    }
    g_nr_out++;
}

static inline void store16(uint8_t *p, size_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* 扮演带 offload 的网卡：把一帧切成段，每一段改好长度、序号、标志和校验和（VirtIO 1.x 5.1.6.2）。没有
 * 数据的也走这里，算是一段。上层的校验和包括伪首部，里面的长度变了，所以重新算，不用帧里已有的和 */
static inline void finish_frame(const uint8_t *frame, size_t len, const struct usernet_offload *todo)
{
    const size_t ip = 14, tcp = todo->csum_start, hdr = tcp + (frame[tcp + 12] >> 4) * 4u;
    const bool v4 = frame[ip] >> 4 == 4;
    const size_t end = v4 ? ip + (size_t)(frame[ip + 2] << 8 | frame[ip + 3])
                          : tcp + (size_t)(frame[ip + 4] << 8 | frame[ip + 5]);
    const size_t mss = todo->gso_size ? todo->gso_size : end - hdr;
    size_t off = 0, n;
    uint32_t pseudo = (uint32_t)(6 + end - tcp);

    CHECK(tcp == ip + (v4 ? 20 : 40) && end <= len && hdr <= end, "TCP header at %zu of %zu", tcp, len);
    CHECK_U64(todo->hdr_len, todo->gso_size ? hdr : 0, "hdr_len");
    /* 只补做校验和的网卡不看首部，从 csum_start 加到底就算完，所以伪首部的和要已经在那里 */
    pseudo = v4 ? ref_sum(pseudo, frame + ip + 12, 8) : ref_sum(pseudo, frame + ip + 8, 32);
    CHECK_U64((unsigned)(frame[tcp + todo->csum_offset] << 8 | frame[tcp + todo->csum_offset + 1]), pseudo,
              "sum of the pseudo header");
    do {
        uint8_t f[USERNET_FRAME_MAX] = { 0 };
        uint32_t seq, sum;

        n = end - hdr - off < mss ? end - hdr - off : mss;
        CHECK(hdr + n <= sizeof(f), "a segment of %zu bytes", hdr + n);
        if (hdr + n > sizeof(f))
            return;
        memcpy(f, frame, hdr);
        memcpy(f + hdr, frame + hdr + off, n);
        memcpy(&seq, f + tcp + 4, 4);
        seq = htonl(ntohl(seq) + (uint32_t)off);
        memcpy(f + tcp + 4, &seq, 4);
        if (hdr + off + n < end)
            f[tcp + 13] &= (uint8_t)~9;             /* FIN 和 PSH 只属于最后一段 */
        sum = (uint32_t)(6 + hdr - tcp + n);
        if (v4) {
            store16(f + ip + 2, hdr - ip + n);
            store16(f + ip + 10, 0);
            store16(f + ip + 10, (uint16_t)~ref_sum(0, f + ip, 20));
            sum = ref_sum(sum, f + ip + 12, 8);
        } else {
            store16(f + ip + 4, hdr - tcp + n);
            sum = ref_sum(sum, f + ip + 8, 32);
        }
        store16(f + tcp + todo->csum_offset, 0);
        store16(f + tcp + todo->csum_offset, (uint16_t)~ref_sum(sum, f + tcp, hdr - tcp + n));
        record_frame(f, hdr + n < 60 ? 60 : hdr + n);
        off += n;
    } while (hdr + off < end);
}

static inline bool record_output(void *opaque, const uint8_t *frame, size_t len,
                                 const struct usernet_offload *todo)
{
    CHECK_PTR(opaque, g_out, "opaque");
    if (!g_out_room)
        return false;
    if (g_out_room != UINT_MAX)
        g_out_room--;
    if (g_nr_raw < MAX_OUT) {
        g_raw[g_nr_raw].len = len;
        g_raw[g_nr_raw].todo = *todo;
    }
    g_nr_raw++;
    if (todo->csum_start)
        finish_frame(frame, len, todo);
    else
        record_frame(frame, len);
    return true;
}

/* ------------------------------------------------------------------ */
/* 替身：host 的 socket                                                */
/* ------------------------------------------------------------------ */

struct usernet_socket {
    bool                 open;
    bool                 ipv6;          /* 只能发往这种 IP 的地址 */
    int                  protocol;
    struct usernet_flow *flow;
};

static struct usernet_socket g_socks[FLOW_TABLE_SIZE];
static unsigned g_nr_socks;         /* 现在开着的 */
static bool g_no_socket;            /* 假装开不了 */
static int g_send_result;
static uint32_t g_send_mtu;
static struct in6_addr g_resolver;
/* 最近一次发送，和上一次 begin 以来发送了几次 */
static struct {
    unsigned               nr;
    struct usernet_socket *sock;
    struct usernet_dgram   d;
    uint8_t                data[UINT16_MAX];
} g_sent;

static inline struct usernet_socket *fake_open(void *opaque, struct in6_addr to, int protocol,
                                               struct usernet_flow *flow)
{
    size_t i;

    CHECK_PTR(opaque, g_out, "opaque");
    if (g_no_socket)
        return NULL;
    for (i = 0; i < FLOW_TABLE_SIZE && g_socks[i].open; i++)
        ;
    CHECK(i < FLOW_TABLE_SIZE, "more than %d sockets", FLOW_TABLE_SIZE);
    if (i == FLOW_TABLE_SIZE)
        return NULL;
    g_socks[i] = (struct usernet_socket){ true, !addr_is_v4(to), protocol, flow };
    g_nr_socks++;
    return &g_socks[i];
}

static inline int fake_send(struct usernet_socket *s, const struct usernet_dgram *d, uint32_t *mtu)
{
    CHECK(s->open, "sent on a closed socket");
    CHECK(addr_is_v4(d->addr) != s->ipv6, "sent to %s on a socket of the other IP",
          ADDR_TEXT(d->addr));
    CHECK(d->ttl > 0 && d->len <= sizeof(g_sent.data), "ttl %u, %zu bytes", d->ttl, d->len);
    g_sent.nr++;
    g_sent.sock = s;
    g_sent.d = *d;
    memcpy(g_sent.data, d->data, d->len);
    *mtu = g_send_mtu;
    return g_send_result;
}

static inline void fake_close(struct usernet_socket *s)
{
    CHECK(s->open, "closed twice");
    s->open = false;
    g_nr_socks--;
}

static inline struct in6_addr fake_resolver(void *opaque)
{
    CHECK_PTR(opaque, g_out, "opaque");
    return g_resolver;
}

/* 流 socket。外面的主机要发来的内容由测试放进 in，guest 发给它的留在 out */
struct usernet_stream {
    bool                 open, connected, shut, reset;
    struct in6_addr      addr;
    uint16_t             port;
    struct usernet_conn *conn;
    const uint8_t       *in;
    size_t               in_len;
    bool                 in_eof;        /* in 读完之后是头，而不是 EAGAIN */
    int                  error;         /* 不为 0 时读写都得到它 */
    size_t               room;          /* 还能写多少 */
    size_t               out_len;
    uint8_t              out[1 << 19];
};

#define MAX_STREAMS  (TCP_TABLE_SIZE + 1)
static struct usernet_stream g_streams[MAX_STREAMS];
static unsigned g_nr_streams;       /* 现在开着的 */
static struct usernet_stream *g_stream;     /* 最近打开的 */
static int g_connect_error;         /* 不为 0 时立刻失败 */

/* 打开一个，成为 g_stream */
static inline struct usernet_stream *take_stream(struct in6_addr addr, uint16_t port)
{
    size_t i;

    for (i = 0; i < MAX_STREAMS - 1 && g_streams[i].open; i++)
        ;
    g_stream = &g_streams[i];
    CHECK(!g_stream->open, "too many streams");
    memset(g_stream, 0, offsetof(struct usernet_stream, out));
    g_stream->open = true;
    g_stream->addr = addr;
    g_stream->port = port;
    g_stream->room = sizeof(g_stream->out);
    g_nr_streams++;
    return g_stream;
}

static inline struct usernet_stream *fake_connect(void *opaque, struct in6_addr addr,
                                                  uint16_t port, struct usernet_conn *c, int *err)
{
    CHECK_PTR(opaque, g_out, "opaque");
    *err = g_connect_error;
    if (g_connect_error)
        return NULL;
    take_stream(addr, port)->conn = c;
    return g_stream;
}

static inline ssize_t fake_read(struct usernet_stream *s, const struct iovec *iov, int n)
{
    size_t total = 0;
    int i;

    CHECK(s->open && s->connected, "read from a stream that is not connected");
    if (s->error)
        return s->error;
    for (i = 0; i < n; i++) {
        size_t len = iov[i].iov_len < s->in_len ? iov[i].iov_len : s->in_len;

        if (len)
            memcpy(iov[i].iov_base, s->in, len);
        s->in += len;
        s->in_len -= len;
        total += len;
    }
    return total || s->in_eof ? (ssize_t)total : -EAGAIN;
}

static inline ssize_t fake_write(struct usernet_stream *s, const struct iovec *iov, int n)
{
    size_t total = 0;
    int i;

    CHECK(s->open && s->connected && !s->shut, "write to a stream that is not open for it");
    if (s->error)
        return s->error;
    for (i = 0; i < n; i++) {
        size_t len = iov[i].iov_len < s->room ? iov[i].iov_len : s->room;

        memcpy(s->out + s->out_len, iov[i].iov_base, len);
        s->out_len += len;
        s->room -= len;
        total += len;
    }
    return total ? (ssize_t)total : -EAGAIN;
}

static inline void fake_shutdown(struct usernet_stream *s)
{
    CHECK(s->open && s->connected && !s->shut, "shutdown of a stream that is not open for it");
    s->shut = true;
}

static inline void fake_hangup(struct usernet_stream *s, bool reset)
{
    CHECK(s->open, "hung up twice");
    s->open = false;
    s->reset = reset;
    g_nr_streams--;
}

static const struct usernet_ops fake_ops = {
    .output = record_output, .open = fake_open, .send = fake_send, .close = fake_close,
    .connect = fake_connect, .read = fake_read, .write = fake_write,
    .shutdown = fake_shutdown, .hangup = fake_hangup, .resolver = fake_resolver,
};

/* ------------------------------------------------------------------ */
/* 输入                                                                */
/* ------------------------------------------------------------------ */

#define START_MS  1000000

static inline void fresh(void)
{
    usernet_destroy(g_un);
    CHECK_U64(g_nr_socks + g_nr_streams, 0, "sockets left after destroy");
    g_un = usernet_create("test", &fake_ops, g_out);
    if (!g_un)
        exit(2);
    g_no_socket = false;
    g_out_room = UINT_MAX;
    g_send_result = g_connect_error = 0;
    g_send_mtu = 0;
    g_resolver = V4(203, 0, 113, 53);
    usernet_set_offload(g_un, g_offload);
    usernet_set_time(g_un, START_MS);
}

/* 之前的输出和计数清掉，后面的断言只说接下来的这一次输入 */
static inline void begin(void)
{
    int c;

    for (c = 0; c < USERNET_NR_COUNTERS; c++)
        g_before[c] = usernet_counter(g_un, c);
    g_nr_out = g_nr_raw = 0;
    g_sent.nr = 0;
}

__attribute__((unused))
static const struct usernet_offload g_nothing_to_do;

static inline void input_todo(const uint8_t *frame, size_t len, const struct usernet_offload *todo)
{
    uint8_t *mem = malloc(USERNET_FRAME_ALIGN + len);

    if (!mem)
        exit(2);
    begin();
    memcpy(mem + USERNET_FRAME_ALIGN, frame, len);
    usernet_input(g_un, mem + USERNET_FRAME_ALIGN, len, todo);
    free(mem);
    usernet_flush(g_un);
}

static inline void input(const uint8_t *frame, size_t len)
{
    input_todo(frame, len, &g_nothing_to_do);
}

#define INPUT(f)  input(f, sizeof(f))

static inline uint64_t delta(int c)
{
    return usernet_counter(g_un, c) - g_before[c];
}

/* 上一帧恰好因为 want 丢掉；want 是 -1 表示没有任何东西被丢 */
static inline void expect_drop(int want, const char *what)
{
    int c;

    for (c = 0; c < USERNET_NR_COUNTERS; c++)
        if (usernet_counter_is_drop(c))
            CHECK_U64(delta(c), c == want, "%s: %s", what, usernet_counter_name(c));
}

static inline void expect_dropped(int want, const char *what)
{
    expect_drop(want, what);
    CHECK_U64(g_nr_out, 0, "%s: frames sent", what);
}

static inline void expect_out(unsigned i, const uint8_t *want, size_t len, const char *what)
{
    size_t k;

    CHECK(i < g_nr_out, "%s: no output frame %u", what, i);
    if (i >= g_nr_out)
        return;
    CHECK_U64(g_out[i].len, len, "%s: length", what);
    for (k = 0; k < len && k < g_out[i].len && g_out[i].data[k] == want[k]; k++)
        ;
    CHECK(k >= len || k >= g_out[i].len, "%s: byte %zu is %02x, want %02x", what, k,
          g_out[i].data[k], want[k]);
}

#define EXPECT_ONE(f, what)                                                     \
    do {                                                                        \
        CHECK_U64(g_nr_out, 1, "%s: frames sent", what);                        \
        expect_out(0, f, sizeof(f), what);                                      \
        expect_drop(-1, what);                                                  \
    } while (0)

/* 上一帧交给了 host 的 socket，恰好一次，没有回应 guest */
static inline void expect_sent(struct in6_addr addr, uint16_t port, const void *data, size_t len,
                               const char *what)
{
    expect_drop(-1, what);
    CHECK_U64(g_nr_out, 0, "%s: frames sent", what);
    CHECK_U64(g_sent.nr, 1, "%s: datagrams", what);
    check_addr(g_sent.d.addr, addr, what);
    CHECK_U64(g_sent.d.port, port, "%s: port", what);
    CHECK_U64(g_sent.d.len, len, "%s: length", what);
    CHECK(g_sent.d.len == len && !memcmp(g_sent.data, data, len), "%s: content", what);
}

/* ------------------------------------------------------------------ */
/* 改帧                                                                */
/* ------------------------------------------------------------------ */

static uint8_t g_f[USERNET_LARGE_MAX + 1];
static size_t g_len;

static inline void base(const uint8_t *frame, size_t len)
{
    memcpy(g_f, frame, len);
    g_len = len;
}

#define BASE(f)  base(f, sizeof(f))

/* 和被测代码不同的写法：按大端读每个字，逐次折进位。返回还没有取反的和 */
static inline uint16_t ref_sum(uint32_t sum, const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        sum += i & 1 ? p[i] : (uint32_t)p[i] << 8;
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)sum;
}

static inline uint16_t ref_checksum(const uint8_t *p, size_t len)
{
    return (uint16_t)~ref_sum(0, p, len);
}

/* 一帧（IP 首部 20 字节）里 UDP 包的校验和，连同伪首部。校验和字段填好了的话，结果是 0 */
static inline uint16_t ref_udp_checksum(const uint8_t *f)
{
    size_t len = (size_t)(f[UDP_LEN] << 8 | f[UDP_LEN + 1]);

    return (uint16_t)~ref_sum(ref_sum(17 + (uint32_t)len, f + IP_SRC, 8), f + UDP_HDR, len);
}

static inline void put16(size_t off, uint16_t v)
{
    g_f[off] = (uint8_t)(v >> 8);
    g_f[off + 1] = (uint8_t)v;
}

static inline void fix_ip(void)
{
    put16(IP_CSUM, 0);
    put16(IP_CSUM, ref_checksum(g_f + IP_HDR, (g_f[IP_HDR] & 15) * 4u));
}

static inline void fix_icmp(size_t len)
{
    put16(ICMP_CSUM, 0);
    put16(ICMP_CSUM, ref_checksum(g_f + ICMP_HDR, len));
}

static inline void fix_udp(void)
{
    put16(UDP_CSUM, 0);
    put16(UDP_CSUM, ref_udp_checksum(g_f));
}

#endif /* USERNET_HARNESS_H */
