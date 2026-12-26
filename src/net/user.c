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
 * 等的时刻由一个 timerfd 报告，别的线程要它做的事（net/user.h）由一个 eventfd 报告。
 */
#include <endian.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <linux/if_ether.h>
#include <linux/if_tun.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev_impl.h"
#include "net/resolver.h"
#include "net/user.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"
#include "usernet/usernet.h"

struct netdev_user {
    struct netdev_user *next;   /* g_users */
    const char     *id;
    struct usernet *stack;
    int             fd;         /* 协议栈这一端 */
    struct event_loop *loop;
    bool            full;       /* 有一帧没有写进去，在等 EPOLLOUT */
    int             timer_fd;
    uint64_t        armed_ms;   /* timer_fd 会在这时报告，UINT64_MAX 表示没有设 */
    struct user_sockets sockets;
    int             job_fd;     /* eventfd，jobs 里有新的 */
    pthread_mutex_t job_lock;
    struct user_job *jobs;      /* 先来的在前面 */
    FILE           *trace;      /* tcp-trace=，没给时是 NULL */
    size_t          hdr_len;    /* 每帧前面 virtio 网络头的长度，没有时是 0 */
    /* 比最长的帧多一个字节：读满了就说明帧太长，协议栈会按长度丢掉它。网络头的长度是 4 的
     * 倍数，所以有没有它都不影响帧的对齐 */
    _Alignas(4) uint8_t buf[USERNET_FRAME_ALIGN + NETDEV_VNET_HDR_LEN + USERNET_LARGE_MAX + 1];
};

/* 打开着的。只在启动之前、停止之后和主循环的线程上访问 */
static struct netdev_user *g_users;

_Static_assert(NETDEV_VNET_HDR_LEN % 4 == 0, "frame alignment with a virtio net header");

static const char *const user_props[] = { NETDEV_COMMON_PROPS, "congestion", "tcp-trace",
                                          "host-loopback", "hostfwd...", NULL };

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

static int parse_forwards(struct netdev *nd, const struct opts *o)
{
    char what[512];
    const char *v;
    int i;

    snprintf(what, sizeof(what), "--netdev %s", nd->arg);
    for (i = 0; (v = opts_get_nth(o, "hostfwd", i)); i++) {
        if (i == NETDEV_MAX_FORWARDS) {
            vmm_err("--netdev %s: more than %d hostfwd", nd->arg, NETDEV_MAX_FORWARDS);
            return VMM_ERR_INVAL;
        }
        if (user_forward_parse(what, v, &nd->user_opts.forwards[i]) != VMM_OK)
            return VMM_ERR_INVAL;
    }
    nd->user_opts.nr_forwards = i;
    return VMM_OK;
}

static int user_parse(struct netdev *nd, const struct opts *o)
{
    if (opts_get_bool(o, "host-loopback", true, &nd->user_opts.host_loopback) != VMM_OK ||
        parse_forwards(nd, o) != VMM_OK)
        return VMM_ERR_INVAL;
    if (copy_prop(nd, o, "congestion", nd->user_opts.congestion,
                  sizeof(nd->user_opts.congestion)) != VMM_OK)
        return VMM_ERR_INVAL;
    return copy_prop(nd, o, "tcp-trace", nd->user_opts.trace_path,
                     sizeof(nd->user_opts.trace_path));
}

static struct virtio_net_hdr_v1 vnet_header(const struct usernet_offload *todo,
                                            const uint8_t *frame)
{
    const bool v4 = ((const struct ethhdr *)frame)->h_proto == htons(ETH_P_IP);

    return (struct virtio_net_hdr_v1){
        .flags = todo->csum_start ? VIRTIO_NET_HDR_F_NEEDS_CSUM : 0,
        .csum_start = htole16(todo->csum_start),
        .csum_offset = htole16(todo->csum_offset),
        .gso_type = !todo->gso_size ? VIRTIO_NET_HDR_GSO_NONE :
                    v4 ? VIRTIO_NET_HDR_GSO_TCPV4 : VIRTIO_NET_HDR_GSO_TCPV6,
        .gso_size = htole16(todo->gso_size),
        .hdr_len = htole16(todo->hdr_len),
    };
}

