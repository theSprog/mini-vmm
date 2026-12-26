/* src/net/stream.c — --netdev stream：帧经一条字节流交给另一个进程
 *
 * 格式和命令行都与 QEMU 的 -netdev stream 相同（net/frame_reader.h），对方可以是 passt、QEMU 或者
 * 另一个本 VMM。协议里没有地方放 virtio 网络头，所以没有 offload。
 *
 *   guest → netdev_send → [网线] → tx 缓冲 → 连接
 *   guest ← rx_read_batch ← [网线] ← frame_reader ← 连接
 *
 * 两个方向各有一块缓冲，下一段装不下时就不再读上一段：连接写不动时不读网线，网线写不动时不读
 * 连接。来不及收的一方因此总能让发送的一方慢下来，经过这里的帧不会丢。
 *
 * 没有连接时反过来，要一直读网线并丢掉读到的帧：网线满了的话 guest 就发不出去了，而那些帧等到重新
 * 连上时也已经过时。guest 看到的和对方关了机一样，网卡本身一直正常。
 *
 * 全部状态只在一个 I/O 线程上访问。
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include "vmm.h"
#include "opts.h"
#include "unix_listen.h"
#include "io/event_loop.h"
#include "net/frame_reader.h"
#include "net/netdev_impl.h"
#include "net/sock_addr.h"
#include "net/wire.h"

#define TX_BUF  FRAME_READER_BUF

/* 登记在事件循环里的一个 fd */
struct watch {
    int      fd;                    /* 没有时是 -1 */
    uint32_t events;                /* 现在关心的 */
};

struct netdev_stream {
    /* 选项 */
    struct sock_addr addr;
    bool     server;
    unsigned reconnect_ms;          /* 0 表示断开之后不再连 */

    const char *id;
    struct event_loop *loop;
    size_t   hdr_len;               /* 每帧前面 virtio 网络头的长度，没有时是 0 */
    struct watch wire;              /* 网线后端这一端 */
    struct watch conn;              /* 和对方的连接 */
    bool     connecting;            /* conn 还没有连上 */
    int      listen_fd;             /* server 时；有连接的时候不接受下一个 */
    bool     created;               /* unix 的 path 是自己建的，关闭时删除 */
    int      timer_fd;              /* 到时候再连一次 */

    bool     rx_blocked;            /* rx 最前面的一帧网线装不下 */
    size_t   tx_start, tx_end;      /* 等着写进连接的是 tx[tx_start, tx_end) */
    uint64_t discarded;             /* 没有连接时 guest 发来的帧 */
    struct frame_reader rx;
    uint8_t  tx[TX_BUF];
};

static const char *const stream_props[] = { NETDEV_COMMON_PROPS, SOCK_ADDR_PROPS("addr."),
                                            "server", "reconnect-ms", NULL };

