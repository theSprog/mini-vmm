/* src/net/netdev.c — --netdev 的解析、前后端连接、帧收发与 RX 流控
 *
 * 接口约定和生命周期见 include/net/netdev.h，TAP 的打开见 tap.c。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <linux/if_tun.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "net/tap.h"

static const char *const tap_props[] = {
    "type", "id", "ifname", "queues", "vhost", "rss-fds", NULL
};

void netdev_list_types(FILE *f)
{
    fprintf(f, "Available --netdev types:\n");
    fprintf(f, "  %-12s %s\n", "tap",
            "host TAP interface; properties: id, ifname, queues (default 1), "
            "vhost=on|off (default off), rss-fds=PROG:MAP (files left open by rss-load, "
            "for a NIC with rss=on when this process has no CAP_BPF)");
}

/* rss-fds=PROG:MAP。fds 是 -1 表示没给 */
static int parse_rss_fds(const struct opts *o, const char *arg, int fds[2])
{
    const char *v = opts_get(o, "rss-fds");
    char end;

    fds[0] = fds[1] = -1;
    if (!v || (sscanf(v, "%d:%d%c", &fds[0], &fds[1], &end) == 2 && fds[0] >= 0 && fds[1] >= 0))
        return VMM_OK;
    vmm_err("--netdev %s: rss-fds= needs two file numbers, PROG:MAP", arg);
    return VMM_ERR_INVAL;
}

int netdev_parse(const char *arg, struct netdev **out)
{
    struct netdev *nd = NULL;
    const char *type, *id, *ifname;
    unsigned queues, i;
    int r, rss_fds[2];
    struct opts o;
    bool vhost;

    r = opts_parse(&o, "--netdev", arg, "type");
    if (r != VMM_OK)
        return r;

    r = VMM_ERR_INVAL;
    type = opts_get(&o, "type");
    if (!type) {
        vmm_err("--netdev %s: missing type (see --netdev help)", arg);
        goto out;
    }
    if (strcmp(type, "tap")) {
        vmm_err("--netdev %s: unknown type '%s' (see --netdev help)", arg, type);
        goto out;
    }
    if (opts_check_keys(&o, tap_props) != VMM_OK)
        goto out;

    id = opts_require(&o, "id");
    ifname = opts_require(&o, "ifname");
    if (!id || !ifname)
        goto out;
    if (backend_check_id("--netdev", arg, id) != VMM_OK)
        goto out;
    /* 其余字符规则（不能含 '/'、':'、空白等）由内核在 TUNSETIFF 时检查，
     * 这里只管长度，因为它决定能不能放进 ifreq.ifr_name */
    if (!ifname[0] || strlen(ifname) >= IFNAMSIZ) {
        vmm_err("--netdev %s: ifname must be 1 to %d characters",
                arg, IFNAMSIZ - 1);
        goto out;
    }
    if (opts_get_uint(&o, "queues", 1, NETDEV_MAX_QUEUES, 1, &queues) != VMM_OK ||
        opts_get_bool(&o, "vhost", false, &vhost) != VMM_OK ||
        parse_rss_fds(&o, arg, rss_fds) != VMM_OK)
        goto out;

    nd = calloc(1, sizeof(*nd) + queues * sizeof(nd->q[0]));
    if (!nd) {
        r = VMM_ERR_NOMEM;
        goto out;
    }
    memcpy(nd->id, id, strlen(id) + 1);
    memcpy(nd->ifname, ifname, strlen(ifname) + 1);
    nd->arg = arg;
    nd->vhost = vhost;
    memcpy(nd->rss_fds, rss_fds, sizeof(rss_fds));
    nd->nr_queues = nd->nr_attached = queues;
    for (i = 0; i < queues; i++) {
        nd->q[i].nd = nd;
        nd->q[i].index = i;
        nd->q[i].fd = -1;
        nd->q[i].wake_fd = -1;
    }
    *out = nd;
    r = VMM_OK;
out:
    opts_free(&o);
    return r;
}

static const char *netdev_ref(const struct vmm_device *d)
{
    return d->netdev_id;
}

