/* tests/unit/virtio_vsock_test.c — vsock 设备的协议：连接、流控、关闭、队列
 *
 * 链接真实的 virtio/vsock.c、vsock/conn.c 和 virtio 层，用例扮演 guest 的驱动，见
 * virtio_driver.h。host 后端是替身：每条流要读出来的字节由用例给出数量（内容是一个固定
 * 序列），写进去的字节记下来，还能写多少、报什么错都由用例指定。
 *
 * 判据取自 VirtIO 1.4 第 5.10 节：包头 44 字节的布局，op 和 shutdown 标志的取值，
 * peer_free = buf_alloc - (tx_cnt - fwd_cnt)，未知 type 必须回 RST，双向 SHUTDOWN 之后等
 * 对方的 RST、等不到时自己发 RST。包头的字段按偏移手工读写，不用头文件里的结构体。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include "iov.h"
#include "virtio/vsock.h"
#include "virtio_driver.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

int evl_del(struct event_loop *loop, int fd) { (void)loop; (void)fd; return VMM_OK; }

enum { REQUEST = 1, RESPONSE, RST, SHUTDOWN, RW, CREDIT_UPDATE, CREDIT_REQUEST };
#define RCV   1
#define SEND  2
#define CID   77
#define BUF   0x40000u      /* 设备报的 buf_alloc */
#define KIB4  4096u

/* ------------------------------------------------------------------ */
/* host 后端的替身                                                     */
/* ------------------------------------------------------------------ */

struct vsock_stream {
    struct vsock_conn *conn;
    uint32_t port;          /* guest 要连的端口 */
    uint32_t accepted;      /* accepted 回调给的端口 */
    /* host 发给 guest：还有多少字节，之后是 EAGAIN、EOF 还是错误 */
    uint32_t in_left, in_pos;
    bool     in_eof;
    int      in_err;
    /* guest 发给 host：还能写多少，收到了什么 */
    uint32_t room, out_pos;
    int      out_err;
    unsigned out_bad;       /* 内容不对的字节数 */
    bool     shut_rd, shut_wr, closed;
    uint32_t out_pos_at_shut;
};

#define MAX_STREAMS 600
static struct vsock_stream g_st[MAX_STREAMS];
static unsigned g_nr_st;
static bool g_refuse, g_listening, g_count_only;

/* 每个方向都发同一个序列，第 i 个字节由 i 决定，周期不是 2 的幂，错位一定看得出来 */
static uint8_t pattern(uint32_t i) { return (uint8_t)(i % 251); }

static struct vsock_stream *add_stream(void)
{
    struct vsock_stream *s = &g_st[g_nr_st++];

    if (g_nr_st > MAX_STREAMS)
        abort();
    memset(s, 0, sizeof(*s));
    s->room = UINT32_MAX;
    return s;
}

static struct vsock_stream *f_connect(void *host, uint32_t port, struct vsock_conn *c)
{
    struct vsock_stream *s;

    CHECK_PTR(host, g_st, "the back end's own argument");
    if (g_refuse)
        return NULL;
    s = add_stream();
    s->port = port;
    s->conn = c;
    return s;
}

static void f_accepted(struct vsock_stream *s, uint32_t host_port) { s->accepted = host_port; }

static ssize_t f_read(struct vsock_stream *s, const struct iovec *iov, int n)
{
    uint32_t done = 0;
    size_t j;
    int i;

    CHECK(!s->closed && !s->shut_rd, "read from a stream that is closed for reading");
    if (!s->in_left)
        return s->in_err ? -s->in_err : s->in_eof ? 0 : -EAGAIN;
    for (i = 0; i < n; i++)
        for (j = 0; j < iov[i].iov_len && s->in_left; j++) {
            if (g_count_only) {
                uint32_t k = iov[i].iov_len < s->in_left ? (uint32_t)iov[i].iov_len : s->in_left;

                s->in_left -= k;
                done += k;
                break;
            }
            ((uint8_t *)iov[i].iov_base)[j] = pattern(s->in_pos++);
            s->in_left--;
            done++;
        }
    return done;
}

static ssize_t f_write(struct vsock_stream *s, const struct iovec *iov, int n)
{
    uint32_t done = 0;
    size_t j;
    int i;

    CHECK(!s->closed && !s->shut_wr, "write to a stream that is closed for writing");
    if (s->out_err)
        return -s->out_err;
    if (g_count_only)
        return (ssize_t)iov_len(iov, n);
    for (i = 0; i < n; i++)
        for (j = 0; j < iov[i].iov_len && s->room; j++, s->room--, done++)
            s->out_bad += ((uint8_t *)iov[i].iov_base)[j] != pattern(s->out_pos++);
    return done ? (ssize_t)done : -EAGAIN;
}

static void f_shutdown(struct vsock_stream *s, int how)
{
    if (how == SHUT_RD)
        s->shut_rd = true;
    if (how == SHUT_WR) {
        CHECK(!s->shut_wr, "told once that no more data follows");
        s->shut_wr = true;
        s->out_pos_at_shut = s->out_pos;
    }
}

static void f_close(struct vsock_stream *s)
{
    CHECK(!s->closed, "closed once");
    s->closed = true;
}

