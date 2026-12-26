/* src/net/user.c — --netdev user：用户态协议栈做网线的另一端
 *
 * 协议栈（include/usernet/usernet.h）和 netdev 的公共部分之间是一对 SOCK_SEQPACKET 的 unix
 * socket，公共部分把其中一端当成 TAP 一样读写：
 *
 *   guest → netdev_send → [socket] → user_on_frames → usernet_input
 *   guest ← rx_read_batch ← [socket] ← user_output ← usernet_input
 *
 * 直接调用函数可以省掉两次系统调用，但是公共部分要的几件事得自己再做一遍，这对 socket 都已经
 * 有了：每次读写正好一帧；guest 没有空闲缓冲时帧停在 socket 里，满了之后 EAGAIN 告诉协议栈
 * 慢下来；发送的线程（可能是 vCPU 线程，还拿着设备的锁）只管写，协议栈总是在 I/O 线程上跑，
 * 所以协议栈不需要锁，也不会在发送的调用栈里回过头来调用网卡。
 *
 * 协议栈一次写的帧比 socket 装得下的多时，TCP 要等它腾出地方再接着发，这时才关注 EPOLLOUT。
 *
 * 协议栈和外面的主机之间是 host 的 socket（net/user_sockets.h），也登记在同一个事件循环里。它要
 * 等的时刻由一个 timerfd 报告。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev_impl.h"
#include "net/resolver.h"
#include "net/user_sockets.h"
#include "usernet/usernet.h"

struct netdev_user {
    const char     *id;
    struct usernet *stack;
    int             fd;         /* 协议栈这一端 */
    struct event_loop *loop;
    bool            full;       /* 有一帧没有写进去，在等 EPOLLOUT */
    int             timer_fd;
    uint64_t        armed_ms;   /* timer_fd 会在这时报告，UINT64_MAX 表示没有设 */
    struct user_sockets sockets;
    FILE           *trace;      /* tcp-trace=，没给时是 NULL */
    size_t          hdr_len;    /* 每帧前面 virtio 网络头的长度，没有时是 0 */
    /* 比最长的帧多一个字节：读满了就说明帧太长，协议栈会按长度丢掉它。网络头的长度是 4 的
     * 倍数，所以有没有它都不影响帧的对齐 */
    _Alignas(4) uint8_t buf[USERNET_FRAME_ALIGN + NETDEV_VNET_HDR_LEN + USERNET_FRAME_MAX + 1];
};

_Static_assert(NETDEV_VNET_HDR_LEN % 4 == 0, "frame alignment with a virtio net header");

static const char *const user_props[] = { NETDEV_COMMON_PROPS, "congestion", "tcp-trace", NULL };

/* 取一个字符串属性，没给时是空串 */
static int copy_prop(const struct netdev *nd, const struct opts *o, const char *key, char *dst,
                     size_t size)
{
    const char *v = opts_get(o, key);

    if (!v)
        return VMM_OK;
    if (!v[0] || strlen(v) >= size) {
        vmm_err("--netdev %s: %s must have 1 to %zu characters", nd->arg, key, size - 1);
        return VMM_ERR_INVAL;
    }
    memcpy(dst, v, strlen(v) + 1);
    return VMM_OK;
}

static int user_parse(struct netdev *nd, const struct opts *o)
{
    if (copy_prop(nd, o, "congestion", nd->user_opts.congestion,
                  sizeof(nd->user_opts.congestion)) != VMM_OK)
        return VMM_ERR_INVAL;
    return copy_prop(nd, o, "tcp-trace", nd->user_opts.trace_path,
                     sizeof(nd->user_opts.trace_path));
}

/* 协议栈生成了一帧。校验和总是已经算好、长度不超过 MTU，所以网络头全 0 就对 */
static bool user_output(void *opaque, const uint8_t *frame, size_t len)
{
    static const struct virtio_net_hdr_v1 no_offload;
    struct netdev_user *u = opaque;
    struct iovec iov[2] = {
        { (void *)&no_offload, u->hdr_len },
        { (void *)frame, len },
    };

    if (writev(u->fd, iov, 2) >= 0)
        return true;
    if (errno != EAGAIN)
        vmm_warn("netdev %s: write to the NIC: %s", u->id, strerror(errno));
    else if (!u->full && evl_mod(u->loop, u->fd, EPOLLIN | EPOLLOUT) == VMM_OK)
        u->full = true;
    return false;
}