static int stream_parse(struct netdev *nd, const struct opts *o)
{
    struct netdev_stream *s = nd->priv;

    s->wire.fd = s->conn.fd = s->listen_fd = s->timer_fd = -1;
    if (sock_addr_parse(o, "addr.", &s->addr) != VMM_OK ||
        opts_get_bool(o, "server", false, &s->server) != VMM_OK ||
        opts_get_uint(o, "reconnect-ms", 0, 3600 * 1000, 0, &s->reconnect_ms) != VMM_OK)
        return VMM_ERR_INVAL;
    if (s->server && opts_get(o, "reconnect-ms")) {
        vmm_err("--netdev %s: reconnect-ms= is for the side that connects, a server always waits "
                "for the next client", nd->arg);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static void watch_set(struct netdev_stream *s, struct watch *w, uint32_t events)
{
    if (w->fd < 0 || w->events == events)
        return;
    if (evl_mod(s->loop, w->fd, events) == VMM_OK)
        w->events = events;
}

/* 每次处理完一批之后，按两块缓冲的情况决定接下来等什么。不读连接的时候也要知道对方走了：TCP 的正常
 * 关闭只关掉一个方向，报上来的是 EPOLLRDHUP，不像挂断那样不关心也会报 */
static void update_events(struct netdev_stream *s)
{
    const bool tx_pending = s->tx_start != s->tx_end;

    watch_set(s, &s->wire, (tx_pending ? 0 : EPOLLIN) | (s->rx_blocked ? EPOLLOUT : 0));
    if (!s->connecting)
        watch_set(s, &s->conn,
                  (s->rx_blocked ? EPOLLRDHUP : EPOLLIN) | (tx_pending ? EPOLLOUT : 0));
}

/* ------------------------------------------------------------------ */
/* 连接的建立与断开                                                    */
/* ------------------------------------------------------------------ */

static void arm_timer(struct netdev_stream *s)
{
    struct itimerspec ts = { .it_value = { s->reconnect_ms / 1000,
                                           (long)(s->reconnect_ms % 1000) * 1000000 } };

    if (s->reconnect_ms && timerfd_settime(s->timer_fd, 0, &ts, NULL) < 0)
        vmm_err("netdev %s: timerfd_settime: %s", s->id, strerror(errno));
}

static void close_conn(struct netdev_stream *s)
{
    evl_del(s->loop, s->conn.fd);
    close(s->conn.fd);
    s->conn.fd = -1;
    s->connecting = false;
}

/* 收了一半和发了一半的帧都没有用了：新的连接从一帧的开头说起。网线里等着的整帧也是发给旧的对方的，
 * 现在就丢掉，因为下一个客户端可能已经在排队，等到下一次读网线时连接已经是它的了 */
static void disconnect(struct netdev_stream *s, const char *why)
{
    vmm_warn("netdev %s: disconnected from %s: %s", s->id, s->addr.text, why);
    close_conn(s);
    frame_reader_reset(&s->rx);
    s->rx_blocked = false;
    s->tx_start = s->tx_end = 0;
    while (wire_recv(s->wire.fd, s->hdr_len, s->tx, sizeof(s->tx)) >= 0)
        s->discarded++;
    if (s->server)
        evl_mod(s->loop, s->listen_fd, EPOLLIN);
    else
        arm_timer(s);
}

/* 连一个还没有人监听的 TCP 端口时，内核可能恰好选它做这一头的端口，于是连上了自己（RFC 9293 的
 * 同时打开）。端口也就被占住，对方再也监听不了 */
static bool is_self(int fd)
{
    struct sockaddr_storage a = { 0 }, b = { 0 };
    socklen_t la = sizeof(a), lb = sizeof(b);

    return getsockname(fd, (struct sockaddr *)&a, &la) == 0 && a.ss_family != AF_UNIX &&
           getpeername(fd, (struct sockaddr *)&b, &lb) == 0 && la == lb && !memcmp(&a, &b, la);
}

static void connected(struct netdev_stream *s)
{
    const int one = 1;

    s->connecting = false;
    /* 一帧就是一次完整的交付，不等着和后面的帧凑成一段 */
    if (s->addr.sa.sa_family != AF_UNIX)
        setsockopt(s->conn.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    vmm_info("netdev %s: connected, %s %s", s->id, s->server ? "a client of" : "to", s->addr.text);
    update_events(s);
}

static void on_conn(void *opaque, int fd, uint32_t events);

/* 开始连接。返回 0，或者连不上的原因 */
static int start_connect(struct netdev_stream *s)
{
    int fd = socket(s->addr.sa.sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int err;

    if (fd < 0)
        return errno;
    err = connect(fd, &s->addr.sa, s->addr.len) < 0 ? errno : 0;
    if (err && err != EINPROGRESS) {
        close(fd);
        return err;
    }
    if (evl_add(s->loop, fd, EPOLLOUT, on_conn, s) != VMM_OK) {
        close(fd);
        return ENOSPC;
    }
    s->conn = (struct watch){ fd, EPOLLOUT };
    s->connecting = true;           /* unix socket 已经连上了，也从 on_conn 里走同一条路 */
    return 0;
}

static void connect_failed(struct netdev_stream *s, int err)
{
    if (s->reconnect_ms)
        vmm_dbg("netdev %s: cannot connect to %s: %s", s->id, s->addr.text, strerror(err));
    else
        vmm_err("netdev %s: cannot connect to %s: %s; the guest has no network (reconnect-ms= "
                "tries again)", s->id, s->addr.text, strerror(err));
    arm_timer(s);
}

static void on_connect_result(struct netdev_stream *s)
{
    /* 关闭时不留下 TIME_WAIT，它会把端口再占一分钟 */
    const struct linger reset = { .l_onoff = 1, .l_linger = 0 };
    socklen_t len = sizeof(int);
    int err = 0;

    if (getsockopt(s->conn.fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
        err = errno;
    if (!err && is_self(s->conn.fd)) {
        setsockopt(s->conn.fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
        err = ECONNREFUSED;
    }
    if (err) {
        close_conn(s);
        connect_failed(s, err);
        return;
    }
    connected(s);
}

static void on_timer(void *opaque, int fd, uint32_t events)
{
    struct netdev_stream *s = opaque;
    uint64_t expirations;
    int err;

    (void)events;
    if (read(fd, &expirations, sizeof(expirations)) < 0)
        return;
    err = start_connect(s);
    if (err)
        connect_failed(s, err);
}

static void on_listen(void *opaque, int fd, uint32_t events)
{
    struct netdev_stream *s = opaque;
    int conn = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

    (void)events;
    if (conn < 0) {
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
            vmm_warn("netdev %s: accept: %s", s->id, strerror(errno));
        return;
    }
    if (evl_add(s->loop, conn, EPOLLIN, on_conn, s) != VMM_OK) {
        close(conn);
        return;
    }
    s->conn = (struct watch){ conn, EPOLLIN };
    /* 网线只有两头，后来的客户端排在内核里，等现在这个断开 */
    evl_mod(s->loop, fd, 0);
    connected(s);
}

/* ------------------------------------------------------------------ */
/* 收发                                                                */
/* ------------------------------------------------------------------ */

/* 把收齐的帧交给网线，直到它装不下 */
static void rx_deliver(struct netdev_stream *s)
{
    enum frame_state state;
    const uint8_t *frame;
    char why[64];
    size_t len;

    s->rx_blocked = false;
    while ((state = frame_reader_peek(&s->rx, &frame, &len)) == FRAME_READY) {
        if (!wire_send(s->wire.fd, s->hdr_len, frame, len)) {
            s->rx_blocked = true;
            return;
        }
        frame_reader_pop(&s->rx);
    }
    if (state == FRAME_BAD_LENGTH) {
        snprintf(why, sizeof(why), "it sent a frame length of %zu", len);
        disconnect(s, why);
    }
}

static void rx_read(struct netdev_stream *s)
{
    size_t room;
    uint8_t *p = frame_reader_space(&s->rx, &room);
    ssize_t n = recv(s->conn.fd, p, room, 0);

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {
        disconnect(s, n ? strerror(errno) : "it closed the connection");
        return;
    }
    frame_reader_fill(&s->rx, (size_t)n);
    rx_deliver(s);
}

/* 把 tx 里的写进连接，写多少算多少 */
static void tx_flush(struct netdev_stream *s)
{
    ssize_t n;

    while (s->tx_start != s->tx_end) {
        n = send(s->conn.fd, s->tx + s->tx_start, s->tx_end - s->tx_start, MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (n < 0) {
            disconnect(s, strerror(errno));
            return;
        }
        s->tx_start += (size_t)n;
    }
    s->tx_start = s->tx_end = 0;
}

/* guest 发来的帧。tx 是空的：不空就不会读网线。凑够一批再写一次连接 */
static void tx_read(struct netdev_stream *s)
{
    uint32_t prefix;
    ssize_t n;
    int i;

    for (i = 0; i < NETDEV_RX_BATCH &&
                s->tx_end + FRAME_PREFIX_LEN + FRAME_LEN_MAX <= sizeof(s->tx); i++) {
        n = wire_recv(s->wire.fd, s->hdr_len, s->tx + s->tx_end + FRAME_PREFIX_LEN, FRAME_LEN_MAX);
        if (n < 0)
            break;
        if (s->conn.fd < 0 || s->connecting) {
            s->discarded++;
            continue;
        }
        prefix = htobe32((uint32_t)n);
        memcpy(s->tx + s->tx_end, &prefix, sizeof(prefix));
        s->tx_end += FRAME_PREFIX_LEN + (size_t)n;
    }
    tx_flush(s);
}

static void on_conn(void *opaque, int fd, uint32_t events)
{
    struct netdev_stream *s = opaque;

    (void)fd;
    if (s->connecting) {
        on_connect_result(s);
        return;
    }
    if (events & EPOLLOUT)
        tx_flush(s);
    if (s->conn.fd >= 0 && s->rx_blocked && (events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)))
        /* 不读的时候这些会一直报上来。剩下没交出去的帧和线断了时还在路上的一样，丢掉 */
        disconnect(s, "it closed the connection");
    else if (s->conn.fd >= 0 && !s->rx_blocked && (events & (EPOLLIN | EPOLLHUP | EPOLLERR)))
        rx_read(s);
    update_events(s);
}

static void on_wire(void *opaque, int fd, uint32_t events)
{
    struct netdev_stream *s = opaque;

    (void)fd;
    if ((events & EPOLLOUT) && s->rx_blocked)
        rx_deliver(s);
    if ((events & EPOLLIN) && s->tx_start == s->tx_end)
        tx_read(s);
    update_events(s);
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

static int open_listener(struct netdev_stream *s)
{
    const int one = 1;
    char what[64];

    snprintf(what, sizeof(what), "netdev %s", s->id);
    if (s->addr.sa.sa_family == AF_UNIX) {
        s->listen_fd = unix_listen(what, s->addr.un.sun_path, 1);
        s->created = s->listen_fd >= 0;
        return s->created ? VMM_OK : VMM_ERR_SYS;
    }
    s->listen_fd = socket(s->addr.sa.sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->listen_fd < 0 ||
        setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        bind(s->listen_fd, &s->addr.sa, s->addr.len) < 0 || listen(s->listen_fd, 1) < 0) {
        vmm_err("%s: listen on %s: %s", what, s->addr.text, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

static int open_server(struct netdev_stream *s)
{
    int r = open_listener(s);

    if (r == VMM_OK)
        r = evl_add(s->loop, s->listen_fd, EPOLLIN, on_listen, s);
    if (r == VMM_OK)
        vmm_info("netdev %s: waiting for a client on %s", s->id, s->addr.text);
    return r;
}

static int open_client(struct netdev_stream *s)
{
    int r, err;

    s->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (s->timer_fd < 0) {
        vmm_err("netdev %s: timerfd_create: %s", s->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(s->loop, s->timer_fd, EPOLLIN, on_timer, s);
    if (r != VMM_OK)
        return r;
    err = start_connect(s);
    if (!err)
        return VMM_OK;
    if (!s->reconnect_ms) {
        vmm_err("netdev %s: cannot connect to %s: %s (reconnect-ms= starts the guest anyway and "
                "tries again)", s->id, s->addr.text, strerror(err));
        return VMM_ERR_SYS;
    }
    vmm_info("netdev %s: cannot connect to %s: %s, trying again every %u ms", s->id, s->addr.text,
             strerror(err), s->reconnect_ms);
    arm_timer(s);
    return VMM_OK;
}

/* 事件循环已经停止，可能也已经释放了 */
static void stream_close(struct netdev *nd)
{
    struct netdev_stream *s = nd->priv;
    int *fds[] = { &s->wire.fd, &s->conn.fd, &s->listen_fd, &s->timer_fd };
    size_t i;

    if (s->discarded)
        vmm_info("netdev %s: %llu frames of the guest were dropped while nobody was connected",
                 nd->id, (unsigned long long)s->discarded);
    s->discarded = 0;
    for (i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
        if (*fds[i] >= 0)
            close(*fds[i]);
        *fds[i] = -1;
    }
    if (s->created)
        unlink(s->addr.un.sun_path);
    s->created = false;
}

/* 失败时已经登记的不用去掉：打开失败时整个 VMM 不会启动，事件循环不会运行 */
static int stream_open(struct netdev *nd, int *fds)
{
    struct netdev_stream *s = nd->priv;
    int pair[2], r;

    s->id = nd->id;
    s->loop = nd->q[0].loop;
    s->hdr_len = nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    r = wire_pair(nd->id, pair);
    if (r != VMM_OK)
        return r;
    s->wire = (struct watch){ pair[1], EPOLLIN };
    r = evl_add(s->loop, s->wire.fd, EPOLLIN, on_wire, s);
    if (r == VMM_OK)
        r = s->server ? open_server(s) : open_client(s);
    if (r != VMM_OK) {
        close(pair[0]);
        stream_close(nd);
        return r;
    }
    fds[0] = pair[0];
    return VMM_OK;
}

const struct netdev_ops netdev_stream_ops = {
    .type  = "stream",
    .help  = "the frames go to another process (passt, QEMU, this VMM) over a stream socket, no "
             "offloads; properties: id, addr.type=unix,addr.path=PATH or "
             "addr.type=inet,addr.host=ADDRESS,addr.port=PORT, server (on: listen, default: "
             "connect), reconnect-ms (default 0: never)",
    .props = stream_props,
    .priv_size = sizeof(struct netdev_stream),
    .parse = stream_parse,
    .open  = stream_open,
    .close = stream_close,
};