static void f_listen(void *host, bool on) { (void)host; g_listening = on; }

static const struct vsock_host_ops g_ops = {
    .connect = f_connect, .accepted = f_accepted, .read = f_read, .write = f_write,
    .shutdown = f_shutdown, .close = f_close, .listen = f_listen,
};

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static struct virtio_vsock g_s;
#define MAX_RX 1024
static struct chain g_rx[MAX_RX];
static unsigned g_rx_posted, g_rx_seen;     /* 放进去的、已经看过的接收 buffer */
/* guest 在每个包里报的流控信息 */
static uint32_t g_alloc, g_fwd;

struct pkt {
    uint64_t src_cid, dst_cid;
    uint32_t src_port, dst_port, len;
    uint16_t type, op;
    uint32_t flags, buf_alloc, fwd_cnt;
} __attribute__((packed));

_Static_assert(sizeof(struct pkt) == 44, "header size in the specification");

static void run(void)
{
    while (drv_io_run())
        ;
}

static void post_rx(unsigned n, const char *spec)
{
    while (n--) {
        if (g_rx_posted == MAX_RX)
            abort();
        g_rx[g_rx_posted++] = drv_post(VSOCK_RXQ, spec);
    }
    drv_run(&g_s.vd, VSOCK_RXQ);
}

static void restart(unsigned rx_buffers)
{
    unsigned i;

    drv_start(&g_s.vd, 0);
    run();
    for (i = 0; i < g_nr_st; i++)
        CHECK(g_st[i].closed, "stream %u is closed by a device reset", i);
    g_nr_st = 0;
    g_refuse = g_count_only = false;
    g_rx_posted = g_rx_seen = 0;
    g_alloc = 0x100000;
    g_fwd = 0;
    if (rx_buffers)
        post_rx(rx_buffers, "i4096");
}

/* 只放不 kick。数据的内容接着流里已经发过的 pos 往后 */
static struct pkt post_tx(const char *spec, uint16_t op, uint32_t host_port, uint32_t guest_port,
                          uint32_t len, uint32_t flags, uint32_t pos)
{
    struct pkt p = {
        .src_cid = CID, .dst_cid = 2, .src_port = guest_port, .dst_port = host_port,
        .len = len, .type = 1, .op = op, .flags = flags, .buf_alloc = g_alloc, .fwd_cnt = g_fwd,
    };
    struct chain c = drv_post(VSOCK_TXQ, spec);
    uint32_t i;

    memcpy(c.out, &p, sizeof(p));
    for (i = 0; i < len && 44 + i < c.out_len; i++)
        c.out[44 + i] = pattern(pos + i);
    return p;
}

static void send_ctl(uint16_t op, uint32_t host_port, uint32_t guest_port, uint32_t flags)
{
    post_tx("o44", op, host_port, guest_port, 0, flags, 0);
    drv_run(&g_s.vd, VSOCK_TXQ);
}

/* 发 len 字节数据，每个包最多 60000 字节 */
static void send_data(uint32_t host_port, uint32_t guest_port, uint32_t pos, uint32_t len)
{
    while (len) {
        uint32_t n = len < 60000 ? len : 60000;
        char spec[32];

        snprintf(spec, sizeof(spec), "o44 o%u", n);
        post_tx(spec, RW, host_port, guest_port, n, 0, pos);
        pos += n;
        len -= n;
    }
    drv_run(&g_s.vd, VSOCK_TXQ);
}

/* 设备发来的下一个包；没有时 op 是 0。data 指向接收 buffer 里的数据 */
static struct pkt next_pkt(uint8_t **data)
{
    struct pkt p = { 0 };

    if (g_rx_seen == drv_used(VSOCK_RXQ))
        return p;
    memcpy(&p, g_rx[g_rx_seen].in, sizeof(p));
    if (data)
        *data = g_rx[g_rx_seen].in + sizeof(p);
    CHECK_U64(drv_used_len(VSOCK_RXQ, g_rx_seen), 44 + p.len, "used length");
    CHECK_U64(drv_written_after(&g_rx[g_rx_seen], 44 + p.len), 0, "nothing after the packet");
    CHECK_U64(p.src_cid, 2, "from the host");
    CHECK_U64(p.dst_cid, CID, "to this guest");
    CHECK_U64(p.type, 1, "stream");
    if (p.op != RST)
        CHECK_U64(p.buf_alloc, BUF, "buffer space in every packet");
    g_rx_seen++;
    return p;
}

static struct pkt expect(uint16_t op, uint32_t host_port, uint32_t guest_port)
{
    struct pkt p = next_pkt(NULL);

    CHECK_U64(p.op, op, "operation");
    if (op) {
        CHECK_U64(p.src_port, host_port, "host port");
        CHECK_U64(p.dst_port, guest_port, "guest port");
        if (op != SHUTDOWN)
            CHECK_U64(p.flags, 0, "flags");
    }
    return p;
}

static void expect_none(void)
{
    CHECK_U64(next_pkt(NULL).op, 0, "no further packet");
}

