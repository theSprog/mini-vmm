/* src/virtio/net_device.c — --device virtio-net-pci / virtio-net-mmio，网卡的语义见
 * include/virtio/net.h */
#include <stdlib.h>
#include <string.h>
#include <linux/if_ether.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "net/netdev.h"
#include "vhost/net.h"
#include "vhost/user_net.h"
#include "vhost/vdpa.h"
#include "virtio/bind.h"
#include "virtio/net.h"

/* vdpa= 时网卡整个由 vDPA 设备提供（vhost/vdpa.h），net 不用；vhost 只在 netdev
 * 的 vhost=on 时用，user 只在 netdev 是 vhost-user 时用 */
struct net_glue {
    struct virtio_bind bind;
    struct virtio_net  net;
    union {
        struct vhost_net      vhost;
        struct vhost_user_net user;
    };
    uint8_t            mac[ETH_ALEN];
    bool               rss, hash;
    char              *vdpa_path;
    struct vdpa_dev    vdpa;
};

static const struct netdev_frontend net_frontend = {
    .receive      = virtio_net_receive,
    .rx_batch_end = virtio_net_rx_batch_end,
    .tx_ready     = virtio_net_tx_ready,
    .close        = virtio_net_backend_close,
    .outside      = true,
    .vnet_hdr     = true,
};

static int net_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    const char *vdpa = opts_get(o, "vdpa");
    struct net_glue *d;
    uint8_t mac[ETH_ALEN];

    /* MAC、分流和收发帧的去处都由 vDPA 设备决定 */
    if (vdpa && (opts_get(o, "netdev") || opts_get(o, "mac") || opts_get(o, "rss") ||
                 opts_get(o, "hash"))) {
        vmm_err("%s: vdpa= takes the NIC from the vDPA device, "
                "netdev=, mac=, rss= and hash= do not apply", name);
        return VMM_ERR_INVAL;
    }
    if (vdpa && opts_get(o, "iothreads")) {
        vmm_err("%s: iothreads= does not apply, the vDPA device processes the queues", name);
        return VMM_ERR_INVAL;
    }
    if ((!vdpa && !opts_require(o, "netdev")) ||
        opts_get_mac(o, "mac", VIRTIO_NET_DEFAULT_MAC, mac) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK ||
        opts_get_bool(o, "rss", false, &d->rss) != VMM_OK ||
        opts_get_bool(o, "hash", false, &d->hash) != VMM_OK ||
        (vdpa && !(d->vdpa_path = strdup(vdpa)))) {
        free(d);
        return VMM_ERR_INVAL;
    }
    memcpy(d->mac, mac, ETH_ALEN);
    *dev = d;
    return VMM_OK;
}

static int net_pci_create(const struct opts *o, void **dev)
{
    return net_create(o, dev, VIRTIO_BIND_PCI, "virtio-net-pci");
}

static int net_mmio_create(const struct opts *o, void **dev)
{
    return net_create(o, dev, VIRTIO_BIND_MMIO, "virtio-net-mmio");
}