static struct usernet_offload vnet_offload(const struct virtio_net_hdr_v1 *h)
{
    struct usernet_offload todo = { 0 };

    if (h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
        todo.csum_start = le16toh(h->csum_start);
        todo.csum_offset = le16toh(h->csum_offset);
    }
    if (h->gso_type != VIRTIO_NET_HDR_GSO_NONE) {
        todo.gso_size = le16toh(h->gso_size);
        todo.hdr_len = le16toh(h->hdr_len);
    }
    return todo;
}

/* 协议栈生成了一帧。前端没有要网络头的话，也就没有允许过协议栈留下什么 */
static bool user_output(void *opaque, const uint8_t *frame, size_t len,
                        const struct usernet_offload *todo)
{
    struct virtio_net_hdr_v1 h = vnet_header(todo, frame);
    struct netdev_user *u = opaque;
    struct iovec iov[2] = {
        { &h, u->hdr_len },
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

static struct usernet_socket *user_flow_open(void *opaque, struct in6_addr to, int protocol,
                                             struct usernet_flow *flow)
{
    struct netdev_user *u = opaque;

    return user_socket_open(&u->sockets, to, protocol, flow);
}

static struct usernet_stream *user_conn_connect(void *opaque, struct in6_addr addr,
                                                uint16_t port, struct usernet_conn *c, int *err)
{
    struct netdev_user *u = opaque;

    return user_stream_connect(&u->sockets, addr, port, c, err);
}

static struct in6_addr user_resolver(void *opaque)
{
    (void)opaque;
    return resolver_address(RESOLVER_CONF);
}

/* 每行一条，tools/tcp_plot.py 把它画成图 */
static void user_tcp_sample(void *opaque, const struct usernet_tcp_sample *s)
{
    struct netdev_user *u = opaque;

    if (!u->trace)
        return;
    fprintf(u->trace, "%llu,%u-%s,%s,%u,%u,%u,%u,%u,%.1f,%u\n",
            (unsigned long long)s->now_ms, s->guest_port, ENDPOINT_TEXT(s->peer, s->peer_port),
            s->event, s->acked, s->cwnd, s->ssthresh, s->pipe, s->snd_wnd, s->srtt_ms, s->rto_ms);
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
    struct virtio_net_hdr_v1 h = { 0 };
    struct usernet_offload todo;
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
        /* 前端登记了要网络头，每帧就一定带着它，里面的内容前端检查过 */
        if ((size_t)n < u->hdr_len)
            continue;
        memcpy(&h, start, u->hdr_len);
        todo = vnet_offload(&h);
        usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len, &todo);
    }
    user_flush(u);
}

/* ------------------------------------------------------------------ */
/* 别的线程要做的事                                                    */
/* ------------------------------------------------------------------ */

static void run_jobs(struct netdev_user *u)
{
    struct user_job *j, *next;

    pthread_mutex_lock(&u->job_lock);
    j = u->jobs;
    u->jobs = NULL;
    pthread_mutex_unlock(&u->job_lock);
    for (; j; j = next) {
        next = j->next;
        j->run(j, u);
    }
}

static void user_on_job(void *opaque, int fd, uint32_t events)
{
    struct netdev_user *u = opaque;
    uint64_t v;

    (void)events;
    if (read(fd, &v, sizeof(v)) < 0 && errno != EAGAIN)
        vmm_warn("netdev %s: read(job eventfd): %s", u->id, strerror(errno));
    usernet_set_time(u->stack, user_now_ms());
    run_jobs(u);
    user_flush(u);
}