/* 收下连续的数据包，核对内容，返回总字节数。停在第一个别的包之前 */
static uint32_t receive(uint32_t pos)
{
    uint32_t total = 0, i, bad = 0;

    while (g_rx_seen < drv_used(VSOCK_RXQ)) {
        uint8_t *d;
        struct pkt p;

        memcpy(&p, g_rx[g_rx_seen].in, sizeof(p));
        if (p.op != RW)
            break;
        p = next_pkt(&d);
        for (i = 0; i < p.len; i++)
            bad += d[i] != pattern(pos + total + i);
        total += p.len;
    }
    CHECK_U64(bad, 0, "contents");
    return total;
}

static void ready(struct vsock_stream *s, bool r, bool w, bool hup)
{
    vsock_host_ready(s->conn, r, w, hup);
    run();
}

/* host 又写了 n 字节给 guest */
static void host_sends(struct vsock_stream *s, uint32_t n)
{
    s->in_left += n;
    ready(s, true, false, false);
}

/* guest 从 guest_port 连到 host 的 host_port */
static struct vsock_stream *guest_connects(uint32_t host_port, uint32_t guest_port)
{
    send_ctl(REQUEST, host_port, guest_port, 0);
    expect(RESPONSE, host_port, guest_port);
    return &g_st[g_nr_st - 1];
}

/* host 连到 guest 的 guest_port，REQUEST 里的 host 端口写到 *host_port */
static struct vsock_stream *host_asks(uint32_t guest_port, uint32_t *host_port)
{
    struct vsock_stream *s = add_stream();
    struct pkt p;

    s->conn = vsock_host_connect(&g_s.proto, s, guest_port);
    CHECK(s->conn, "a connection for the host");
    run();
    p = next_pkt(NULL);
    CHECK_U64(p.op, REQUEST, "operation");
    CHECK_U64(p.dst_port, guest_port, "guest port");
    *host_port = p.src_port;
    return s;
}

static struct pkt g_last;
static void expect_reset(struct vsock_stream *s, uint32_t host_port, uint32_t guest_port)
{
    g_last = expect(RST, host_port, guest_port);
    expect_none();
    CHECK(s->closed, "the host stream is closed");
}

/* 等到所有定时器都到期：前面的用例可能留下一个更早到期的，它响过之后设备要为后面的
 * 重新定时 */
static void wait_timer(void)
{
    struct pollfd p = { .fd = g_s.proto.timer_fd, .events = POLLIN };
    struct itimerspec left;
    unsigned fired = 0;

    while (timerfd_gettime(p.fd, &left) == 0 &&
           (left.it_value.tv_sec || left.it_value.tv_nsec || poll(&p, 1, 0) == 1)) {
        if (poll(&p, 1, 10000) != 1)
            break;
        fired++;
        run();
    }
    CHECK(fired, "a timer was running");
}

/* ------------------------------------------------------------------ */
/* 用例：建立连接和数据                                                 */
/* ------------------------------------------------------------------ */

static void case_identity(void)
{
    uint64_t cid = 0;

    T_CASE("device type, queues, features and config space");
    CHECK_U64(g_s.vd.device_id, 19, "device ID");
    CHECK_U64(g_s.vd.nr_queues, 3, "rx, tx, event");
    CHECK_U64(g_s.vd.dev_features & 0xffffff, 0, "streams only, which needs no feature");
    CHECK_U64(g_s.vd.config_len, 8, "config size");
    memcpy(&cid, g_s.vd.config, 8);
    CHECK_U64(cid, CID, "guest CID");
    CHECK(!g_listening, "host clients wait until the driver is ready");
    restart(0);
    CHECK(g_listening, "accepting host clients");
}

static void case_guest_connects(void)
{
    static const char *const shapes[] = { "o44 o10", "o54", "o1 o42 o1 o3 o7" };
    struct vsock_stream *s;
    uint32_t pos = 0;
    unsigned i;

    T_CASE("the guest connects and both sides send");
    restart(16);
    s = guest_connects(5000, 1234);
    expect_none();
    CHECK_U64(s->port, 5000, "port given to the back end");
    for (i = 0; i < 3; i++, pos += 10) {
        post_tx(shapes[i], RW, 5000, 1234, 10, 0, pos);
        drv_run(&g_s.vd, VSOCK_TXQ);
        CHECK_U64(s->out_pos, pos + 10, "%s: bytes for the host", shapes[i]);
        CHECK_U64(drv_used_len(VSOCK_TXQ, i + 1), 0, "nothing written to a tx chain");
    }
    CHECK_U64(s->out_bad, 0, "contents");
    expect_none();
    host_sends(s, 3);
    CHECK_U64(receive(0), 3, "short message");
    host_sends(s, 10000);
    CHECK_U64(receive(3), 10000, "message longer than a buffer");
    expect_none();
    CHECK_U64(g_s.proto.nr_conns, 1, "connections");
}

static void case_refused(void)
{
    T_CASE("nobody listens on the host");
    restart(4);
    g_refuse = true;
    send_ctl(REQUEST, 5000, 1234, 0);
    expect(RST, 5000, 1234);
    expect_none();
    CHECK_U64(g_s.proto.nr_conns, 0, "nothing left behind");
}