static struct usernet_socket *user_flow_open(void *opaque, int protocol, struct usernet_flow *flow)
{
    struct netdev_user *u = opaque;

    return user_socket_open(&u->sockets, protocol, flow);
}

static struct usernet_stream *user_conn_connect(void *opaque, uint32_t addr, uint16_t port,
                                                struct usernet_conn *c, int *err)
{
    struct netdev_user *u = opaque;

    return user_stream_connect(&u->sockets, addr, port, c, err);
}

static uint32_t user_resolver(void *opaque)
{
    (void)opaque;
    return resolver_ipv4(RESOLVER_CONF);
}

/* 每行一条，tools/tcp_plot.py 把它画成图 */
static void user_tcp_sample(void *opaque, const struct usernet_tcp_sample *s)
{
    struct netdev_user *u = opaque;

    if (!u->trace)
        return;
    fprintf(u->trace, "%llu,%u-%u.%u.%u.%u:%u,%s,%u,%u,%u,%u,%u,%.1f,%u\n",
            (unsigned long long)s->now_ms, s->guest_port, s->peer >> 24, s->peer >> 16 & 255,
            s->peer >> 8 & 255, s->peer & 255, s->peer_port, s->event, s->acked, s->cwnd,
            s->ssthresh, s->pipe, s->snd_wnd, s->srtt_ms, s->rto_ms);
}

static const struct usernet_ops user_stack_ops = {
    .output   = user_output,
    .open     = user_flow_open,
    .send     = user_socket_send,
    .close    = user_socket_close,
    .connect  = user_conn_connect,
    .read     = user_stream_read,
    .write    = user_stream_write,
    .shutdown = user_stream_shutdown,
    .hangup   = user_stream_hangup,
    .resolver = user_resolver,
    .tcp_sample = user_tcp_sample,
};

/* 协议栈要等的时刻提前了才重新设定时器。推后了不管：每个包都会让一条流的时限推后，到时候白醒一次
 * 比每个包多一次系统调用便宜 */
static void user_arm_timer(struct netdev_user *u)
{
    uint64_t t = usernet_deadline(u->stack);
    struct itimerspec ts = { .it_value = { (time_t)(t / 1000), (long)(t % 1000) * 1000000 } };

    if (t >= u->armed_ms)
        return;
    if (timerfd_settime(u->timer_fd, TFD_TIMER_ABSTIME, &ts, NULL) < 0)
        vmm_err("netdev %s: timerfd_settime: %s", u->id, strerror(errno));
    u->armed_ms = t;
}

/* 一批输入交给协议栈之后 */
static void user_flush(void *opaque)
{
    struct netdev_user *u = opaque;

    usernet_flush(u->stack);
    user_arm_timer(u);
}

static void user_on_timer(void *opaque, int fd, uint32_t events)
{
    struct netdev_user *u = opaque;
    uint64_t expirations;

    (void)events;
    if (read(fd, &expirations, sizeof(expirations)) < 0)
        return;                 /* 刚刚被重新设过，还没有到 */
    u->armed_ms = UINT64_MAX;
    usernet_set_time(u->stack, user_now_ms());
    usernet_expire(u->stack);
    user_arm_timer(u);
}

/* guest 发来了帧，或者又收得下了。每次最多处理一批，让同一个线程上别的 fd 也有机会；剩下的下一轮还会报上来 */
static void user_on_frames(void *opaque, int fd, uint32_t events)
{
    struct netdev_user *u = opaque;
    uint8_t *start = u->buf + USERNET_FRAME_ALIGN;
    ssize_t n;
    int i;

    usernet_set_time(u->stack, user_now_ms());
    if ((events & EPOLLOUT) && u->full) {
        u->full = false;
        evl_mod(u->loop, fd, EPOLLIN);
    }
    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        n = recv(fd, start, sizeof(u->buf) - USERNET_FRAME_ALIGN, 0);
        if (n < 0) {
            if (errno != EAGAIN && errno != EINTR)
                vmm_warn("netdev %s: read from the NIC: %s", u->id, strerror(errno));
            break;
        }
        /* 前端登记了要网络头，每帧就一定带着它。没有给 guest 任何 offload，里面没有要做的事 */
        if ((size_t)n < u->hdr_len)
            continue;
        usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len);
    }
    user_flush(u);
}

