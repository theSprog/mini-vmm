/* src/net/netdev.c — --netdev 的解析、前后端连接、帧收发与 RX 流控
 *
 * 接口约定和生命周期见 include/net/netdev.h，和后端类型之间的接口见 include/net/netdev_impl.h。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev_impl.h"

static const struct netdev_ops *const netdev_types[] = {
    &netdev_tap_ops,
    &netdev_user_ops,
    &netdev_stream_ops,
    &netdev_dgram_ops,
    &netdev_vhost_user_ops,
    &netdev_af_xdp_ops,
};

#define NR_TYPES  (sizeof(netdev_types) / sizeof(netdev_types[0]))

void netdev_list_types(FILE *f)
{
    size_t i;

    fprintf(f, "Available --netdev types:\n");
    for (i = 0; i < NR_TYPES; i++)
        fprintf(f, "  %-12s %s\n", netdev_types[i]->type, netdev_types[i]->help);
    fprintf(f, "Every type whose frames pass this process takes pcap=FILE, which records them for\n"
               "tcpdump or Wireshark, and the properties of a bad link in both directions: loss,\n"
               "duplicate, corrupt and reorder (percent), delay (ms), rate (Mbit/s), queue (frames), "
               "seed\n");
}

static const struct netdev_ops *find_type(const char *arg, const char *type)
{
    size_t i;

    if (!type) {
        vmm_err("--netdev %s: missing type (see --netdev help)", arg);
        return NULL;
    }
    for (i = 0; i < NR_TYPES; i++)
        if (!strcmp(netdev_types[i]->type, type))
            return netdev_types[i];
    vmm_err("--netdev %s: unknown type '%s' (see --netdev help)", arg, type);
    return NULL;
}

bool netdev_is_outside(const struct netdev *nd)
{
    return nd->vhost || !nd->ops->open;
}

/* 公共部分的 pcap=。放在类型自己的属性之后，因为要看 vhost= */
static int parse_pcap(struct netdev *nd, const struct opts *o)
{
    const char *path = opts_get(o, "pcap");

    if (!path)
        return VMM_OK;
    if (!path[0] || strlen(path) >= sizeof(nd->pcap_path)) {
        vmm_err("--netdev %s: pcap must be a path of 1 to %zu characters", nd->arg,
                sizeof(nd->pcap_path) - 1);
        return VMM_ERR_INVAL;
    }
    if (netdev_is_outside(nd)) {
        vmm_err("--netdev %s: pcap= does not work with %s, the frames do not pass this process; "
                "%s instead", nd->arg, nd->vhost ? "vhost=on" : nd->ops->type,
                nd->vhost ? "run tcpdump on the interface" : "let the back end record them");
        return VMM_ERR_INVAL;
    }
    memcpy(nd->pcap_path, path, strlen(path) + 1);
    return VMM_OK;
}

/* 坏线路的每一帧都要是线上真实的一帧：交给别的处理方的帧不经过本进程，多个队列就不是一条线了。它
 * 接在网卡和后端的 fd 之间，所以帧还得能从 fd 里读出来 */
