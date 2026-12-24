/* src/virtio/vsock_device.c — --device virtio-vsock-pci / virtio-vsock-mmio 和 info vsock
 *
 * 和 vsock.c 分开放：队列部分不认识 host 后端是什么，单元测试给它接一个假的。 */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/vsock.h"
#include "vsock/uds.h"

struct vsock_glue {
    struct virtio_bind  bind;
    struct virtio_vsock dev;
    struct vsock_uds    uds;
    char               *path;
    struct vsock_glue  *next;
};

static struct vsock_glue *g_devices;

/* VMADDR_CID_ANY 之外，0、1、2 也是保留的：hypervisor、本机回环、host */
#define CID_MIN 3
#define CID_MAX 0xfffffffeu

static int vsock_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                        const char *name)
{
    const char *path = opts_require(o, "uds-path");
    struct vsock_glue *d;
    unsigned cid;
    int r;

    if (!path || !opts_require(o, "guest-cid") ||
        opts_get_uint(o, "guest-cid", CID_MIN, CID_MAX, 0, &cid) != VMM_OK ||
        vsock_uds_check_path(name, path) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    d->dev.proto.guest_cid = cid;
    d->path = strdup(path);
    r = d->path ? virtio_bind_get_opts(&d->bind, kind, name, o) : VMM_ERR_NOMEM;
    if (r != VMM_OK) {
        free(d->path);
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int vsock_pci_create(const struct opts *o, void **dev)
{
    return vsock_create(o, dev, VIRTIO_BIND_PCI, "virtio-vsock-pci");
}

static int vsock_mmio_create(const struct opts *o, void **dev)
{
    return vsock_create(o, dev, VIRTIO_BIND_MMIO, "virtio-vsock-mmio");
}

static int vsock_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct vsock_glue *d = dev->dev;
    int r;

    d->uds.name  = d->bind.name;
    d->uds.path  = d->path;
    d->uds.vsock = &d->dev.proto;
    d->uds.vm    = ctx->vm;
    d->uds.loop  = ctx->loop;
    d->dev.proto.ops  = &vsock_uds_ops;
    d->dev.proto.host = &d->uds;
    d->dev.proto.vm   = ctx->vm;
    d->dev.proto.loop = ctx->loop;
    r = virtio_vsock_init(&d->dev, d->bind.name);
    if (r != VMM_OK)
        return r;
    d->next = g_devices;
    g_devices = d;
    r = vsock_uds_open(&d->uds);
    if (r != VMM_OK)
        return r;
    vmm_info("%s: guest CID %u, host side at %s", d->bind.name, d->dev.proto.guest_cid,
             d->path);
    return virtio_bind_attach(&d->bind, &d->dev.vd, ctx);
}

static void vsock_dev_reset(void *dev)
{
    struct vsock_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

void virtio_vsock_close_all(void)
{
    struct vsock_glue *d;

    while ((d = g_devices)) {
        g_devices = d->next;
        vsock_destroy(&d->dev.proto);
        vsock_uds_close(&d->uds);
    }
}

#define VSOCK_PROPS "guest-cid", "uds-path"

static const char *const vsock_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, VSOCK_PROPS, NULL
};

static const char *const vsock_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, VSOCK_PROPS, NULL
};

#define VSOCK_DESC "socket device: guest-cid=N (3 and up), uds-path=PATH (host clients connect "  \
                   "there, guest connections go to PATH_<port>)"

const struct vmm_device_type virtio_vsock_pci_device_type = {
    .name   = "virtio-vsock-pci",
    .desc   = "virtio (modern virtio-pci) " VSOCK_DESC,
    .props  = vsock_pci_props,
    .create = vsock_pci_create,
    .attach = vsock_attach,
    .reset  = vsock_dev_reset,
};

const struct vmm_device_type virtio_vsock_mmio_device_type = {
    .name   = "virtio-vsock-mmio",
    .desc   = "virtio (virtio-mmio) " VSOCK_DESC,
    .props  = vsock_mmio_props,
    .create = vsock_mmio_create,
    .attach = vsock_attach,
    .reset  = vsock_dev_reset,
};

/* ------------------------------------------------------------------ */
/* info vsock                                                          */
/* ------------------------------------------------------------------ */

void virtio_vsock_report(FILE *f)
{
    struct vsock_glue *d;

    for (d = g_devices; d; d = d->next) {
        pthread_mutex_lock(&d->uds.vm->io_lock);
        vsock_report(&d->dev.proto, f);
        pthread_mutex_unlock(&d->uds.vm->io_lock);
    }
}

static int info_vsock(struct mon_req *req, int argc, char **argv)
{
    (void)argc; (void)argv;
    virtio_vsock_report(mon_out(req));
    return MON_OK;
}

int virtio_vsock_monitor_register(struct monitor *m)
{
    const struct mon_cmd c = {
        "vsock", "", "connections of each vsock device", 0, 0, info_vsock, NULL,
    };

    return monitor_register(m, MON_INFO, &c);
}
