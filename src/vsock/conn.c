/* src/vsock/conn.c — vsock 的连接、流控和关闭，见 include/vsock/conn.h
 *
 * 命名以 host 为准：to_guest 是 host 发给 guest 的方向（virtqueue 里叫 rx），to_host 是
 * guest 发给 host 的方向（叫 tx）。两个方向各有一套流控，字段含义对称：发出的一方数
 * sent，收下的一方数 fwd_cnt。
 */
#include <endian.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include "vmm.h"
#include "iov.h"
#include "io/event_loop.h"
#include "vsock/conn.h"

#define SHUT_BOTH      (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND)
/* host 发起的连接用的端口从这里往上数，避开程序会去监听的小号端口 */
#define FIRST_PORT     (1u << 30)

struct vsock_conn {
    struct vsock            *v;
    LIST_ENTRY(vsock_conn)   link;          /* 在 table 的一个桶里，或者在 lingering 里 */
    TAILQ_ENTRY(vsock_conn)  ready_link;
    bool                     in_ready;
    bool                     lingering;
    uint32_t                 host_port, guest_port;
    struct vsock_stream     *stream;

    bool                     established;   /* guest 已经接受，或者是 guest 发起的 */
    bool                     reset;         /* 下一个包发 RST，然后连接就没了 */
    /* 要发的控制包 */
    bool                     send_request, send_response, send_credit, ask_credit;
    /* 哪些方向已经关了，SHUTDOWN 的标志位，都以说话的一方为准：host_shut 的 SEND 是
     * host 不再发 */
    unsigned                 host_shut, host_shut_sent, guest_shut;
    uint64_t                 deadline_ms;   /* guest 最迟在这之前回应，0 表示没有在等 */

    struct {
        uint32_t sent;                      /* 已发出的字节数，自由回绕 */
        uint32_t buf_alloc, fwd_cnt;        /* guest 最近一次报的 */
        bool     asked;                     /* 没有额度，已经问过 guest */
        bool     readable;                  /* host 的流里可能有数据 */
    } to_guest;

    struct {
        uint32_t received;                  /* 收到的字节数，自由回绕 */
        uint32_t fwd_cnt;                   /* 其中已经写进 host 的流，或者已经丢弃 */
        uint32_t reported;                  /* 最近一次告诉 guest 的 fwd_cnt */
        bool     writable;                  /* host 的流里可能还写得下 */
        bool     discard;                   /* host 不再读，之后的数据收下就丢 */
        bool     shut;                      /* 已经告诉 host 不会再有数据 */
        /* 写不下的数据，环形，大小是 VSOCK_BUF_ALLOC，第一次用到时才分配。流控保证放
         * 得下：里面的字节都还没有计入 fwd_cnt */
        uint8_t *buf;
        uint32_t head, len;
    } to_host;
};

/* 发送方还能发多少。对方缩小 buf_alloc 之后，已经发出的可能比它多 */
static uint32_t credit(uint32_t buf_alloc, uint32_t sent, uint32_t fwd_cnt)
{
    uint32_t in_flight = sent - fwd_cnt;

    return in_flight < buf_alloc ? buf_alloc - in_flight : 0;
}

static uint32_t to_guest_credit(const struct vsock_conn *c)
{
    return credit(c->to_guest.buf_alloc, c->to_guest.sent, c->to_guest.fwd_cnt);
}

static uint64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* 每个包一行，-v 时可见 */
static void trace(const struct vsock *v, const char *who, const struct virtio_vsock_hdr *h)
{
    static const char *const ops[] = { "INVALID", "REQUEST", "RESPONSE", "RST", "SHUTDOWN", "RW",
                                       "CREDIT_UPDATE", "CREDIT_REQUEST" };
    uint16_t op = le16toh(h->op);

    vmm_dbg("%s: %s %u -> %u %s len %u flags %u buf_alloc %u fwd_cnt %u", v->name, who,
            le32toh(h->src_port), le32toh(h->dst_port),
            op < sizeof(ops) / sizeof(ops[0]) ? ops[op] : "UNKNOWN", le32toh(h->len),
            le32toh(h->flags), le32toh(h->buf_alloc), le32toh(h->fwd_cnt));
}