static int parse_link(struct netdev *nd, const struct opts *o)
{
    if (link_parse(o, &nd->link, &nd->has_link) != VMM_OK)
        return VMM_ERR_INVAL;
    if (nd->has_link && (netdev_is_outside(nd) || nd->nr_queues > 1 || nd->ops->recv)) {
        vmm_err("--netdev %s: the properties of a bad link work neither with vhost=on, "
                "vhost-user or af-xdp nor with several queues", nd->arg);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

/* 队列的个数和类型自己的状态都跟在后面，一次 free() 就能全部释放 */
static struct netdev *alloc_netdev(const struct netdev_ops *ops, unsigned queues)
{
    const size_t align = _Alignof(max_align_t);
    size_t size = sizeof(struct netdev) + queues * sizeof(struct netdev_queue);
    struct netdev *nd;

    size = (size + align - 1) / align * align;
    nd = calloc(1, size + ops->priv_size);
    if (nd)
        nd->priv = (uint8_t *)nd + size;
    return nd;
}

int netdev_parse(const char *arg, struct netdev **out)
{
    const struct netdev_ops *ops;
    struct netdev *nd = NULL;
    unsigned queues, i;
    const char *id;
    struct opts o;
    int r;

    r = opts_parse(&o, "--netdev", arg, "type");
    if (r != VMM_OK)
        return r;

    r = VMM_ERR_INVAL;
    ops = find_type(arg, opts_get(&o, "type"));
    if (!ops || opts_check_keys(&o, ops->props) != VMM_OK)
        goto out;
    id = opts_require(&o, "id");
    if (!id || backend_check_id("--netdev", arg, id) != VMM_OK)
        goto out;
    /* 只有一个队列的类型不接受 queues=，这里取到的是默认值 */
    if (opts_get_uint(&o, "queues", 1, NETDEV_MAX_QUEUES, 1, &queues) != VMM_OK)
        goto out;

    nd = alloc_netdev(ops, queues);
    if (!nd) {
        r = VMM_ERR_NOMEM;
        goto out;
    }
    memcpy(nd->id, id, strlen(id) + 1);
    nd->arg = arg;
    nd->ops = ops;
    nd->nr_queues = nd->nr_attached = queues;
    for (i = 0; i < queues; i++) {
        nd->q[i].nd = nd;
        nd->q[i].index = i;
        nd->q[i].fd = -1;
        nd->q[i].wake_fd = -1;
        pthread_mutex_init(&nd->q[i].events_lock, NULL);
    }
    nd->pcap.fd = -1;
    r = ops->parse(nd, &o);
    if (r == VMM_OK)
        r = parse_pcap(nd, &o);
    if (r == VMM_OK)
        r = parse_link(nd, &o);
    if (r != VMM_OK) {
        free(nd);
        goto out;
    }
    *out = nd;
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

/* 把 q->frame 上挂着的那一帧交给前端。前端没空间时返回 false，帧继续挂着 */
static bool rx_deliver(struct netdev_queue *q)
{
    struct netdev *nd = q->nd;
    size_t len = q->pending_len;
    enum netdev_rx_result r = nd->fe.receive(nd->opaque, q->index, q->frame, len);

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
        hdr_is_gso(((const struct virtio_net_hdr_v1 *)q->frame)->gso_type))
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

/* 帧前面不属于线上内容的字节数 */
static size_t hdr_len(const struct netdev *nd)
{
    return nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
}

static void set_polling(struct netdev_queue *q, uint32_t event, bool on)
{
    pthread_mutex_lock(&q->events_lock);
    q->events = on ? q->events | event : q->events & ~event;
    /* 失败只可能是 fd 已经不在 epoll 里（读出错后已删除），没有别的补救 */
    evl_mod(q->loop, q->fd, q->events);
    pthread_mutex_unlock(&q->events_lock);
}

static void rx_set_polling(struct netdev_queue *q, bool on)
{
    set_polling(q, EPOLLIN, on);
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
    /* 后端总是先写网络头（TAP 是 tun_put_user），短于网络头只可能是 TAP
     * 的设置被别人改了 */
    if ((size_t)n < hdr_len(nd)) {
        vmm_warn("netdev %s: dropped a %zd-byte read, shorter than the "
                 "virtio net header", nd->id, n);
        q->stats.rx_errors++;
        return false;
    }
    return true;
}

static ssize_t read_frame(struct netdev_queue *q)
{
    if (q->nd->ops->recv)
        return q->nd->ops->recv(q->nd, q->index, &q->frame);
    q->frame = q->rxbuf;
    return read(q->fd, q->rxbuf, sizeof(q->rxbuf));
}

/* 读一批帧交给前端。返回之前由调用方调 rx_batch_end */
static void rx_read_batch(struct netdev_queue *q)
{
    struct netdev *nd = q->nd;
    int i;

    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        if (!q->pending_len) {
            ssize_t n = read_frame(q);

            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    return;
                /* 典型情况是接口被 "ip link del" 删掉了（EBADFD，poll
                 * 报 EPOLLERR）。不删 fd 的话水平触发会无限重报 */
                vmm_err("netdev %s: reading a frame from queue %u failed: %s, "
                        "receive path stopped", nd->id, q->index, strerror(errno));
                q->stats.rx_errors++;
                evl_del(q->loop, q->fd);
                return;
            }
            if (n == 0)
                return;
            if (!rx_frame_ok(q, n))
                continue;
            q->pending_len = (size_t)n;
            if (nd->pcap_path[0])
                pcap_frame(&nd->pcap, &(struct iovec){ (void *)q->frame, (size_t)n }, 1,
                           hdr_len(nd));
        }
        if (!rx_deliver(q)) {
            rx_pause(q);
            return;
        }
    }
}

void netdev_send_end(struct netdev *nd, unsigned qi)
{
    if (nd->ops->send_end && nd->ops->send_end(nd, qi))
        set_polling(&nd->q[qi], EPOLLOUT, true);
}

void netdev_retry_send(struct netdev *nd, unsigned qi)
{
    /* 先关再通知：前端马上接着发，再次装不下时会重新打开 */
    set_polling(&nd->q[qi], EPOLLOUT, false);
    netdev_send_end(nd, qi);
    if (nd->fe.tx_ready)
        nd->fe.tx_ready(nd->opaque, qi);
}

static void netdev_on_queue(void *opaque, int fd, uint32_t events)
{
    struct netdev_queue *q = opaque;

    (void)fd;
    if (events & EPOLLOUT) {
        netdev_retry_send(q->nd, q->index);
    }
    if (events & ~(uint32_t)EPOLLOUT) {
        rx_read_batch(q);
        rx_batch_end(q);
    }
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
    q->events = EPOLLIN;
    r = evl_add(q->loop, q->fd, q->events, netdev_on_queue, q);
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
    if (netdev_is_outside(nd) && !nd->fe.outside) {
        vmm_err("netdev %s: %s needs a virtio NIC, the other side only speaks virtqueues", nd->id,
                nd->vhost ? "vhost=on" : nd->ops->type);
        return VMM_ERR_INVAL;
    }
    if (!nd->ops->open)
        return VMM_OK;
    for (i = 0; i < nd->nr_queues; i++)
        if (!nd->q[i].loop)
            nd->q[i].loop = loop;
    if (nd->pcap_path[0] && pcap_open(&nd->pcap, nd->id, nd->pcap_path) != VMM_OK)
        return VMM_ERR_SYS;
    r = nd->ops->open(nd, fds);
    if (r != VMM_OK) {
        pcap_close(&nd->pcap);
        return r;
    }
    if (nd->has_link)
        r = link_relay_open(&nd->relay, &nd->link, nd->id, nd->q[0].loop, hdr_len(nd), &fds[0]);
    if (r != VMM_OK)
        goto fail;
    for (i = 0; i < nd->nr_queues; i++)
        nd->q[i].fd = fds[i];
    for (i = 0; i < nd->nr_queues && !nd->vhost; i++) {
        r = register_queue(&nd->q[i]);
        if (r != VMM_OK) {
            unregister_queues(nd, i);
            goto fail;
        }
    }
    /* 打开之后全部队列都挂着 */
    nd->nr_attached = nd->nr_queues;
    r = netdev_set_queues(nd, want);
    if (r == VMM_OK)
        return VMM_OK;
    if (!nd->vhost)
        unregister_queues(nd, nd->nr_queues);
fail:
    if (nd->ops->close)
        nd->ops->close(nd);
    close_queues(nd);
    link_relay_close(nd->relay);
    nd->relay = NULL;
    pcap_close(&nd->pcap);
    return r;
}

int netdev_set_queues(struct netdev *nd, unsigned n)
{
    if (n < 1 || n > nd->nr_queues) {
        vmm_err("netdev %s: %u queues requested, it has %u", nd->id, n,
                nd->nr_queues);
        return VMM_ERR_INVAL;
    }
    if (nd->q[0].fd < 0) {
        nd->nr_attached = n;
        return VMM_OK;
    }
    /* 挂上从低往高、摘下从高往低，任何时刻挂着的都是前 nr_attached 个 */
    while (nd->nr_attached < n) {
        if (nd->ops->set_queue(nd, nd->nr_attached, true) != VMM_OK)
            return VMM_ERR_SYS;
        nd->nr_attached++;
    }
    while (nd->nr_attached > n) {
        if (nd->ops->set_queue(nd, nd->nr_attached - 1, false) != VMM_OK)
            return VMM_ERR_SYS;
        nd->nr_attached--;
    }
    vmm_dbg("netdev %s: %u of %u queues attached", nd->id, n, nd->nr_queues);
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

bool netdev_has_offload(const struct netdev *nd)
{
    /* 没有分段的帧在坏线路上只会遇到一次丢失或损坏，而且一帧长过了线路的队列 */
    return nd->ops->set_offload != NULL && !nd->has_link;
}

int netdev_set_offload(struct netdev *nd, unsigned tun_flags)
{
    if (!nd->fe.vnet_hdr) {
        vmm_err("netdev %s: offloads need virtio net headers", nd->id);
        return VMM_ERR_INVAL;
    }
    if (netdev_has_offload(nd))
        return nd->ops->set_offload(nd, tun_flags);
    /* 不会交出用了 offload 的帧，全部关掉就是它本来的状态 */
    if (!tun_flags)
        return VMM_OK;
    vmm_err("netdev %s: '%s' has no offloads", nd->id, nd->ops->type);
    return VMM_ERR_INVAL;
}

/* 后端收不下，帧退回给前端。没有登记 tx_ready 的前端不会再发一次，对它来说是丢了 */
static bool is_refusal(const struct netdev *nd, ssize_t written)
{
    return written < 0 && errno == EAGAIN && nd->fe.tx_ready;
}

static ssize_t do_write(struct netdev_queue *q, const struct iovec *iov, int iovcnt)
{
    if (q->nd->ops->send)
        return q->nd->ops->send(q->nd, q->index, iov, iovcnt);
    return writev(q->fd, iov, iovcnt);
}

/* 一次 write 就是一帧，不存在“写了一半再补”。被退回的帧不记进 pcap，它再来的时候才记；前端也可能不再
 * 发它（例如驱动复位了网卡），下一帧就是另一帧 */
static ssize_t write_frame(struct netdev_queue *q, const struct iovec *iov, int iovcnt)
{
    struct netdev *nd = q->nd;
    ssize_t n;
    int err;

    if (!nd->pcap_path[0])
        return do_write(q, iov, iovcnt);
    pthread_mutex_lock(&nd->pcap.lock);
    n = do_write(q, iov, iovcnt);
    err = errno;
    if (!is_refusal(nd, n))
        pcap_frame_locked(&nd->pcap, iov, iovcnt, hdr_len(nd));
    pthread_mutex_unlock(&nd->pcap.lock);
    errno = err;
    return n;
}

int netdev_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt)
{
    struct netdev_queue *q = &nd->q[qi];
    size_t want = 0;
    ssize_t n;
    int i;

    for (i = 0; i < iovcnt; i++)
        want += iov[i].iov_len;
    n = write_frame(q, iov, iovcnt);
    if (is_refusal(nd, n)) {
        q->stats.tx_pauses++;
        set_polling(q, EPOLLOUT, true);
        return NETDEV_TX_FULL;
    }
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
            vmm_warn("netdev %s: sending a frame failed: %s (further failures "
                     "are only counted)", nd->id, strerror(errno));
        else
            vmm_warn("netdev %s: short write of a frame: %zd of %zu bytes",
                     nd->id, n, want);
    }
    return VMM_ERR_SYS;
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
        t.tx_pauses  += s->tx_pauses;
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
    if (nd->ops->close)
        nd->ops->close(nd);
    link_relay_close(nd->relay);
    nd->relay = NULL;
    pcap_close(&nd->pcap);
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
             "tx %llu frames, %llu pauses, %llu errors",
             nd->id, (unsigned long long)t.rx_frames,
             (unsigned long long)t.rx_dropped,
             (unsigned long long)t.rx_pauses,
             (unsigned long long)t.rx_errors,
             (unsigned long long)t.tx_frames,
             (unsigned long long)t.tx_pauses,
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