static void netdev_bind(struct vmm_device *d, struct backend_hdr *be)
{
    d->net = (struct netdev *)be;
}

static const struct backend_kind netdev_kind = {
    .opt = "--netdev", .prop = "netdev", .frontend = "a NIC",
    .ref = netdev_ref, .bind = netdev_bind,
};

int netdev_link(struct vmm_device *devs, int nr_devs,
                struct netdev *const *nets, int nr_nets)
{
    struct backend_hdr *bes[nr_nets > 0 ? nr_nets : 1];
    int i;

    for (i = 0; i < nr_nets; i++)
        bes[i] = &nets[i]->hdr;
    return backend_link(&netdev_kind, devs, nr_devs, bes, nr_nets);
}

void netdev_set_frontend(struct netdev *nd, const struct netdev_frontend *fe,
                         void *opaque)
{
    nd->fe = *fe;
    nd->opaque = opaque;
}

/* 网络头里的 gso_type 去掉 ECN 位之后不是 NONE */
static bool hdr_is_gso(uint8_t gso_type)
{
    return (gso_type & ~VIRTIO_NET_HDR_GSO_ECN) != VIRTIO_NET_HDR_GSO_NONE;
}

/* 把 q->rxbuf 里挂着的那一帧交给前端。前端没空间时返回 false，帧继续挂着 */
static bool rx_deliver(struct netdev_queue *q)
{
    struct netdev *nd = q->nd;
    size_t len = q->pending_len;
    enum netdev_rx_result r = nd->fe.receive(nd->opaque, q->index, q->rxbuf, len);

    if (r == NETDEV_RX_FULL)
        return false;
    q->pending_len = 0;
    if (r == NETDEV_RX_DROPPED) {
        q->stats.rx_dropped++;
        return true;
    }
    q->stats.rx_frames++;
    q->stats.rx_bytes += len;
    if (nd->fe.vnet_hdr &&
        hdr_is_gso(((const struct virtio_net_hdr_v1 *)q->rxbuf)->gso_type))
        q->stats.rx_gso++;
    q->rx_unflushed = true;
    return true;
}

static void rx_batch_end(struct netdev_queue *q)
{
    struct netdev *nd = q->nd;

    if (!q->rx_unflushed)
        return;
    q->rx_unflushed = false;
    if (nd->fe.rx_batch_end)
        nd->fe.rx_batch_end(nd->opaque, q->index);
}

static void rx_set_polling(struct netdev_queue *q, bool on)
{
    /* 失败只可能是 fd 已经不在 epoll 里（读出错后已删除），没有别的补救 */
    evl_mod(q->loop, q->fd, on ? EPOLLIN : 0);
}

/* 前端缓冲用尽：停止读这个 TAP 队列，等 netdev_rx_resume 唤醒。
 *
 * 必须停：epoll 是水平触发，TAP 里还有帧时 fd 一直可读，不停的话 I/O
 * 线程会反复回调、反复得到 NETDEV_RX_FULL，空转占满一个 CPU。
 *
 * 先置 rx_blocked 再重试一次，是为了不丢唤醒。前端第一次返回 FULL 之后、
 * 这里置位之前，guest 可能已经补充了缓冲，那次 netdev_rx_resume 看到
 * rx_blocked 还是 false，不会唤醒；这次重试负责接住它。置位之后补充的，
 * resume 一定看到 true 并写 eventfd。两边都用 seq_cst，前端的 receive
 * 和 resume 又都在同一把设备锁下面，两种先后顺序都被覆盖。 */
static void rx_pause(struct netdev_queue *q)
{
    rx_set_polling(q, false);
    __atomic_store_n(&q->rx_blocked, true, __ATOMIC_SEQ_CST);
    if (rx_deliver(q)) {
        /* resume 可能已经抢先清零并写了 eventfd，那次唤醒到来时无事可做 */
        __atomic_store_n(&q->rx_blocked, false, __ATOMIC_SEQ_CST);
        rx_set_polling(q, true);
        return;
    }
    q->stats.rx_pauses++;
    vmm_dbg("netdev %s: frontend has no RX buffer for queue %u, pausing",
            q->nd->id, q->index);
}