struct netdev_user *netdev_user_find(const char *id)
{
    struct netdev_user *u;

    if (!id)
        return g_users && !g_users->next ? g_users : NULL;
    for (u = g_users; u && strcmp(u->id, id); u = u->next)
        ;
    return u;
}

void netdev_user_submit(struct netdev_user *u, struct user_job *j)
{
    struct user_job **tail;
    uint64_t one = 1;

    j->next = NULL;
    pthread_mutex_lock(&u->job_lock);
    for (tail = &u->jobs; *tail; tail = &(*tail)->next)
        ;
    *tail = j;
    pthread_mutex_unlock(&u->job_lock);
    /* 每次只加 1，不会写不进去 */
    if (write(u->job_fd, &one, sizeof(one)) != sizeof(one))
        vmm_err("netdev %s: write(job eventfd): %s", u->id, strerror(errno));
}

void netdev_user_finish_jobs(void)
{
    struct netdev_user *u;

    for (u = g_users; u; u = u->next)
        run_jobs(u);
}

int netdev_user_forward_add(struct netdev_user *u, const struct user_forward_rule *r)
{
    return user_forward_open(&u->sockets, r);
}

int netdev_user_forward_remove(struct netdev_user *u, const struct user_forward_rule *r)
{
    return user_forward_remove(&u->sockets, r);
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

/* 没有登记过的 fd 是 -1 */
static void user_free(struct netdev_user *u)
{
    if (u->fd >= 0)
        close(u->fd);
    if (u->timer_fd >= 0)
        close(u->timer_fd);
    if (u->job_fd >= 0)
        close(u->job_fd);
    pthread_mutex_destroy(&u->job_lock);
    user_forward_close_all(&u->sockets);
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

/* 网线两端各能攒下多少还没有被读走的字节。TCP 的对方会一口气发满整个窗口，装不下的帧就丢了，而一个大帧里有
 * 几十个段。没有特权时最多能要到 net.core.wmem_max，它默认就是下面这么多。内核给的是要的
 * 两倍，多出来的用来记每一帧自己的开销 */
#define WIRE_BYTES  212992

_Static_assert(2 * WIRE_BYTES > USERNET_WINDOW, "a whole window fits");

static int make_wire(const struct netdev_user *u, int sv[2])
{
    const int size = WIRE_BYTES;

    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        vmm_err("netdev %s: socketpair: %s", u->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) < 0 ||
        setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) < 0) {
        vmm_err("netdev %s: SO_SNDBUF: %s", u->id, strerror(errno));
        close(sv[0]);
        close(sv[1]);
        return VMM_ERR_SYS;
    }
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
    u->job_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (u->timer_fd < 0 || u->job_fd < 0) {
        vmm_err("netdev %s: timerfd or eventfd: %s", u->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = make_wire(u, sv);
    if (r != VMM_OK)
        return r;
    u->fd = sv[1];
    r = evl_add(loop, u->timer_fd, EPOLLIN, user_on_timer, u);
    if (r == VMM_OK)
        r = evl_add(loop, u->job_fd, EPOLLIN, user_on_job, u);
    if (r == VMM_OK)
        r = evl_add(loop, u->fd, EPOLLIN, user_on_frames, u);
    if (r != VMM_OK) {
        close(sv[0]);
        return r;
    }
    *nic_fd = sv[0];
    return VMM_OK;
}

/* tun_flags 说的是前端收得下什么，它发来的不用商量：协议栈反正要把数据接回字节流 */
static int user_set_offload(struct netdev *nd, unsigned tun_flags)
{
    usernet_set_offload(nd->user_stack->stack, (tun_flags & TUN_F_CSUM ? USERNET_CSUM : 0) |
                                               (tun_flags & TUN_F_TSO4 ? USERNET_TSO4 : 0) |
                                               (tun_flags & TUN_F_TSO6 ? USERNET_TSO6 : 0));
    return VMM_OK;
}

static int open_forwards(struct netdev_user *u, const struct netdev *nd)
{
    int i, r = VMM_OK;

    for (i = 0; i < nd->user_opts.nr_forwards && r == VMM_OK; i++)
        r = user_forward_open(&u->sockets, &nd->user_opts.forwards[i]);
    return r;
}

static int user_open(struct netdev *nd, int *fds)
{
    struct netdev_user *u = calloc(1, sizeof(*u));
    int r;

    if (!u)
        return VMM_ERR_NOMEM;
    u->id = nd->id;
    u->hdr_len = nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    u->fd = u->timer_fd = u->job_fd = -1;
    pthread_mutex_init(&u->job_lock, NULL);
    u->stack = usernet_create(u->id, &user_stack_ops, u);
    r = u->stack ? user_configure(u, nd->user_opts.congestion, nd->user_opts.trace_path)
                 : VMM_ERR_NOMEM;
    if (r == VMM_OK)
        r = user_start(u, nd->q[0].loop, &fds[0]);
    if (r != VMM_OK) {
        user_free(u);
        return r;
    }
    r = open_forwards(u, nd);
    if (r != VMM_OK) {
        close(fds[0]);
        user_free(u);
        return r;
    }
    usernet_set_host_loopback(u->stack, nd->user_opts.host_loopback);
    nd->user_stack = u;
    u->next = g_users;
    g_users = u;
    vmm_info("netdev %s: user network 10.0.2.0/24, gateway 10.0.2.2%s, DHCP from 10.0.2.15",
             nd->id, nd->user_opts.host_loopback ? " (127.0.0.1 of the host)" : "");
    return VMM_OK;
}

/* 只列出不为 0 的计数：丢了帧又没有别的迹象时，从这里看出是哪一层、因为什么 */
struct counters_text {
    char s[2048];
};

static struct counters_text counters_text(const struct netdev_user *u)
{
    struct counters_text t = { "" };
    size_t len = 0;
    int c;

    for (c = 0; c < USERNET_NR_COUNTERS && len < sizeof(t.s); c++) {
        uint64_t v = usernet_counter(u->stack, c);

        if (v)
            len += (size_t)snprintf(t.s + len, sizeof(t.s) - len, " %s %llu",
                                    usernet_counter_name(c), (unsigned long long)v);
    }
    return t;
}

void netdev_user_report(struct netdev_user *u, FILE *f)
{
    user_forward_report(&u->sockets, f);
    usernet_report(u->stack, f);
    fprintf(f, "counters:%s\n", counters_text(u).s);
}

static void user_close(struct netdev *nd)
{
    struct netdev_user *u = nd->user_stack, **p;
    struct counters_text t;

    if (!u)
        return;
    nd->user_stack = NULL;
    for (p = &g_users; *p != u; p = &(*p)->next)
        ;
    *p = u->next;
    t = counters_text(u);
    vmm_info("netdev %s: user network:%s", u->id, t.s[0] ? t.s : " no frames");
    /* 事件循环已经停止，可能也已经释放了 */
    u->sockets.loop = NULL;
    user_free(u);
}

const struct netdev_ops netdev_user_ops = {
    .type  = "user",
    .help  = "a gateway inside this process at 10.0.2.2 with DHCP and DNS, TCP, UDP and ping "
             "reach other hosts, no privileges needed; properties: id, "
             "hostfwd=(tcp|udp):[HOSTADDR]:HOSTPORT-[GUESTADDR]:GUESTPORT (repeatable, HOSTADDR "
             "defaults to 127.0.0.1), host-loopback (default on: 10.0.2.2 reaches 127.0.0.1 of "
             "the host), congestion (cubic or reno), tcp-trace (CSV file)",
    .props = user_props,
    .parse = user_parse,
    .open  = user_open,
    .set_offload = user_set_offload,
    .close = user_close,
};