static void case_small_buffers(void)
{
    struct vsock_stream *s;

    T_CASE("receive buffers of odd shapes");
    restart(0);
    post_rx(1, "i1 i42 i1 i56");
    post_rx(3, "i20 i80");
    s = guest_connects(1, 2);
    host_sends(s, 200);
    CHECK_U64(receive(0), 3 * 56, "56 bytes fit after each header");
    post_rx(1, "i45");
    CHECK_U64(receive(168), 1, "one byte fits");
    post_rx(1, "i4096");
    CHECK_U64(receive(169), 31, "the rest");
}

static void case_host_connects(void)
{
    struct vsock_stream *a, *b;
    uint32_t pa, pb;

    T_CASE("the host connects");
    restart(16);
    a = host_asks(80, &pa);
    b = host_asks(80, &pb);
    CHECK(pa != pb, "each connection has its own host port");
    CHECK(pa >= 1u << 30 && pb >= 1u << 30, "ports above those that programs listen on");
    host_sends(a, 5);
    expect_none();
    CHECK_U64(a->accepted, 0, "not accepted yet");
    send_ctl(RESPONSE, pa, 80, 0);
    CHECK_U64(a->accepted, pa, "accepted, with its port");
    CHECK_U64(receive(0), 5, "data sent before the answer");
    send_data(pa, 80, 0, 100);
    CHECK_U64(a->out_pos, 100, "data from the guest");
    send_ctl(RST, pb, 80, 0);
    CHECK(b->closed, "refused by the guest");
    CHECK_U64(b->accepted, 0, "never accepted");
    CHECK(!a->closed, "the other connection stays");
    expect_none();
}

static void case_connect_timeout(void)
{
    struct vsock_stream *s;
    uint32_t p;

    T_CASE("the guest never answers a connect");
    restart(4);
    s = host_asks(80, &p);
    CHECK(!s->closed, "waiting");
    wait_timer();
    expect_reset(s, p, 80);
    CHECK_U64(g_s.proto.nr_conns, 0, "nothing left behind");
    s = host_asks(80, &p);
    send_ctl(RESPONSE, p, 80, 0);
    wait_timer();
    expect_none();
    CHECK(!s->closed, "an answer cancels the deadline");
}

static void case_two_deadlines(void)
{
    struct vsock_stream *first, *second;
    unsigned ms = g_s.proto.timeout_ms;
    uint32_t p1, p2;

    T_CASE("two connects time out one after the other");
    restart(4);
    first = host_asks(80, &p1);
    /* 期限差得远，机器再忙，定时器为第一条响的时候第二条也没有到期 */
    g_s.proto.timeout_ms = 15 * ms;
    second = host_asks(81, &p2);
    g_s.proto.timeout_ms = ms;
    wait_timer();
    expect(RST, p1, 80);
    expect_reset(second, p2, 81);
    CHECK(first->closed, "both are closed");
    CHECK_U64(g_s.proto.nr_conns, 0, "nothing left behind");
}

/* ------------------------------------------------------------------ */
/* 用例：流控                                                          */
/* ------------------------------------------------------------------ */

static void case_credit_to_guest(void)
{
    struct vsock_stream *s;

    T_CASE("never more than the guest has room for");
    restart(32);
    g_alloc = 5000;
    s = guest_connects(1, 2);
    host_sends(s, 12000);
    CHECK_U64(receive(0), 5000, "up to buf_alloc");
    expect(CREDIT_REQUEST, 1, 2);
    expect_none();
    ready(s, true, true, false);
    expect_none();
    CHECK_U64(s->in_left, 7000, "the rest stays in the host's socket");
    send_ctl(CREDIT_UPDATE, 1, 2, 0);
    expect_none();
    g_fwd = 1000;
    send_ctl(CREDIT_UPDATE, 1, 2, 0);
    CHECK_U64(receive(5000), 1000, "what the guest has consumed");
    expect(CREDIT_REQUEST, 1, 2);
    g_fwd = 6000;
    send_data(1, 2, 0, 1);
    CHECK_U64(receive(6000), 5000, "every packet carries credit");
    expect(CREDIT_REQUEST, 1, 2);
    /* 已发出的 5000 字节比新的 buf_alloc 多 */
    g_alloc = 3000;
    send_ctl(CREDIT_UPDATE, 1, 2, 0);
    expect_none();
    g_fwd = 11000;
    send_ctl(CREDIT_UPDATE, 1, 2, 0);
    CHECK_U64(receive(11000), 1000, "all of it");
    expect_none();
}

static void case_credit_from_guest(void)
{
    struct vsock_stream *s;
    struct pkt p;

    T_CASE("the host reads slowly");
    restart(32);
    s = guest_connects(1, 2);
    s->room = 1000;
    send_data(1, 2, 0, BUF);
    CHECK_U64(s->out_pos, 1000, "as much as the host takes");
    expect_none();
    s->room = 1000;
    ready(s, false, true, false);
    CHECK_U64(s->out_pos, 2000, "continues when the host reads");
    expect_none();
    s->room = BUF / 2;
    ready(s, false, true, false);
    p = expect(CREDIT_UPDATE, 1, 2);
    CHECK_U64(p.fwd_cnt, 2000 + BUF / 2, "bytes that left the buffer");
    expect_none();
    /* 缓冲在这里绕过末尾 */
    send_data(1, 2, BUF, 2000 + BUF / 2);
    CHECK(!s->closed, "exactly the credit");
    s->room = UINT32_MAX;
    ready(s, false, true, false);
    CHECK_U64(s->out_pos, BUF + 2000 + BUF / 2, "everything arrives");
    CHECK_U64(s->out_bad, 0, "in order");
    p = expect(CREDIT_UPDATE, 1, 2);
    CHECK_U64(p.fwd_cnt, BUF + 2000 + BUF / 2, "all consumed");
    expect_none();
}