/* 读一个 fd 的结果是否是一帧可以交付的数据；不是时已经计数和记诊断 */
static bool rx_frame_ok(struct netdev_queue *q, ssize_t n)
{
    struct netdev *nd = q->nd;

    if ((size_t)n > sizeof(q->rxbuf)) {
        vmm_warn("netdev %s: dropped a %zd-byte frame, longer than the "
                 "%zu-byte receive buffer", nd->id, n, sizeof(q->rxbuf));
        q->stats.rx_errors++;
        return false;
    }
    /* 内核总是先写网络头（tun_put_user），短于网络头只可能是 TAP
     * 的设置被别人改了 */
    if (nd->fe.vnet_hdr && n < NETDEV_VNET_HDR_LEN) {
        vmm_warn("netdev %s: dropped a %zd-byte read, shorter than the "
                 "virtio net header", nd->id, n);
        q->stats.rx_errors++;
        return false;
    }
    return true;
}

/* 读一批帧交给前端。返回之前由调用方调 rx_batch_end */
static void rx_read_batch(struct netdev_queue *q)
{
    struct netdev *nd = q->nd;
    int i;

    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        if (!q->pending_len) {
            ssize_t n = read(q->fd, q->rxbuf, sizeof(q->rxbuf));

            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    return;
                /* 典型情况是接口被 "ip link del" 删掉了（EBADFD，poll
                 * 报 EPOLLERR）。不删 fd 的话水平触发会无限重报 */
                vmm_err("netdev %s: read from TAP %s queue %u failed: %s, "
                        "receive path stopped", nd->id, nd->ifname, q->index,
                        strerror(errno));
                q->stats.rx_errors++;
                evl_del(q->loop, q->fd);
                return;
            }
            if (n == 0)
                return;
            if (!rx_frame_ok(q, n))
                continue;
            q->pending_len = (size_t)n;
        }
        if (!rx_deliver(q)) {
            rx_pause(q);
            return;
        }
    }
}

static void netdev_on_rx(void *opaque, int fd, uint32_t events)
{
    struct netdev_queue *q = opaque;

    (void)fd;
    (void)events;
    rx_read_batch(q);
    rx_batch_end(q);
}

/* netdev_rx_resume 写了 eventfd：重试挂着的帧，成功就恢复读 TAP */
static void netdev_on_wake(void *opaque, int fd, uint32_t events)
{
    struct netdev_queue *q = opaque;
    uint64_t v;

    (void)events;
    /* EAGAIN 表示计数已经被读空，eventfd 不会有别的读失败 */
    if (read(fd, &v, sizeof(v)) < 0 && errno != EAGAIN)
        vmm_warn("netdev %s: read(wake eventfd): %s", q->nd->id, strerror(errno));

    if (q->pending_len && !rx_deliver(q)) {
        /* 补充的缓冲又被别的帧用完了，或者这是一次多余的唤醒 */
        rx_pause(q);
    } else {
        vmm_dbg("netdev %s: frontend refilled RX buffers of queue %u, resuming",
                q->nd->id, q->index);
        rx_set_polling(q, true);
    }
    rx_batch_end(q);
}

static void close_queues(struct netdev *nd)
{
    unsigned i;

    for (i = 0; i < nd->nr_queues; i++) {
        struct netdev_queue *q = &nd->q[i];

        if (q->fd >= 0)
            close(q->fd);
        if (q->wake_fd >= 0)
            close(q->wake_fd);
        q->fd = q->wake_fd = -1;
    }
}