/* ------------------------------------------------------------------ */
/* 连接表                                                              */
/* ------------------------------------------------------------------ */

static struct vsock_conn_list *bucket(struct vsock *v, uint32_t host_port, uint32_t guest_port)
{
    return &v->table[(host_port ^ guest_port) % VSOCK_BUCKETS];
}

static struct vsock_conn *find(struct vsock *v, uint32_t host_port, uint32_t guest_port)
{
    struct vsock_conn *c;

    LIST_FOREACH(c, bucket(v, host_port, guest_port), link)
        if (c->host_port == host_port && c->guest_port == guest_port)
            return c;
    return NULL;
}

static struct vsock_conn *new_conn(struct vsock *v, uint32_t host_port, uint32_t guest_port)
{
    struct vsock_conn *c;

    if (v->nr_conns >= VSOCK_MAX_CONNS) {
        vmm_warn("%s: all %u connections are in use, refusing a new one", v->name,
                 VSOCK_MAX_CONNS);
        return NULL;
    }
    c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->v = v;
    c->host_port = host_port;
    c->guest_port = guest_port;
    /* 可能已经有数据、已经能写，第一次读写自会发现 */
    c->to_guest.readable = c->to_host.writable = true;
    LIST_INSERT_HEAD(bucket(v, host_port, guest_port), c, link);
    v->nr_conns++;
    return c;
}

/* 让出地址，不再给 guest 发包 */
static void detach(struct vsock_conn *c)
{
    LIST_REMOVE(c, link);
    if (c->in_ready)
        TAILQ_REMOVE(&c->v->ready, c, ready_link);
    c->in_ready = false;
}

static void free_conn(struct vsock_conn *c)
{
    if (c->stream)
        c->v->ops->close(c->stream);
    c->v->nr_conns--;
    free(c->to_host.buf);
    free(c);
}

static void destroy(struct vsock_conn *c)
{
    detach(c);
    free_conn(c);
}

/* ------------------------------------------------------------------ */
/* 调度：哪些连接有包要发给 guest                                       */
/* ------------------------------------------------------------------ */

static bool wants_to_read(const struct vsock_conn *c)
{
    return c->established && c->to_guest.readable &&
           !(c->host_shut & VIRTIO_VSOCK_SHUTDOWN_SEND) &&
           !(c->guest_shut & VIRTIO_VSOCK_SHUTDOWN_RCV);
}

/* 不等 guest 用完额度才告诉它又有了多少：剩一半时说，它就能一直发下去。也不每写一次就
 * 说一次，那样每个数据包都要配一个只有头的包 */
static bool credit_is_stale(const struct vsock_conn *c)
{
    return c->to_host.fwd_cnt - c->to_host.reported > VSOCK_BUF_ALLOC / 2;
}

static bool has_packet(const struct vsock_conn *c)
{
    if (c->reset || c->send_request || c->send_response || c->send_credit || c->ask_credit)
        return true;
    if (!c->established)
        return false;
    return (wants_to_read(c) && to_guest_credit(c)) || (c->host_shut & ~c->host_shut_sent) ||
           credit_is_stale(c);
}

/* 连接的状态变过之后调用 */
static void update(struct vsock_conn *c)
{
    struct vsock *v = c->v;
    bool idle;

    /* host 不收、guest 也不收：host 还想不想发已经没有意义，两个方向都结束了 */
    if ((c->host_shut & c->guest_shut) & VIRTIO_VSOCK_SHUTDOWN_RCV)
        c->host_shut |= VIRTIO_VSOCK_SHUTDOWN_SEND;
    /* guest 取走数据之后会不会主动报新的额度，规范没有要求，所以用完时问一次 */
    if (wants_to_read(c) && !to_guest_credit(c) && !c->to_guest.asked)
        c->to_guest.asked = c->ask_credit = true;
    if (c->in_ready || !has_packet(c))
        return;
    idle = !vsock_has_packet(v);
    TAILQ_INSERT_TAIL(&v->ready, c, ready_link);
    c->in_ready = true;
    if (idle)
        v->wake(v->opaque);
}