/* 没有登记过的 fd 是 -1 */
static void user_free(struct netdev_user *u)
{
    if (u->fd >= 0)
        close(u->fd);
    if (u->timer_fd >= 0)
        close(u->timer_fd);
    usernet_destroy(u->stack);
    if (u->trace && fclose(u->trace) != 0)
        vmm_err("netdev %s: the TCP trace is incomplete: %s", u->id, strerror(errno));
    free(u);
}

static int user_configure(struct netdev_user *u, const char *congestion, const char *trace_path)
{
    if (congestion[0] && !usernet_set_congestion(u->stack, congestion)) {
        vmm_err("netdev %s: unknown congestion control '%s' (valid: cubic, reno)", u->id,
                congestion);
        return VMM_ERR_INVAL;
    }
    if (!trace_path[0])
        return VMM_OK;
    u->trace = fopen(trace_path, "we");
    if (!u->trace) {
        vmm_err("netdev %s: tcp-trace=%s: %s", u->id, trace_path, strerror(errno));
        return VMM_ERR_SYS;
    }
    fputs("ms,connection,event,acked,cwnd,ssthresh,pipe,snd_wnd,srtt_ms,rto_ms\n", u->trace);
    return VMM_OK;
}

/* 失败时已经登记的不用去掉：打开失败时整个 VMM 不会启动，事件循环不会运行 */
static int user_start(struct netdev_user *u, struct event_loop *loop, int *nic_fd)
{
    int sv[2], r;

    u->loop = loop;
    u->sockets = (struct user_sockets){
        .id = u->id, .loop = loop, .stack = u->stack, .flush = user_flush, .opaque = u,
    };
    u->armed_ms = UINT64_MAX;
    u->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (u->timer_fd < 0) {
        vmm_err("netdev %s: timerfd_create: %s", u->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        vmm_err("netdev %s: socketpair: %s", u->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    u->fd = sv[1];
    r = evl_add(loop, u->timer_fd, EPOLLIN, user_on_timer, u);
    if (r == VMM_OK)
        r = evl_add(loop, u->fd, EPOLLIN, user_on_frames, u);
    if (r != VMM_OK) {
        close(sv[0]);
        return r;
    }
    *nic_fd = sv[0];
    return VMM_OK;
}

static int user_open(struct netdev *nd, int *fds)
{
    struct netdev_user *u = calloc(1, sizeof(*u));
    int r;

    if (!u)
        return VMM_ERR_NOMEM;
    u->id = nd->id;
    u->hdr_len = nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    u->fd = u->timer_fd = -1;
    u->stack = usernet_create(u->id, &user_stack_ops, u);
    r = u->stack ? user_configure(u, nd->user_opts.congestion, nd->user_opts.trace_path)
                 : VMM_ERR_NOMEM;
    if (r == VMM_OK)
        r = user_start(u, nd->q[0].loop, &fds[0]);
    if (r != VMM_OK) {
        user_free(u);
        return r;
    }
    nd->user_stack = u;
    vmm_info("netdev %s: user network 10.0.2.0/24, gateway 10.0.2.2 (127.0.0.1 of the host), "
             "DHCP from 10.0.2.15", nd->id);
    return VMM_OK;
}

/* 只列出不为 0 的计数：丢了帧又没有别的迹象时，从这里看出是哪一层、因为什么 */
static void report_counters(const struct netdev_user *u)
{
    char line[2048];
    size_t len = 0;
    int c;

    line[0] = '\0';
    for (c = 0; c < USERNET_NR_COUNTERS && len < sizeof(line); c++) {
        uint64_t v = usernet_counter(u->stack, c);

        if (v)
            len += (size_t)snprintf(line + len, sizeof(line) - len, " %s %llu",
                                    usernet_counter_name(c), (unsigned long long)v);
    }
    vmm_info("netdev %s: user network:%s", u->id, line[0] ? line : " no frames");
}

static void user_close(struct netdev *nd)
{
    struct netdev_user *u = nd->user_stack;

    if (!u)
        return;
    nd->user_stack = NULL;
    report_counters(u);
    /* 事件循环已经停止，可能也已经释放了 */
    u->sockets.loop = NULL;
    user_free(u);
}

const struct netdev_ops netdev_user_ops = {
    .type  = "user",
    .help  = "a gateway inside this process at 10.0.2.2 with DHCP and DNS, TCP, UDP and ping "
             "reach other hosts, no privileges needed; properties: id, "
             "congestion (cubic or reno), tcp-trace (CSV file)",
    .props = user_props,
    .parse = user_parse,
    .open  = user_open,
    .close = user_close,
};