static int register_queue(struct netdev_queue *q)
{
    int r;

    q->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (q->wake_fd < 0) {
        vmm_err("netdev %s: eventfd: %s", q->nd->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(q->loop, q->fd, EPOLLIN, netdev_on_rx, q);
    if (r != VMM_OK)
        return r;
    r = evl_add(q->loop, q->wake_fd, EPOLLIN, netdev_on_wake, q);
    if (r != VMM_OK)
        evl_del(q->loop, q->fd);
    return r;
}

/* 前 n 个队列不再由事件循环照看 */
static void unregister_queues(struct netdev *nd, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        evl_del(nd->q[i].loop, nd->q[i].fd);
        evl_del(nd->q[i].loop, nd->q[i].wake_fd);
    }
}

void netdev_set_loops(struct netdev *nd, struct event_loop *const *loops, unsigned nr)
{
    unsigned i;

    for (i = 0; nr && i < nd->nr_queues; i++)
        nd->q[i].loop = loops[i % nr];
}

int netdev_open(struct netdev *nd, struct event_loop *loop)
{
    int fds[NETDEV_MAX_QUEUES];
    unsigned i, want = nd->nr_attached;
    int r;

    if (!nd->fe.receive) {
        vmm_err("netdev %s: opened without a frontend", nd->id);
        return VMM_ERR_INVAL;
    }
    if (nd->vhost && !nd->fe.vhost) {
        vmm_err("netdev %s: vhost=on needs a virtio NIC, vhost-net only speaks virtqueues",
                nd->id);
        return VMM_ERR_INVAL;
    }
    r = tap_open(nd->id, nd->ifname, nd->fe.vnet_hdr, nd->nr_queues, fds);
    if (r != VMM_OK)
        return r;
    for (i = 0; i < nd->nr_queues; i++)
        nd->q[i].fd = fds[i];
    for (i = 0; i < nd->nr_queues && !nd->vhost; i++) {
        if (!nd->q[i].loop)
            nd->q[i].loop = loop;
        r = register_queue(&nd->q[i]);
        if (r != VMM_OK) {
            unregister_queues(nd, i);
            goto fail;
        }
    }
    /* tap_open 挂上了全部队列 */
    nd->nr_attached = nd->nr_queues;
    r = netdev_set_queues(nd, want);
    if (r == VMM_OK)
        return VMM_OK;
    if (!nd->vhost)
        unregister_queues(nd, nd->nr_queues);
fail:
    close_queues(nd);
    return r;
}

int netdev_set_queues(struct netdev *nd, unsigned n)
{
    if (n < 1 || n > nd->nr_queues) {
        vmm_err("netdev %s: %u queues requested, the TAP has %u", nd->id, n,
                nd->nr_queues);
        return VMM_ERR_INVAL;
    }
    if (nd->q[0].fd < 0) {
        nd->nr_attached = n;
        return VMM_OK;
    }
    /* 挂上从低往高、摘下从高往低，任何时刻挂着的都是前 nr_attached 个 */
    while (nd->nr_attached < n) {
        if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached].fd, true) != VMM_OK)
            return VMM_ERR_SYS;
        nd->nr_attached++;
    }
    while (nd->nr_attached > n) {
        if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached - 1].fd, false) != VMM_OK)
            return VMM_ERR_SYS;
        nd->nr_attached--;
    }
    vmm_dbg("netdev %s: %u of %u TAP queues attached", nd->id, n, nd->nr_queues);
    return VMM_OK;
}

int netdev_rss_open(struct netdev *nd)
{
    int prog = nd->rss_fds[0], map = nd->rss_fds[1];

    if (prog < 0 && rss_steer_load(&prog, &map, NULL, 0) != VMM_OK) {
        int e = errno;

        vmm_err("netdev %s: rss=on: cannot load the eBPF program: %s", nd->id, strerror(e));
        if (e == EPERM)
            vmm_err("netdev %s: loading it needs CAP_BPF; let 'rss-load' do it and pass "
                    "rss-fds=$RSS_FDS (see rss-load --help)", nd->id);
        return VMM_ERR_SYS;
    }
    return rss_steer_open(&nd->steer, nd->id, prog, map);
}

int netdev_set_rss(struct netdev *nd, const struct rss_config *c)
{
    if (c)
        rss_steer_update(&nd->steer, c);
    if (nd->steering == (c != NULL))
        return VMM_OK;
    if (tap_set_steering(nd->id, nd->ifname, nd->q[0].fd, c ? nd->steer.prog_fd : -1) != VMM_OK)
        return VMM_ERR_SYS;
    nd->steering = c != NULL;
    return VMM_OK;
}