/* 命令行给的组合能不能用。能不能用取决于 netdev=，解析 --device 时还不知道它 */
static int net_check(const struct net_glue *d, const struct vmm_device *dev)
{
    const char *name = d->bind.name, *id = dev->net->id;
    bool outside = netdev_is_outside(dev->net);
    const char *who = dev->net->vhost ? "vhost=on on" : "vhost-user as";

    if (dev->net->nr_queues > VIRTIO_NET_MAX_PAIRS) {
        vmm_err("%s: netdev %s has %u queues, at most %u queue pairs fit", name, id,
                dev->net->nr_queues, VIRTIO_NET_MAX_PAIRS);
        return VMM_ERR_INVAL;
    }
    if (outside && d->bind.packed) {
        vmm_err("%s: packed=on does not work with %s netdev %s, the queues are handed over as "
                "split virtqueues", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && dev->nr_iothreads) {
        vmm_err("%s: iothreads= does not work with %s netdev %s, this process does not "
                "process the queues", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && d->hash) {
        vmm_err("%s: hash=on does not work with %s netdev %s, whoever processes the queues "
                "does not fill in the hash", name, who, id);
        return VMM_ERR_INVAL;
    }
    if (outside && !dev->net->vhost && d->rss) {
        vmm_err("%s: rss=on does not work with vhost-user as netdev %s, the back end chooses "
                "the queue of each packet", name, id);
        return VMM_ERR_INVAL;
    }
    if (d->rss && dev->net->nr_queues == 1) {
        vmm_err("%s: rss=on needs more than one queue, set queues= on netdev %s", name, id);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static int net_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct net_glue *d = dev->dev;
    int r;

    if (d->vdpa_path) {
        r = vdpa_dev_open(&d->vdpa, d->vdpa_path, VIRTIO_ID_NET, d->bind.name,
                          ctx->vm, ctx->loop);
        return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->vdpa.vd, ctx);
    }
    if (net_check(d, dev) != VMM_OK)
        return VMM_ERR_INVAL;
    if (d->rss && netdev_rss_open(dev->net) != VMM_OK)
        return VMM_ERR_SYS;
    virtio_net_init(&d->net, d->bind.name, dev->net, d->mac);
    virtio_net_offer_rss(&d->net, d->rss, d->hash);
    r = virtio_spread_groups(&d->net.vd, dev->iothreads, dev->nr_iothreads);
    if (r != VMM_OK)
        return r;
    /* 第 k 对和 TAP 队列 k 要在同一个循环上：接收队列的 kick 会恢复读 TAP */
    netdev_set_loops(dev->net, dev->iothreads, dev->nr_iothreads);
    if (dev->net->vhost) {
        r = vhost_net_open(&d->vhost, &d->net.vd, dev->net, ctx->vm, ctx->loop);
        d->net.handler = &d->vhost.h;
    } else if (netdev_is_outside(dev->net)) {
        r = vhost_user_net_open(&d->user, netdev_vhost_user_path(dev->net), &d->net, ctx->vm,
                                ctx->loop);
        d->net.handler = &d->user.h;
    }
    if (r != VMM_OK)
        return r;
    netdev_set_frontend(dev->net, &net_frontend, &d->net);
    /* 复位状态只用第一对，TAP 打开时就只挂第一个队列 */
    netdev_set_queues(dev->net, 1);
    vmm_info("virtio-net: mac %02x:%02x:%02x:%02x:%02x:%02x, netdev %s", d->mac[0],
             d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5], dev->net->id);
    return virtio_bind_attach(&d->bind, &d->net.vd, ctx);
}

static void net_glue_reset(void *dev)
{
    struct net_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define NET_PROPS "netdev", "mac", "vdpa", "iothreads", "rss", "hash"

static const char *const net_pci_props[] = {
    "driver", NET_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const net_mmio_props[] = {
    "driver", NET_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define NET_DESC                                                                          \
    " on netdev= (optional mac=, iothreads=ID1[:ID2...] spreads the queue pairs over "    \
    "--iothread threads, rss=on lets the guest steer flows, hash=on reports the hash of " \
    "each packet) or vdpa=/dev/vhost-vdpa-N, "

VMM_DEVICE_TYPE(virtio_net_pci_device_type) = {
    .name   = "virtio-net-pci",
    .desc   = "virtio NIC (modern virtio-pci)" NET_DESC "ioeventfd=/irqfd= default on",
    .props  = net_pci_props,
    .create = net_pci_create,
    .attach = net_attach,
    .reset  = net_glue_reset,
};

VMM_DEVICE_TYPE(virtio_net_mmio_device_type) = {
    .name   = "virtio-net-mmio",
    .desc   = "virtio NIC (virtio-mmio)" NET_DESC
              "discovery=acpi|cmdline (default acpi), ioeventfd= default on",
    .props  = net_mmio_props,
    .create = net_mmio_create,
    .attach = net_attach,
    .reset  = net_glue_reset,
};