static void case_order(void)
{
    struct vsock_stream *s;

    T_CASE("new data does not overtake buffered data");
    restart(8);
    s = guest_connects(1, 2);
    s->room = 1000;
    send_data(1, 2, 0, 1500);
    s->room = 10000;            /* 又能写了，但事件还没有到 */
    send_data(1, 2, 1500, 100);
    ready(s, false, true, false);
    CHECK_U64(s->out_pos, 1600, "all of it");
    CHECK_U64(s->out_bad, 0, "in order");
}

static void case_credit_exceeded(void)
{
    struct vsock_stream *s;

    T_CASE("the guest sends more than its credit");
    restart(8);
    s = guest_connects(1, 2);
    s->room = 0;
    send_data(1, 2, 0, BUF);
    expect_none();
    send_data(1, 2, BUF, 1);
    expect_reset(s, 1, 2);
}

static void case_credit_updates(void)
{
    struct vsock_stream *s;
    struct pkt p;

    T_CASE("when the guest is told about free space");
    restart(16);
    s = guest_connects(1, 2);
    send_data(1, 2, 0, BUF / 2);
    expect_none();
    send_data(1, 2, BUF / 2, 1);
    p = expect(CREDIT_UPDATE, 1, 2);
    CHECK_U64(p.fwd_cnt, BUF / 2 + 1, "more than half is unreported");
    send_data(1, 2, BUF / 2 + 1, 50000);
    host_sends(s, 1);
    memcpy(&p, g_rx[g_rx_seen].in, sizeof(p));
    CHECK_U64(p.fwd_cnt, BUF / 2 + 50001, "a data packet reports it too");
    CHECK_U64(receive(0), 1, "data");
    send_data(1, 2, BUF / 2 + 50001, BUF / 2);
    expect_none();
    send_ctl(CREDIT_REQUEST, 1, 2, 0);
    p = expect(CREDIT_UPDATE, 1, 2);
    CHECK_U64(p.fwd_cnt, BUF + 50001, "answer to a request");
    expect_none();
}

/* 计数是 32 位、自由回绕的。每个方向传 4 GiB 多一点，直接调用协议层，不经过队列 */
static void case_counters_wrap(void)
{
    static uint8_t buf[65536];
    struct iovec iov = { buf, sizeof(buf) };
    struct virtio_vsock_hdr h, tx;
    struct vsock_stream *s;
    uint64_t in = 0, out = 0;
    unsigned i, updates = 0;

    T_CASE("counters wrap after 4 GiB");
    restart(4);
    g_count_only = true;
    s = guest_connects(1, 2);
    memset(&tx, 0, sizeof(tx));
    tx.src_cid = CID; tx.dst_cid = 2; tx.src_port = 2; tx.dst_port = 1;
    tx.type = 1; tx.op = RW; tx.len = sizeof(buf); tx.buf_alloc = sizeof(buf);
    for (i = 0; i < 65540 && !s->closed; i++) {
        ssize_t n;

        tx.fwd_cnt = (uint32_t)in;
        vsock_guest_packet(&g_s.proto, &tx, &iov, 1);
        out += sizeof(buf);
        s->in_left = sizeof(buf);
        s->conn && !s->closed ? vsock_host_ready(s->conn, true, false, false) : (void)0;
        while (!s->closed && (n = vsock_next_packet(&g_s.proto, &h, &iov, 1)) >= 0) {
            in += (uint64_t)n;
            updates += h.op == CREDIT_UPDATE;
            if (h.op == RW && h.fwd_cnt != (uint32_t)out)
                CHECK_U64(h.fwd_cnt, (uint32_t)out, "fwd_cnt after %u packets", i);
        }
        if (in != out)
            break;
    }
    CHECK(!s->closed, "still connected");
    CHECK_U64(in, 65540ull * sizeof(buf), "to the guest");
    CHECK_U64(out, 65540ull * sizeof(buf), "to the host");
    CHECK_U64(updates, 0, "data packets carried all the credit");
}

/* ------------------------------------------------------------------ */
/* 用例：关闭                                                          */
/* ------------------------------------------------------------------ */

static void case_host_closes(void)
{
    struct vsock_stream *s;

    T_CASE("the host closes");
    restart(16);
    s = guest_connects(1, 2);
    s->in_left = 10;
    s->in_eof = true;
    ready(s, true, false, false);
    CHECK_U64(receive(0), 10, "data comes before the end");
    CHECK_U64(expect(SHUTDOWN, 1, 2).flags, SEND, "half closed: the host sends no more");
    expect_none();
    send_data(1, 2, 0, 20);
    CHECK_U64(s->out_pos, 20, "the guest still sends");
    ready(s, true, true, true);
    CHECK_U64(expect(SHUTDOWN, 1, 2).flags, SEND | RCV, "closed for good");
    expect_none();
    CHECK(!s->closed, "the address pair stays until the guest answers");
    send_ctl(RST, 1, 2, 0);
    CHECK(s->closed, "done");
    expect_none();
    wait_timer();
    expect_none();
}

