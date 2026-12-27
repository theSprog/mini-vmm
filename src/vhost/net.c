/* src/vhost/net.c — 把收发队列交给 vhost-net，设计见 include/vhost/net.h */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "vhost/net.h"
#include "virtio/virtio.h"

#define VHOST_NET_PATH "/dev/vhost-net"
#define BIT(n)         (1ULL << (n))

/* 由队列的处理方实现的 feature，驱动接受了哪几位就告诉 vhost。提供给 guest 的
 * 正是这几位加上不涉及环的 feature，所以 vhost 必须全都支持 */
#define VQ_FEATURES (BIT(VIRTIO_F_VERSION_1) | BIT(VIRTIO_RING_F_INDIRECT_DESC) |      \
                     BIT(VIRTIO_RING_F_EVENT_IDX) | BIT(VIRTIO_NET_F_MRG_RXBUF))

static struct vhost_net *to_vn(struct virtio_net_handler *h)
{
    return (struct vhost_net *)h;
}

/* ------------------------------------------------------------------ */
/* 启动与停止                                                          */
/* ------------------------------------------------------------------ */

static int set_backend(struct vhost_net_vq *q, bool on)
{
    struct vhost_vring_file f = {
        .index = q->q.index,
        .fd    = on ? q->vn->nd->q[q->q.call.qi / 2].fd : -1,
    };

    if (q->running == on)
        return VMM_OK;
    if (vhost_ioctl(q->q.in->fd, VHOST_NET_SET_BACKEND, &f, q->vn->vd->name,
                    "VHOST_NET_SET_BACKEND") != VMM_OK)
        return VMM_ERR_SYS;
    q->running = on;
    return VMM_OK;
}

static int vn_set_rx(struct virtio_net_handler *h, unsigned rx_pairs)
{
    struct vhost_net *vn = to_vn(h);
    unsigned p;

    for (p = 0; p < vn->nr_pairs; p++)
        if (vn->vq[2 * p].q.ready && set_backend(&vn->vq[2 * p], p < rx_pairs) != VMM_OK)
            return VMM_ERR_SYS;
    return VMM_OK;
}

static void vn_stop(struct virtio_net_handler *h)
{
    struct vhost_net *vn = to_vn(h);
    unsigned qi;

    for (qi = 0; qi < 2 * vn->nr_pairs; qi++) {
        /* 停不下来时内核还会写 guest 内存，没有补救办法，日志已经记下 */
        set_backend(&vn->vq[qi], false);
        vhost_vq_take_back(&vn->vq[qi].q);
    }
}

static int start_all(struct vhost_net *vn, unsigned pairs, unsigned rx_pairs)
{
    uint64_t f = vn->vd->driver_features & VQ_FEATURES;
    unsigned qi;

    for (qi = 0; qi < 2 * pairs; qi++) {
        struct vhost_vq *q = &vn->vq[qi].q;

        if (q->index == 0 && vhost_ioctl(q->in->fd, VHOST_SET_FEATURES, &f, vn->vd->name,
                                         "VHOST_SET_FEATURES") != VMM_OK)
            return VMM_ERR_SYS;
        if (vhost_vq_hand_over(q) != VMM_OK)
            return VMM_ERR_SYS;
    }
    /* DRIVER_OK 之前到达的帧丢掉：设备那时还没工作，而且它们可能带着上一次
     * 协商的 offload */
    if (netdev_rx_drain(vn->nd) != VMM_OK)
        return VMM_ERR_SYS;
    for (qi = 1; qi < 2 * pairs; qi += 2)
        if (vn->vq[qi].q.ready && set_backend(&vn->vq[qi], true) != VMM_OK)
            return VMM_ERR_SYS;
    return vn_set_rx(&vn->h, rx_pairs);
}

static int vn_start(struct virtio_net_handler *h, unsigned pairs, unsigned rx_pairs)
{
    struct vhost_net *vn = to_vn(h);
    int r = start_all(vn, pairs, rx_pairs);

    if (r != VMM_OK) {
        vn_stop(h);
        return r;
    }
    vmm_dbg("%s: vhost-net runs %u queue pairs, receiving on %u", vn->vd->name, pairs,
            rx_pairs);
    return VMM_OK;
}

static void vn_irq_routing_changed(struct virtio_net_handler *h)
{
    struct vhost_net *vn = to_vn(h);
    unsigned qi;

    for (qi = 0; qi < 2 * vn->nr_pairs; qi++)
        if (vn->vq[qi].q.ready)
            vhost_call_sync(&vn->vq[qi].q.call);
}

/* ------------------------------------------------------------------ */
/* 错误通知                                                            */
/* ------------------------------------------------------------------ */

static void on_vring_error(struct vhost_vq *q, unsigned avail_idx)
{
    struct virtio_dev *vd = q->call.vd;

    vmm_guest_warn("%s: vhost-net cannot process queue %u at avail index %u "
                   "(invalid ring contents, or the TAP is gone)", vd->name, q->call.qi,
                   avail_idx);
    vn_stop(&((struct vhost_net_vq *)q)->vn->h);
    virtio_device_error(vd, "vhost-net reported an error");
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

static void vn_close(struct virtio_net_handler *h)
{
    struct vhost_net *vn = to_vn(h);
    unsigned p;

    /* 关闭 fd 就停下：vhost_net_release 先摘后端、等线程做完手上的事 */
    for (p = 0; p < vn->nr_pairs; p++) {
        close(vn->in[p].fd);
        vn->in[p].fd = -1;
    }
    vn->nr_pairs = 0;
}

static const struct virtio_net_handler_ops vn_ops = {
    .start               = vn_start,
    .stop                = vn_stop,
    .set_rx              = vn_set_rx,
    .irq_routing_changed = vn_irq_routing_changed,
    .close               = vn_close,
};

int vhost_net_init(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                   const int *fds, struct vmm_vm *vm, struct event_loop *loop)
{
    unsigned p, i;
    int r = VMM_OK;

    vn->h.ops = &vn_ops;
    vn->vd = vd;
    vn->nd = nd;
    vn->nr_pairs = nd->nr_queues;
    for (p = 0; p < vn->nr_pairs && r == VMM_OK; p++) {
        r = vhost_instance_setup(&vn->in[p], fds[p], vd->name, vm, VQ_FEATURES, NULL);
        for (i = 0; i < 2 && r == VMM_OK; i++) {
            vn->vq[2 * p + i].vn = vn;
            r = vhost_vq_init(&vn->vq[2 * p + i].q, vd, 2 * p + i, &vn->in[p], i,
                              on_vring_error, loop);
        }
    }
    if (r == VMM_OK)
        vmm_info("%s: %u queue pair%s handled by vhost-net", vd->name, vn->nr_pairs,
                 vn->nr_pairs > 1 ? "s" : "");
    return r;
}

int vhost_net_open(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                   struct vmm_vm *vm, struct event_loop *loop)
{
    int fds[NETDEV_MAX_QUEUES] = { -1 }, r = VMM_OK;
    unsigned n;

    for (n = 0; n < nd->nr_queues; n++) {
        fds[n] = open(VHOST_NET_PATH, O_RDWR | O_CLOEXEC);
        if (fds[n] < 0) {
            vmm_err("netdev %s: cannot open %s: %s (vhost=on needs the vhost_net module and "
                    "read-write access to it)", nd->id, VHOST_NET_PATH, strerror(errno));
            r = VMM_ERR_SYS;
            break;
        }
    }
    if (r == VMM_OK)
        r = vhost_net_init(vn, vd, nd, fds, vm, loop);
    while (r != VMM_OK && n--)
        close(fds[n]);
    return r;
}