/* 网络头的第 off 个字节；网络头可能被切成几段，不能只看第一段 */
static uint8_t iov_byte(const struct iovec *iov, int iovcnt, size_t off)
{
    int i;

    for (i = 0; i < iovcnt; i++) {
        if (off < iov[i].iov_len)
            return ((const uint8_t *)iov[i].iov_base)[off];
        off -= iov[i].iov_len;
    }
    return 0;
}

int netdev_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt)
{
    struct netdev_queue *q = &nd->q[qi];
    size_t want = 0;
    ssize_t n;
    int i;

    for (i = 0; i < iovcnt; i++)
        want += iov[i].iov_len;

    /* TAP 的一次 write 就是一帧（tun_get_user），不存在“写了一半再补” */
    n = writev(q->fd, iov, iovcnt);
    if (n >= 0 && (size_t)n == want) {
        q->stats.tx_frames++;
        q->stats.tx_bytes += want;
        if (nd->fe.vnet_hdr &&
            hdr_is_gso(iov_byte(iov, iovcnt, offsetof(struct virtio_net_hdr_v1, gso_type))))
            q->stats.tx_gso++;
        return VMM_OK;
    }
    /* 第一次失败给出原因（最常见的是接口没 up：EIO），之后只计数，否则
     * guest 每发一帧就打一行 */
    if (q->stats.tx_errors++ == 0) {
        if (n < 0)
            vmm_warn("netdev %s: write to TAP %s failed: %s (further failures "
                     "are only counted)", nd->id, nd->ifname, strerror(errno));
        else
            vmm_warn("netdev %s: short write to TAP %s: %zd of %zu bytes",
                     nd->id, nd->ifname, n, want);
    }
    return VMM_ERR_SYS;
}

int netdev_set_offload(struct netdev *nd, unsigned tun_flags)
{
    if (!nd->fe.vnet_hdr) {
        vmm_err("netdev %s: offloads need virtio net headers", nd->id);
        return VMM_ERR_INVAL;
    }
    /* 设置记在接口上，用哪个队列的 fd 都一样；摘下的队列 fd 也能用
     * （它仍连着接口，tun_get 不为 NULL） */
    if (ioctl(nd->q[0].fd, TUNSETOFFLOAD, (unsigned long)tun_flags) < 0) {
        int e = errno;

        vmm_err("netdev %s: TUNSETOFFLOAD 0x%x on TAP %s: %s", nd->id, tun_flags,
                nd->ifname, strerror(e));
        return e == EINVAL ? VMM_ERR_INVAL : VMM_ERR_SYS;
    }
    return VMM_OK;
}

int netdev_set_rx_filter(struct netdev *nd, bool allmulti, const uint8_t (*addrs)[6],
                         unsigned n)
{
    struct tun_filter *f;
    int r;

    /* 还没打开：tap_open 打开之后就是不过滤，前端的复位状态也是不过滤 */
    if (nd->q[0].fd < 0)
        return VMM_OK;
    f = calloc(1, sizeof(*f) + n * sizeof(f->addr[0]));
    if (!f)
        return VMM_ERR_NOMEM;
    f->flags = allmulti ? TUN_FLT_ALLMULTI : 0;
    f->count = (uint16_t)n;
    if (n)
        memcpy(f->addr, addrs, n * sizeof(f->addr[0]));
    r = ioctl(nd->q[0].fd, TUNSETTXFILTER, f);
    if (r < 0)
        vmm_err("netdev %s: TUNSETTXFILTER with %u addresses on TAP %s: %s", nd->id, n,
                nd->ifname, strerror(errno));
    free(f);
    return r < 0 ? VMM_ERR_SYS : VMM_OK;
}