static void case_close_timeout(void)
{
    struct vsock_stream *s;

    T_CASE("the guest never answers a shutdown");
    restart(16);
    s = guest_connects(1, 2);
    s->in_eof = true;
    ready(s, true, true, true);
    CHECK_U64(expect(SHUTDOWN, 1, 2).flags, SEND | RCV, "closed in one step");
    expect_none();
    wait_timer();
    expect_reset(s, 1, 2);
}

static void case_guest_closes(void)
{
    struct vsock_stream *s;

    T_CASE("the guest closes with data on its way");
    restart(16);
    s = guest_connects(1, 2);
    s->room = 0;
    send_data(1, 2, 0, 1000);
    send_ctl(SHUTDOWN, 1, 2, SEND);
    CHECK(!s->shut_wr, "the host does not see the end yet");
    s->room = 400;
    ready(s, false, true, false);
    CHECK(!s->shut_wr, "nor in the middle");
    s->room = 600;
    ready(s, false, true, false);
    CHECK(s->shut_wr, "end of data");
    CHECK_U64(s->out_pos_at_shut, 1000, "after the last byte");
    host_sends(s, 7);
    CHECK_U64(receive(0), 7, "the host still sends");
    send_ctl(SHUTDOWN, 1, 2, RCV);
    expect_reset(s, 1, 2);
    CHECK_U64(s->out_bad, 0, "contents");
}

static void case_lingering(void)
{
    struct vsock_stream *s, *again;

    T_CASE("the guest is gone, its data is not");
    restart(16);
    s = guest_connects(1, 2);
    s->room = 0;
    send_data(1, 2, 0, 1000);
    send_ctl(SHUTDOWN, 1, 2, SEND | RCV);
    expect(RST, 1, 2);
    CHECK(!s->closed, "data left to write");
    again = guest_connects(1, 2);
    send_data(1, 2, 0, 5);
    CHECK_U64(again->out_pos, 5, "the address pair is free at once");
    host_sends(s, 10);
    expect_none();
    send_ctl(RST, 1, 2, 0);
    CHECK(again->closed && !s->closed, "a reset is for the new connection");
    s->room = 1000;
    ready(s, false, true, false);
    CHECK_U64(s->out_pos, 1000, "all data written");
    CHECK(s->closed, "then closed");
    CHECK_U64(g_s.proto.nr_conns, 0, "nothing left behind");

    s = guest_connects(1, 2);
    s->room = 0;
    send_data(1, 2, 0, 1000);
    send_ctl(RST, 1, 2, 0);
    CHECK(!s->closed, "a reset keeps data already sent");
    s->out_err = EPIPE;
    ready(s, false, false, true);
    CHECK(s->closed, "the host does not want it");
    expect_none();
}

static void case_guest_stops_receiving(void)
{
    struct vsock_stream *s;

    T_CASE("the guest receives no more");
    restart(16);
    s = guest_connects(1, 2);
    send_ctl(SHUTDOWN, 1, 2, RCV);
    CHECK(s->shut_rd, "passed on to the host");
    s->in_left = 10;
    ready(s, true, false, false);
    expect_none();
    send_data(1, 2, 0, 10);
    CHECK_U64(s->out_pos, 10, "the guest still sends");
    ready(s, true, true, true);
    CHECK_U64(expect(SHUTDOWN, 1, 2).flags, SEND | RCV, "both directions are over");
}

static void case_host_stops_reading(void)
{
    struct vsock_stream *s;
    struct pkt p;

    T_CASE("the host reads no more");
    restart(16);
    s = guest_connects(1, 2);
    s->room = 100;
    send_data(1, 2, 0, 1000);
    s->out_err = EPIPE;
    ready(s, false, true, false);
    p = expect(SHUTDOWN, 1, 2);
    CHECK_U64(p.flags, RCV, "the guest learns it");
    CHECK_U64(p.fwd_cnt, 1000, "discarded data counts as consumed");
    s->out_err = 0;
    s->room = 0;
    send_data(1, 2, 1000, BUF);
    p = expect(CREDIT_UPDATE, 1, 2);
    CHECK(!s->closed && p.fwd_cnt > BUF / 2, "data still on its way does no harm");
    host_sends(s, 10);
    CHECK_U64(receive(0), 10, "the other direction works");
}

static void case_host_resets(void)
{
    struct vsock_stream *s;

    T_CASE("the host's socket fails");
    restart(16);
    s = guest_connects(1, 2);
    s->in_left = 10;
    s->in_err = ECONNRESET;
    ready(s, true, true, true);
    CHECK_U64(receive(0), 10, "data first");
    expect_reset(s, 1, 2);
}

/* ------------------------------------------------------------------ */
/* 用例：不该来的包                                                     */
/* ------------------------------------------------------------------ */

