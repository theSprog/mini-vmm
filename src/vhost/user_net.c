/* src/vhost/user_net.c — 收发队列交给 vhost-user 后端的网卡，见 include/vhost/user_net.h */
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "vhost/user_net.h"
#include "virtio/net.h"

#define BIT(n) (1ULL << (n))

/* 由处理帧的一方实现，后端没有的不能提供 */
#define FRAME_FEATURES                                                        \
    (BIT(VIRTIO_NET_F_CSUM) | BIT(VIRTIO_NET_F_GUEST_CSUM) |                  \
     BIT(VIRTIO_NET_F_GUEST_TSO4) | BIT(VIRTIO_NET_F_GUEST_TSO6) |            \
     BIT(VIRTIO_NET_F_HOST_TSO4) | BIT(VIRTIO_NET_F_HOST_TSO6) |              \
     BIT(VIRTIO_NET_F_MRG_RXBUF) | BIT(VIRTIO_NET_F_MQ))

#define RING_FEATURES (BIT(VIRTIO_RING_F_INDIRECT_DESC) | BIT(VIRTIO_RING_F_EVENT_IDX))

static struct vhost_user_net *to_net(struct virtio_net_handler *h)
{
    return (struct vhost_user_net *)h;
}

/* 后端断开之后，网卡是一块拔了网线的网卡，对它的操作都照常成功 */
static int unless_dead(const struct vhost_user_net *u, int r)
{
    return u->vu.dead ? VMM_OK : r;
}

static int un_set_features(struct virtio_net_handler *h, uint64_t f)
{
    struct vhost_user_net *u = to_net(h);

    return unless_dead(u, vhost_user_set_features(&u->vu, f & u->vu.features));
}

static void un_stop(struct virtio_net_handler *h)
{
    struct vhost_user_net *u = to_net(h);
    unsigned qi;

    for (qi = 0; qi < 2 * u->pairs; qi++) {
        vhost_user_ring_stop(&u->vu, qi);
        virtio_queue_set_offloaded(&u->n->vd, qi, false);
    }
    u->pairs = 0;
}

static int un_start(struct virtio_net_handler *h, unsigned pairs, unsigned rx_pairs)
{
    struct vhost_user_net *u = to_net(h);
    struct virtio_dev *vd = &u->n->vd;
    int r = VMM_OK;
    unsigned qi;

    u->pairs = pairs;
    for (qi = 0; qi < 2 * pairs; qi++)
        virtio_queue_set_offloaded(vd, qi, true);
    for (qi = 0; qi < 2 * pairs && r == VMM_OK && !u->vu.dead; qi++)
        if (vd->queues[qi].enabled)
            r = vhost_user_ring_start(&u->vu, qi, (qi & 1) || qi / 2 < rx_pairs);
    r = unless_dead(u, r);
    if (r != VMM_OK)
        un_stop(h);
    return r;
}

static int un_set_rx(struct virtio_net_handler *h, unsigned rx_pairs)
{
    struct vhost_user_net *u = to_net(h);
    int r = VMM_OK;
    unsigned p;

    for (p = 0; p < u->pairs && r == VMM_OK; p++)
        if (u->vu.ring[2 * p].started)
            r = vhost_user_ring_enable(&u->vu, 2 * p, p < rx_pairs);
    return unless_dead(u, r);
}

static void un_irq_routing_changed(struct virtio_net_handler *h)
{
    vhost_user_irq_routing_changed(&to_net(h)->vu);
}

static const struct virtio_net_handler_ops un_ops = {
    .set_features        = un_set_features,
    .start               = un_start,
    .stop                = un_stop,
    .set_rx              = un_set_rx,
    .irq_routing_changed = un_irq_routing_changed,
};

static void un_lost(struct vhost_user *vu)
{
    virtio_net_link_down((struct virtio_net *)vu->vd);
}

static int check_pairs(struct vhost_user_net *u)
{
    uint64_t max = 1;

    if ((u->vu.features & BIT(VIRTIO_NET_F_MQ)) &&
        vhost_user_max_queues(&u->vu, &max) != VMM_OK)
        return VMM_ERR_SYS;
    if (u->n->max_pairs <= max)
        return VMM_OK;
    vmm_err("%s: %u queue pairs requested, the vhost-user back end %s has %llu", u->n->vd.name,
            u->n->max_pairs, u->vu.path, (unsigned long long)max);
    return VMM_ERR_INVAL;
}

int vhost_user_net_open(struct vhost_user_net *u, const char *path, struct virtio_net *n,
                        struct vmm_vm *vm, struct event_loop *loop)
{
    struct virtio_dev *vd = &n->vd;
    int r;

    u->h.ops = &un_ops;
    u->n = n;
    u->vu.vd = vd;
    u->vu.lost = un_lost;
    r = vhost_user_connect(&u->vu, path, vm, false);
    if (r != VMM_OK)
        return r;
    r = check_pairs(u);
    if (r == VMM_OK)
        r = vhost_user_attach(&u->vu, 2 * n->max_pairs, vm, loop);
    if (r != VMM_OK) {
        vhost_user_disconnect(&u->vu);
        return r;
    }
    vd->dev_features &= ~FRAME_FEATURES | u->vu.features;
    vd->dev_features &= ~BIT(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS);
    vd->core_features_off = RING_FEATURES & ~u->vu.features;
    vmm_info("%s: %u queue pair%s handled by the vhost-user back end %s (pid %d), "
             "features 0x%llx", vd->name, n->max_pairs, n->max_pairs > 1 ? "s" : "", path,
             (int)u->vu.pid, (unsigned long long)u->vu.features);
    return VMM_OK;
}