int netdev_rx_drain(struct netdev *nd)
{
    /* 队列里的帧数不超过接口的发送队列长度，读过这么多之后剩下的都是新到的。
     * 不能只等 EAGAIN：host 一直在发时读不空 */
    int left, len = tap_queue_len(nd->id, nd->ifname);
    unsigned i, dropped = 0;

    if (len < 0)
        return VMM_ERR_SYS;
    for (i = 0; i < nd->nr_queues; i++) {
        struct netdev_queue *q = &nd->q[i];

        for (left = len; left > 0; left--, dropped++) {
            if (read(q->fd, q->rxbuf, sizeof(q->rxbuf)) < 0)
                break;
        }
        if (left > 0 && errno != EAGAIN) {
            vmm_err("netdev %s: read from TAP %s queue %u failed: %s", nd->id, nd->ifname, i,
                    strerror(errno));
            return VMM_ERR_SYS;
        }
    }
    vmm_dbg("netdev %s: drained %u frames from the TAP", nd->id, dropped);
    return VMM_OK;
}

void netdev_rx_resume(struct netdev *nd, unsigned qi)
{
    struct netdev_queue *q = &nd->q[qi];
    uint64_t one = 1;

    if (!__atomic_exchange_n(&q->rx_blocked, false, __ATOMIC_SEQ_CST))
        return;
    /* eventfd 只在计数将要溢出时写失败，这里每次只加 1 */
    if (write(q->wake_fd, &one, sizeof(one)) != sizeof(one))
        vmm_err("netdev %s: write(wake eventfd): %s, receive path of queue %u "
                "stays paused", nd->id, strerror(errno), qi);
}

struct netdev_stats netdev_total(const struct netdev *nd)
{
    struct netdev_stats t = { 0 };
    unsigned i;

    for (i = 0; i < nd->nr_queues; i++) {
        const struct netdev_stats *s = &nd->q[i].stats;

        t.rx_frames  += s->rx_frames;
        t.rx_bytes   += s->rx_bytes;
        t.rx_dropped += s->rx_dropped;
        t.rx_errors  += s->rx_errors;
        t.rx_pauses  += s->rx_pauses;
        t.tx_frames  += s->tx_frames;
        t.tx_bytes   += s->tx_bytes;
        t.tx_errors  += s->tx_errors;
        t.rx_gso     += s->rx_gso;
        t.tx_gso     += s->tx_gso;
    }
    return t;
}

void netdev_close(struct netdev *nd)
{
    struct netdev_stats t = netdev_total(nd);
    unsigned i;

    if (nd->fe.close)
        nd->fe.close(nd->opaque);
    netdev_set_rss(nd, NULL);
    rss_steer_close(&nd->steer);
    if (nd->q[0].fd < 0)
        return;
    if (nd->vhost) {
        vmm_info("netdev %s: frames went through vhost-net and were not counted here", nd->id);
        close_queues(nd);
        return;
    }
    /* 暂停次数说明前端的环满过几次（rx_pause()）。后端流控有没有真的被
     * 用到只有这里看得到：帧在 TAP 队列里等着，guest 侧没有对应的计数 */
    vmm_info("netdev %s: rx %llu frames, %llu dropped by the NIC, %llu pauses, %llu errors; "
             "tx %llu frames, %llu errors",
             nd->id, (unsigned long long)t.rx_frames,
             (unsigned long long)t.rx_dropped,
             (unsigned long long)t.rx_pauses,
             (unsigned long long)t.rx_errors,
             (unsigned long long)t.tx_frames,
             (unsigned long long)t.tx_errors);
    if (nd->fe.vnet_hdr)
        vmm_info("netdev %s: gso frames rx %llu, tx %llu", nd->id,
                 (unsigned long long)t.rx_gso,
                 (unsigned long long)t.tx_gso);
    /* 每个队列各收发了多少，看得出内核把流分到了哪些队列 */
    for (i = 0; nd->nr_queues > 1 && i < nd->nr_queues; i++)
        vmm_info("netdev %s: queue %u rx %llu frames, tx %llu frames", nd->id, i,
                 (unsigned long long)nd->q[i].stats.rx_frames,
                 (unsigned long long)nd->q[i].stats.tx_frames);
    close_queues(nd);
}