static void case_violations(void)
{
    static const struct { const char *what; bool from_host, send_shut; uint16_t op; } t[] = {
        { "REQUEST for a connection that exists", false, false, REQUEST },
        { "RESPONSE to nothing", false, false, RESPONSE },
        { "operation 0", false, false, 0 },
        { "operation 8", false, false, 8 },
        { "data after SHUTDOWN", false, true, RW },
        { "data before RESPONSE", true, false, RW },
        { "SHUTDOWN before RESPONSE", true, false, SHUTDOWN },
    };
    unsigned i;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct vsock_stream *s;
        uint32_t port = 1;

        T_CASE(t[i].what);
        restart(8);
        s = t[i].from_host ? host_asks(2, &port) : guest_connects(1, 2);
        if (t[i].send_shut)
            send_ctl(SHUTDOWN, port, 2, SEND);
        send_ctl(t[i].op, port, 2, 0);
        expect_reset(s, port, 2);
        CHECK_U64(g_s.proto.nr_conns, 0, "nothing left behind");
    }
}

/* 不属于任何连接的包 */
static void case_strays(void)
{
    struct { uint16_t op, type; uint64_t src, dst; bool answered; } t[] = {
        { RW, 1, CID, 2, true },        { SHUTDOWN, 1, CID, 2, true },
        { RESPONSE, 1, CID, 2, true },  { CREDIT_REQUEST, 1, CID, 2, true },
        { RST, 1, CID, 2, false },      { REQUEST, 1, CID, 1, true },
        { REQUEST, 1, CID, 9, true },   { RST, 1, CID, 9, false },
        { REQUEST, 2, CID, 2, true },   { REQUEST, 0xffff, CID, 2, true },
        { RST, 2, CID, 2, false },      { REQUEST, 1, CID + 1, 2, false },
        { REQUEST, 1, CID | 1ull << 32, 2, false },
    };
    unsigned i;

    T_CASE("packets that belong to no connection");
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct pkt p;
        uint8_t *at;

        restart(4);
        post_tx("o44", t[i].op, 5, 6, 0, 0, 0);
        /* 从描述符里找回 chain 的位置，改掉默认的地址和类型 */
        at = g_ram + *(uint64_t *)(g_ram + DRV_RING(VSOCK_TXQ, 0));
        memcpy(&p, at, sizeof(p));
        p.type = t[i].type;
        p.src_cid = t[i].src;
        p.dst_cid = t[i].dst;
        memcpy(at, &p, sizeof(p));
        drv_run(&g_s.vd, VSOCK_TXQ);
        CHECK_U64(drv_used(VSOCK_TXQ), 1, "packet %u is consumed", i);
        CHECK_U64(drv_used(VSOCK_RXQ), t[i].answered, "packet %u: answered or not", i);
        CHECK_U64(g_nr_st, 0, "packet %u reaches no host socket", i);
        if (!t[i].answered)
            continue;
        memcpy(&p, g_rx[0].in, sizeof(p));
        CHECK_U64(p.op, RST, "answer to packet %u", i);
        CHECK_U64(p.type, t[i].type, "type of the answer");
        CHECK_U64(p.src_cid, t[i].dst, "addresses are swapped");
        CHECK_U64(p.dst_cid, t[i].src, "addresses are swapped");
        CHECK_U64(p.src_port, 5, "ports are swapped");
        CHECK_U64(p.dst_port, 6, "ports are swapped");
    }
}

/* ------------------------------------------------------------------ */
/* 用例：队列和资源                                                     */
/* ------------------------------------------------------------------ */

static void case_tx_without_rx(void)
{
    unsigned i, bad = 0;

    T_CASE("transmit proceeds while there are no receive buffers");
    restart(0);
    for (i = 0; i < 300; i++) {
        post_tx("o44", RW, 1000 + i, 6, 0, 0, 0);
        if (i == 199)
            drv_run(&g_s.vd, VSOCK_TXQ);
    }
    drv_run(&g_s.vd, VSOCK_TXQ);
    CHECK_U64(drv_used(VSOCK_TXQ), 256, "until no further reply can be remembered");
    post_rx(10, "i4096");
    CHECK_U64(drv_used(VSOCK_TXQ), 266, "each reply sent makes room");
    post_rx(200, "i4096");
    CHECK_U64(drv_used(VSOCK_TXQ), 300, "all packets are consumed");
    post_rx(90, "i4096");
    for (i = 0; i < 300; i++) {
        struct pkt p = next_pkt(NULL);

        bad += p.op != RST || p.src_port != 1000 + i;
    }
    CHECK_U64(bad, 0, "one reset each, in order");
}

static void case_no_buffers(void)
{
    struct vsock_stream *s;

    T_CASE("host data waits for receive buffers");
    restart(1);
    s = guest_connects(1, 2);
    host_sends(s, 10000);
    CHECK_U64(s->in_left, 10000, "nothing is read without a buffer to read into");
    post_rx(1, "i4096");
    CHECK_U64(receive(0), KIB4 - 44, "one buffer");
    CHECK_U64(s->in_left, 10000 - KIB4 + 44, "one buffer's worth is read");
    post_rx(8, "i4096");
    CHECK_U64(receive(KIB4 - 44), 10000 - KIB4 + 44, "the rest");
    CHECK_U64(drv_used(VSOCK_RXQ), 4, "no buffer is used for nothing");
}

