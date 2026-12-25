/* src/virtio/vsock_device.c — --device virtio-vsock-pci / virtio-vsock-mmio 和 info vsock
 *
 * 同一个设备有两种实现：vhost=off 时协议在本进程里（virtio/vsock.h），vhost=on 时在 host
 * 内核里（vhost/vsock.h）。两者各是一个完整的 virtio_dev，这里按命令行选一个。
 *
 * 和 vsock.c 分开放：队列部分不认识 host 后端是什么，单元测试给它接一个假的。 */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "opts.h"
#include "vhost/vsock.h"
#include "virtio/bind.h"
#include "virtio/vsock.h"
#include "vsock/uds.h"

struct vsock_glue {
    struct virtio_bind  bind;
    uint32_t            cid;
    bool                vhost;      /* 用 kernel，否则用 dev、uds 和 path */
    struct vhost_vsock  kernel;
    struct virtio_vsock dev;
    struct vsock_uds    uds;
    char               *path;
    struct vsock_glue  *next;
};

static struct vsock_glue *g_devices;

/* VMADDR_CID_ANY 之外，0、1、2 也是保留的：hypervisor、本机回环、host */
#define CID_MIN 3
#define CID_MAX 0xfffffffeu

/* 检查 vhost= 和其他属性的搭配。path 在 vhost=on 时是 NULL */
static int parse_backend(const struct opts *o, const char *name, bool *vhost, const char **path)
{
    *path = NULL;
    if (opts_get_bool(o, "vhost", false, vhost) != VMM_OK)
        return VMM_ERR_INVAL;
    if (!*vhost) {
        *path = opts_require(o, "uds-path");
        return *path ? vsock_uds_check_path(name, *path) : VMM_ERR_INVAL;
    }
    if (opts_get(o, "uds-path")) {
        vmm_err("%s: uds-path= does not apply with vhost=on, host programs use AF_VSOCK sockets",
                name);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static int vsock_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                        const char *name)
{
    struct vsock_glue *d;
    const char *path;
    unsigned cid;
    bool vhost;
    int r;

    if (parse_backend(o, name, &vhost, &path) != VMM_OK || !opts_require(o, "guest-cid") ||
        opts_get_uint(o, "guest-cid", CID_MIN, CID_MAX, 0, &cid) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    d->cid = cid;
    d->vhost = vhost;
    d->path = path ? strdup(path) : NULL;
    r = !path || d->path ? virtio_bind_get_opts(&d->bind, kind, name, o) : VMM_ERR_NOMEM;
    if (r == VMM_OK && vhost && d->bind.packed) {
        vmm_err("%s: packed=on does not work with vhost=on, vhost-vsock only implements split "
                "virtqueues", name);
        r = VMM_ERR_INVAL;
    }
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

static int attach_user(struct vsock_glue *d, const struct vmm_attach_ctx *ctx)
{
    int r;

    d->uds.name  = d->bind.name;
    d->uds.path  = d->path;
    d->uds.vsock = &d->dev.proto;
    d->uds.vm    = ctx->vm;
    d->uds.loop  = ctx->loop;
    d->dev.proto.guest_cid = d->cid;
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
    vmm_info("%s: guest CID %u, host side at %s", d->bind.name, d->cid, d->path);
    return virtio_bind_attach(&d->bind, &d->dev.vd, ctx);
}

static int attach_vhost(struct vsock_glue *d, const struct vmm_attach_ctx *ctx)
{
    int r = vhost_vsock_init(&d->kernel, d->bind.name, d->cid, ctx->vm, ctx->loop);

    if (r != VMM_OK)
        return r;
    d->next = g_devices;
    g_devices = d;
    vmm_info("%s: guest CID %u, packets handled by vhost-vsock", d->bind.name, d->cid);
    return virtio_bind_attach(&d->bind, &d->kernel.vd, ctx);
}

static int vsock_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct vsock_glue *d = dev->dev;

    return d->vhost ? attach_vhost(d, ctx) : attach_user(d, ctx);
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
        if (d->vhost) {
            vhost_vsock_close(&d->kernel);
            continue;
        }
        vsock_destroy(&d->dev.proto);
        vsock_uds_close(&d->uds);
    }
}

/* ------------------------------------------------------------------ */
/* info vsock                                                          */
/* ------------------------------------------------------------------ */

static void vsock_report_all(FILE *f)
{
    struct vsock_glue *d;

    for (d = g_devices; d; d = d->next) {
        /* 连接在 host 内核里，本进程看不到 */
        if (d->vhost) {
            fprintf(f, "%s: guest-cid %u, handled by vhost-vsock, connections are in the "
                    "host kernel\n", d->bind.name, d->cid);
            continue;
        }
        lock_take(&d->uds.vm->io_lock);
        vsock_report(&d->dev.proto, f);
        lock_release(&d->uds.vm->io_lock);
    }
}

static int info_vsock(struct mon_req *req, int argc, char **argv)
{
    (void)argc; (void)argv;
    vsock_report_all(mon_out(req));
    return MON_OK;
}

static int vsock_monitor(struct monitor *m)
{
    const struct mon_cmd c = {
        "vsock", "", "connections of each vsock device", 0, 0, info_vsock, NULL,
    };

    return monitor_register(m, MON_INFO, &c);
}

/* ------------------------------------------------------------------ */
/* 类型                                                                */
/* ------------------------------------------------------------------ */

#define VSOCK_PROPS "guest-cid", "uds-path", "vhost"

static const char *const vsock_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, VSOCK_PROPS, NULL
};

static const char *const vsock_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, VSOCK_PROPS, NULL
};

#define VSOCK_DESC "socket device: guest-cid=N (3 and up) and either uds-path=PATH (host clients " \
                   "connect there, guest connections go to PATH_<port>) or vhost=on (host "        \
                   "programs use AF_VSOCK)"

VMM_DEVICE_TYPE(virtio_vsock_pci_device_type) = {
    .name   = "virtio-vsock-pci",
    .desc   = "virtio (modern virtio-pci) " VSOCK_DESC,
    .props  = vsock_pci_props,
    .create = vsock_pci_create,
    .attach = vsock_attach,
    .reset  = vsock_dev_reset,
    .monitor = vsock_monitor,
};

VMM_DEVICE_TYPE(virtio_vsock_mmio_device_type) = {
    .name   = "virtio-vsock-mmio",
    .desc   = "virtio (virtio-mmio) " VSOCK_DESC,
    .props  = vsock_mmio_props,
    .create = vsock_mmio_create,
    .attach = vsock_attach,
    .reset  = vsock_dev_reset,
    .monitor = vsock_monitor,
};