/* 从现在起等 guest 的回应 */
static void arm_deadline(struct vsock_conn *c)
{
    struct vsock *v = c->v;
    unsigned ms = v->timeout_ms ? v->timeout_ms : VSOCK_TIMEOUT_MS;
    struct itimerspec cur, ts = {
        .it_value = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 },
    };

    c->deadline_ms = now_ms() + ms;
    /* 等的时间都一样长，已经在走的定时器一定先到期 */
    if (timerfd_gettime(v->timer_fd, &cur) == 0 &&
        (cur.it_value.tv_sec || cur.it_value.tv_nsec))
        return;
    if (timerfd_settime(v->timer_fd, 0, &ts, NULL) != 0)
        vmm_warn("%s: timerfd_settime: %s", v->name, strerror(errno));
}

static void on_timer(void *opaque, int fd, uint32_t events)
{
    struct vsock *v = opaque;
    struct vsock_conn *c;
    uint64_t n, now, next = 0;
    unsigned i;

    (void)events;
    if (read(fd, &n, sizeof(n)) != sizeof(n))
        return;
    pthread_mutex_lock(&v->vm->io_lock);
    now = now_ms();
    for (i = 0; i < VSOCK_BUCKETS; i++)
        LIST_FOREACH(c, &v->table[i], link) {
            if (!c->deadline_ms)
                continue;
            if (c->deadline_ms > now) {
                next = !next || c->deadline_ms < next ? c->deadline_ms : next;
                continue;
            }
            vmm_dbg("%s: guest port %u did not answer in time", v->name, c->guest_port);
            c->deadline_ms = 0;
            c->reset = true;
            v->stats.timeouts++;
            update(c);
        }
    if (next) {
        struct itimerspec ts = {
            .it_value = { .tv_sec = (time_t)((next - now) / 1000),
                          .tv_nsec = (long)((next - now) % 1000) * 1000000 },
        };

        timerfd_settime(v->timer_fd, 0, &ts, NULL);
    }
    pthread_mutex_unlock(&v->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* guest → host 的数据                                                 */
/* ------------------------------------------------------------------ */

/* host 的流写不进去了，永远不会再能写。缓冲里的和之后来的数据都丢掉，但照样计入
 * fwd_cnt：guest 不能因此卡在没有额度上，它从 SHUTDOWN 得知对方不收了 */
static void stop_writing(struct vsock_conn *c, int err)
{
    vmm_dbg("%s: host port %u: write: %s", c->v->name, c->host_port, strerror(err));
    c->to_host.discard = true;
    c->to_host.len = 0;
    c->to_host.fwd_cnt = c->to_host.received;
    c->host_shut |= VIRTIO_VSOCK_SHUTDOWN_RCV;
}

/* 返回写出的字节数，写不了时是 0 */
static uint32_t write_host(struct vsock_conn *c, const struct iovec *iov, int n)
{
    ssize_t r = c->v->ops->write(c->stream, iov, n);

    if (r == -EAGAIN) {
        c->to_host.writable = false;
        return 0;
    }
    if (r < 0) {
        stop_writing(c, (int)-r);
        return 0;
    }
    c->to_host.fwd_cnt += (uint32_t)r;
    c->v->stats.to_host_bytes += (uint64_t)r;
    return (uint32_t)r;
}

/* 缓冲里从 off 处开始的 len 字节，绕过末尾时是两段 */
static int ring_iov(struct vsock_conn *c, uint32_t off, uint32_t len, struct iovec iov[2])
{
    uint32_t pos = (c->to_host.head + off) % VSOCK_BUF_ALLOC;
    uint32_t first = VSOCK_BUF_ALLOC - pos < len ? VSOCK_BUF_ALLOC - pos : len;

    iov[0] = (struct iovec){ c->to_host.buf + pos, first };
    iov[1] = (struct iovec){ c->to_host.buf, len - first };
    return len > first ? 2 : 1;
}

/* 把缓冲写给 host。写完之后，guest 说过不再发送的话，host 也该看到 EOF 了 */
static void flush(struct vsock_conn *c)
{
    struct iovec iov[2];

    while (c->to_host.len && c->to_host.writable) {
        int n = ring_iov(c, 0, c->to_host.len, iov);
        uint32_t w = write_host(c, iov, n);

        if (!w)
            break;              /* 写不下了，或者 stop_writing 已经清空了缓冲 */
        c->to_host.head = (c->to_host.head + w) % VSOCK_BUF_ALLOC;
        c->to_host.len -= w;
    }
    if (!c->to_host.len && !c->to_host.shut &&
        (c->guest_shut & VIRTIO_VSOCK_SHUTDOWN_SEND)) {
        c->to_host.shut = true;
        c->v->ops->shutdown(c->stream, SHUT_WR);
    }
}

/* 收下 guest 发来的 len 字节。返回 false 表示 guest 发得比额度多，或者内存不够 */
static bool take_data(struct vsock_conn *c, const struct iovec *iov, int n, uint32_t len)
{
    struct iovec to[2];
    uint32_t done = 0;
    int i, parts;

    if (len > credit(VSOCK_BUF_ALLOC, c->to_host.received, c->to_host.fwd_cnt)) {
        vmm_guest_warn("%s: guest port %u sent %u bytes without credit for them", c->v->name,
                       c->guest_port, len);
        return false;
    }
    c->to_host.received += len;
    if (c->to_host.discard) {
        c->to_host.fwd_cnt = c->to_host.received;
        return true;
    }
    /* 前面没有数据在等时直接从 guest 内存写给 host */
    if (len && !c->to_host.len && c->to_host.writable)
        done = write_host(c, iov, n);
    if (done == len || c->to_host.discard)
        return true;
    if (!c->to_host.buf)
        c->to_host.buf = malloc(VSOCK_BUF_ALLOC);
    if (!c->to_host.buf)
        return false;
    parts = ring_iov(c, c->to_host.len, len - done, to);
    c->to_host.len += len - done;
    for (i = 0; i < parts; i++)
        done += (uint32_t)iov_read(iov, n, done, to[i].iov_base, to[i].iov_len);
    return true;
}

/* ------------------------------------------------------------------ */
/* guest 发来的包                                                      */
/* ------------------------------------------------------------------ */

/* 不属于任何连接的 RST，地址是收到的那个包反过来 */
static void queue_rst(struct vsock *v, const struct virtio_vsock_hdr *h)
{
    struct virtio_vsock_hdr *r = &v->rst[(v->rst_head + v->rst_len) % VSOCK_RST_FIFO];
    bool idle = !vsock_has_packet(v);

    *r = (struct virtio_vsock_hdr){
        .src_cid = h->dst_cid, .dst_cid = h->src_cid,
        .src_port = h->dst_port, .dst_port = h->src_port,
        .type = h->type, .op = htole16(VIRTIO_VSOCK_OP_RST),
    };
    v->rst_len++;
    if (idle)
        v->wake(v->opaque);
}

static bool connect_to_host(struct vsock *v, uint32_t host_port, uint32_t guest_port,
                            const struct virtio_vsock_hdr *h)
{
    struct vsock_conn *c = new_conn(v, host_port, guest_port);

    if (!c)
        return false;
    c->stream = v->ops->connect(v->host, host_port, c);
    if (!c->stream) {
        destroy(c);
        return false;
    }
    c->established = c->send_response = true;
    c->to_guest.buf_alloc = le32toh(h->buf_alloc);
    c->to_guest.fwd_cnt = le32toh(h->fwd_cnt);
    v->stats.from_guest++;
    update(c);
    return true;
}

/* guest 已经放手，它不会再发，也不会再收。只剩缓冲里的数据要写完 */
static void guest_left(struct vsock_conn *c)
{
    if (!c->to_host.len) {
        destroy(c);
        return;
    }
    detach(c);
    c->lingering = true;
    LIST_INSERT_HEAD(&c->v->lingering, c, link);
}

/* 除 RST 以外的一个包。返回 false 表示 guest 违反了协议，连接只能断开 */
static bool conn_packet(struct vsock_conn *c, const struct virtio_vsock_hdr *h,
                        const struct iovec *iov, int n)
{
    switch (le16toh(h->op)) {
    case VIRTIO_VSOCK_OP_RESPONSE:
        if (c->established)
            return false;
        c->established = true;
        c->deadline_ms = 0;
        c->v->ops->accepted(c->stream, c->host_port);
        return true;
    case VIRTIO_VSOCK_OP_RW:
        return c->established && !(c->guest_shut & VIRTIO_VSOCK_SHUTDOWN_SEND) &&
               take_data(c, iov, n, le32toh(h->len));
    case VIRTIO_VSOCK_OP_SHUTDOWN:
        if (!c->established)
            return false;
        c->guest_shut |= le32toh(h->flags) & SHUT_BOTH;
        if (c->guest_shut & VIRTIO_VSOCK_SHUTDOWN_RCV)
            c->v->ops->shutdown(c->stream, SHUT_RD);
        return true;
    case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
        return true;
    case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
        c->send_credit = true;
        return true;
    default:
        return false;
    }
}

bool vsock_can_accept_packet(const struct vsock *v)
{
    return v->rst_len < VSOCK_RST_FIFO;
}

void vsock_guest_packet(struct vsock *v, const struct virtio_vsock_hdr *h,
                        const struct iovec *iov, int n)
{
    uint32_t host_port = le32toh(h->dst_port), guest_port = le32toh(h->src_port);
    uint16_t op = le16toh(h->op);
    struct vsock_conn *c;

    trace(v, "guest", h);
    if (le64toh(h->src_cid) != v->guest_cid) {
        /* 回 RST 也到不了它冒充的那一方 */
        vmm_guest_warn("%s: packet from CID %llu, which is not this guest", v->name,
                       (unsigned long long)le64toh(h->src_cid));
        return;
    }
    if (le64toh(h->dst_cid) != VSOCK_CID_HOST || le16toh(h->type) != VIRTIO_VSOCK_TYPE_STREAM) {
        if (op != VIRTIO_VSOCK_OP_RST)
            queue_rst(v, h);
        return;
    }
    c = find(v, host_port, guest_port);
    if (!c) {
        if (op == VIRTIO_VSOCK_OP_REQUEST && connect_to_host(v, host_port, guest_port, h))
            return;
        v->stats.refused += op == VIRTIO_VSOCK_OP_REQUEST;
        if (op != VIRTIO_VSOCK_OP_RST)
            queue_rst(v, h);
        return;
    }
    if (op == VIRTIO_VSOCK_OP_RST) {
        guest_left(c);
        return;
    }
    c->to_guest.buf_alloc = le32toh(h->buf_alloc);
    c->to_guest.fwd_cnt = le32toh(h->fwd_cnt);
    if (to_guest_credit(c))
        c->to_guest.asked = false;
    if (!conn_packet(c, h, iov, n)) {
        vmm_guest_warn("%s: guest port %u: unexpected packet, op %u, connection reset", v->name,
                       guest_port, op);
        queue_rst(v, h);
        destroy(c);
        return;
    }
    flush(c);
    if (c->guest_shut == SHUT_BOTH) {
        queue_rst(v, h);
        guest_left(c);
        return;
    }
    update(c);
}

/* ------------------------------------------------------------------ */
/* 发给 guest 的包                                                     */
/* ------------------------------------------------------------------ */

bool vsock_has_packet(const struct vsock *v)
{
    return v->rst_len || !TAILQ_EMPTY(&v->ready);
}

/* 从 host 的流读一段，不超过 guest 给的额度。返回字节数，没有读到时是 0，原因已经记在
 * c 里 */
static uint32_t read_host(struct vsock_conn *c, const struct iovec *iov, int n)
{
    struct iovec part[VSOCK_MAX_SEGS];
    ssize_t r;

    n = iov_slice(part, iov, n, 0, to_guest_credit(c));
    r = c->v->ops->read(c->stream, part, n);
    if (r > 0) {
        c->to_guest.sent += (uint32_t)r;
        c->v->stats.to_guest_bytes += (uint64_t)r;
        return (uint32_t)r;
    }
    if (r == 0)
        c->host_shut |= VIRTIO_VSOCK_SHUTDOWN_SEND;
    else if (r == -EAGAIN)
        c->to_guest.readable = false;
    else
        c->reset = true;
    return 0;
}

/* 选出 c 的下一个包，返回它的 op，没有时返回 VIRTIO_VSOCK_OP_INVALID。数据排在 SHUTDOWN
 * 前面：说了不再发送之后就不能再发 */
static uint16_t next_op(struct vsock_conn *c, const struct iovec *iov, int n, uint32_t *len)
{
    if (c->reset)
        return VIRTIO_VSOCK_OP_RST;
    if (c->send_request) {
        c->send_request = false;
        return VIRTIO_VSOCK_OP_REQUEST;
    }
    if (c->send_response) {
        c->send_response = false;
        return VIRTIO_VSOCK_OP_RESPONSE;
    }
    if (wants_to_read(c) && to_guest_credit(c)) {
        *len = read_host(c, iov, n);
        if (*len)
            return VIRTIO_VSOCK_OP_RW;
        if (c->reset)
            return VIRTIO_VSOCK_OP_RST;
    }
    if (c->host_shut & ~c->host_shut_sent) {
        c->host_shut_sent = c->host_shut;
        if (c->host_shut == SHUT_BOTH)
            arm_deadline(c);
        return VIRTIO_VSOCK_OP_SHUTDOWN;
    }
    if (c->ask_credit) {
        c->ask_credit = false;
        return VIRTIO_VSOCK_OP_CREDIT_REQUEST;
    }
    if (c->send_credit || credit_is_stale(c)) {
        c->send_credit = false;
        return VIRTIO_VSOCK_OP_CREDIT_UPDATE;
    }
    return VIRTIO_VSOCK_OP_INVALID;
}

static void fill_header(struct vsock_conn *c, struct virtio_vsock_hdr *h, uint16_t op,
                        uint32_t len)
{
    *h = (struct virtio_vsock_hdr){
        .src_cid = htole64(VSOCK_CID_HOST), .dst_cid = htole64(c->v->guest_cid),
        .src_port = htole32(c->host_port), .dst_port = htole32(c->guest_port),
        .len = htole32(len),
        .type = htole16(VIRTIO_VSOCK_TYPE_STREAM), .op = htole16(op),
        .flags = htole32(op == VIRTIO_VSOCK_OP_SHUTDOWN ? c->host_shut_sent : 0),
        .buf_alloc = htole32(VSOCK_BUF_ALLOC), .fwd_cnt = htole32(c->to_host.fwd_cnt),
    };
    c->to_host.reported = c->to_host.fwd_cnt;
}

ssize_t vsock_next_packet(struct vsock *v, struct virtio_vsock_hdr *h,
                          const struct iovec *iov, int n)
{
    struct vsock_conn *c;

    /* 没有连接的 RST 先发：同一对地址可能已经有了新连接，它的 RESPONSE 必须在后面 */
    if (v->rst_len) {
        *h = v->rst[v->rst_head];
        v->rst_head = (v->rst_head + 1) % VSOCK_RST_FIFO;
        v->rst_len--;
        v->stats.rst_sent++;
        trace(v, "host", h);
        return 0;
    }
    while ((c = TAILQ_FIRST(&v->ready))) {
        uint32_t len = 0;
        uint16_t op = next_op(c, iov, n, &len);

        /* 还有包要发的话由 update 排到末尾，每条连接一次只发一个包 */
        TAILQ_REMOVE(&v->ready, c, ready_link);
        c->in_ready = false;
        if (op == VIRTIO_VSOCK_OP_INVALID)
            continue;
        fill_header(c, h, op, len);
        trace(v, "host", h);
        if (op == VIRTIO_VSOCK_OP_RST) {
            v->stats.rst_sent++;
            destroy(c);
        } else {
            update(c);
        }
        return len;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* host 一侧                                                           */
/* ------------------------------------------------------------------ */

struct vsock_conn *vsock_host_connect(struct vsock *v, struct vsock_stream *s,
                                      uint32_t guest_port)
{
    struct vsock_conn *c;

    do
        v->next_port = v->next_port < FIRST_PORT ? FIRST_PORT : v->next_port + 1;
    while (find(v, v->next_port, guest_port));
    c = new_conn(v, v->next_port, guest_port);
    if (!c)
        return NULL;
    c->stream = s;
    c->send_request = true;
    v->stats.from_host++;
    arm_deadline(c);
    update(c);
    return c;
}

void vsock_host_ready(struct vsock_conn *c, bool readable, bool writable, bool hangup)
{
    c->to_guest.readable |= readable;
    /* 对端整个关闭之后，写一次就会得到错误，缓冲里的数据不会一直等下去 */
    c->to_host.writable |= writable || hangup;
    if (hangup)
        c->host_shut |= VIRTIO_VSOCK_SHUTDOWN_RCV;
    flush(c);
    if (c->lingering) {
        if (!c->to_host.len) {
            LIST_REMOVE(c, link);
            free_conn(c);
        }
        return;
    }
    update(c);
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

int vsock_init(struct vsock *v)
{
    unsigned i;

    for (i = 0; i < VSOCK_BUCKETS; i++)
        LIST_INIT(&v->table[i]);
    TAILQ_INIT(&v->ready);
    LIST_INIT(&v->lingering);
    v->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (v->timer_fd < 0) {
        vmm_err("%s: timerfd_create: %s", v->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    return evl_add(v->loop, v->timer_fd, EPOLLIN, on_timer, v);
}

void vsock_start(struct vsock *v)
{
    v->ops->listen(v->host, true);
}

static void destroy_all(struct vsock_conn_list *list)
{
    struct vsock_conn *c;

    while ((c = LIST_FIRST(list)))
        destroy(c);
}

void vsock_stop(struct vsock *v)
{
    unsigned i;

    v->ops->listen(v->host, false);
    for (i = 0; i < VSOCK_BUCKETS; i++)
        destroy_all(&v->table[i]);
    v->rst_head = v->rst_len = 0;
}

void vsock_destroy(struct vsock *v)
{
    unsigned i;

    for (i = 0; i < VSOCK_BUCKETS; i++)
        destroy_all(&v->table[i]);
    destroy_all(&v->lingering);
    evl_del(v->loop, v->timer_fd);
    close(v->timer_fd);
    v->timer_fd = -1;
}

static void report_conn(const struct vsock_conn *c, FILE *f)
{
    fprintf(f, "  guest port %u host port %u %s: to guest %u credit %u, to host %u buffered %u\n",
            c->guest_port, c->host_port,
            c->lingering ? "lingering" : !c->established ? "connecting" :
            c->host_shut || c->guest_shut ? "closing" : "established",
            c->to_guest.sent, to_guest_credit(c), c->to_host.received, c->to_host.len);
}

void vsock_report(struct vsock *v, FILE *f)
{
    struct vsock_conn *c;
    unsigned i;

    fprintf(f, "%s: guest-cid %u, connections %u, accepted from guest %llu, from host %llu, "
            "refused %llu, resets sent %llu, timeouts %llu, bytes to guest %llu, "
            "to host %llu\n", v->name, v->guest_cid, v->nr_conns,
            (unsigned long long)v->stats.from_guest, (unsigned long long)v->stats.from_host,
            (unsigned long long)v->stats.refused, (unsigned long long)v->stats.rst_sent,
            (unsigned long long)v->stats.timeouts, (unsigned long long)v->stats.to_guest_bytes,
            (unsigned long long)v->stats.to_host_bytes);
    for (i = 0; i < VSOCK_BUCKETS; i++)
        LIST_FOREACH(c, &v->table[i], link)
            report_conn(c, f);
    LIST_FOREACH(c, &v->lingering, link)
        report_conn(c, f);
}