static void case_fair(void)
{
    struct vsock_stream *a, *b;
    unsigned i, turns = 0;
    uint32_t prev = 0;

    T_CASE("connections take turns");
    restart(2);
    a = guest_connects(1, 2);
    b = guest_connects(3, 4);
    host_sends(a, 100000);
    host_sends(b, 100000);
    post_rx(20, "i4096");
    for (i = 0; i < 20; i++) {
        struct pkt p = next_pkt(NULL);

        turns += p.op == RW && p.src_port != prev;
        prev = p.src_port;
    }
    CHECK_U64(turns, 20, "packets alternate");
}

static void case_limit(void)
{
    struct vsock_stream *extra;
    unsigned i, bad = 0;

    T_CASE("connection limit");
    restart(16);
    for (i = 0; i < 256; i++) {
        send_ctl(REQUEST, 5, 1000 + i, 0);
        bad += next_pkt(NULL).op != RESPONSE;
        post_rx(1, "i100");
    }
    CHECK_U64(bad, 0, "256 connections");
    send_ctl(REQUEST, 5, 999, 0);
    expect(RST, 5, 999);
    extra = add_stream();
    CHECK(!vsock_host_connect(&g_s.proto, extra, 80), "none left for the host either");
    extra->closed = true;
    send_ctl(SHUTDOWN, 5, 1007, SEND | RCV);
    expect(RST, 5, 1007);
    guest_connects(5, 999);
    CHECK_U64(g_s.proto.nr_conns, 256, "a closed connection makes room");
    restart(0);
    CHECK_U64(g_s.proto.nr_conns, 0, "none after a reset");
}

static void case_reset(void)
{
    struct vsock_stream *s;
    uint32_t p;

    T_CASE("device reset");
    restart(4);
    s = guest_connects(1, 2);
    guest_connects(3, 4);
    host_asks(80, &p);
    s->room = 0;
    send_data(1, 2, 0, 1000);
    g_refuse = true;
    post_rx(0, "");
    send_ctl(REQUEST, 7, 8, 0);
    send_ctl(REQUEST, 7, 9, 0);
    virtio_set_status(&g_s.vd, 0);
    CHECK(!g_listening, "host clients wait again");
    CHECK_U64(g_s.proto.nr_conns, 0, "no connection survives");
    restart(8);
    expect_none();
    s = guest_connects(1, 2);
    host_sends(s, 5);
    CHECK_U64(receive(0), 5, "works again, from the beginning");

    s->room = 0;
    send_data(1, 2, 0, 9);
    send_ctl(SHUTDOWN, 1, 2, SEND | RCV);
    virtio_set_status(&g_s.vd, 0);
    CHECK(!s->closed, "data of a connection the guest had closed is still written");
    s->room = 9;
    vsock_host_ready(s->conn, false, true, false);
    CHECK(s->closed, "and then it is closed");
}

static void case_malformed(void)
{
    static const struct { const char *what; unsigned qi; const char *spec; uint32_t len; } t[] = {
        { "a tx chain shorter than a header", VSOCK_TXQ, "o43", 0 },
        { "a tx chain shorter than hdr.len", VSOCK_TXQ, "o44 o9", 10 },
        { "a tx chain with a writable part", VSOCK_TXQ, "o44 i10", 0 },
        { "an rx chain with a readable part", VSOCK_RXQ, "o4 i4096", 0 },
        { "an rx chain with room for a header only", VSOCK_RXQ, "i44", 0 },
    };
    unsigned i;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct chain c;

        T_CASE(t[i].what);
        restart(0);
        if (t[i].qi == VSOCK_RXQ) {
            drv_post(VSOCK_RXQ, t[i].spec);
            send_ctl(RW, 1, 2, 0);
        } else {
            c = drv_post(VSOCK_TXQ, t[i].spec);
            memset(c.out, 0, c.out_len);
            if (c.out_len > 28)
                memcpy(c.out + 24, &t[i].len, 4);
            drv_run(&g_s.vd, VSOCK_TXQ);
        }
        CHECK(g_s.vd.status & DRV_NEEDS_RESET, "the device asks for a reset");
        CHECK_U64(drv_used(t[i].qi), 0, "the chain is not completed");
    }
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(30);
    g_s.proto.guest_cid = CID;
    g_s.proto.ops = &g_ops;
    g_s.proto.host = g_st;
    g_s.proto.vm = &g_vm;
    g_s.proto.timeout_ms = 20;
    if (virtio_vsock_init(&g_s, "vsock") != VMM_OK)
        return 2;
    drv_attach(&g_s.vd);
    case_identity();
    case_guest_connects();
    case_refused();
    case_small_buffers();
    case_host_connects();
    case_connect_timeout();
    case_two_deadlines();
    case_credit_to_guest();
    case_credit_from_guest();
    case_order();
    case_credit_exceeded();
    case_credit_updates();
    case_counters_wrap();
    case_host_closes();
    case_close_timeout();
    case_guest_closes();
    case_lingering();
    case_guest_stops_receiving();
    case_host_stops_reading();
    case_host_resets();
    case_violations();
    case_strays();
    case_tx_without_rx();
    case_no_buffers();
    case_fair();
    case_limit();
    case_reset();
    case_malformed();
    restart(0);
    vsock_destroy(&g_s.proto);
    return T_SUMMARY();
}
