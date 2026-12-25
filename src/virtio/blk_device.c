/* src/virtio/blk_device.c — --device virtio-blk-pci / virtio-blk-mmio，磁盘的
 * 几种来源见 include/virtio/blk_device.h */
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "block/blockdev.h"
#include "vhost/user_blk.h"
#include "vhost/vdpa.h"
#include "virtio/bind.h"
#include "virtio/blk.h"
#include "virtio/blk_device.h"

/* vdpa_path 和 user_path 至多一个非 NULL，都为 NULL 时磁盘是 drive= 的后端 */
struct blk_glue {
    struct virtio_bind    bind;
    unsigned              nr_queues;    /* 0 表示没写 */
    char                 *vdpa_path;
    char                 *user_path;
    union {
        struct virtio_blk     blk;
        struct vdpa_dev       vdpa;
        struct vhost_user_blk user;
    };
};

/* vdpa= 和 vhost-user= 的队列由设备或别的进程处理，本进程的线程帮不上忙 */
static int check_iothreads(const struct opts *o, const char *name)
{
    if (!opts_get(o, "iothreads") || (!opts_get(o, "vdpa") && !opts_get(o, "vhost-user")))
        return VMM_OK;
    vmm_err("%s: iothreads= does not apply, the queues are processed outside this process", name);
    return VMM_ERR_INVAL;
}

/* 磁盘的来源只能写一个 */
static int check_source(const struct opts *o, const char *name)
{
    const char *drive = opts_get(o, "drive"), *user = opts_get(o, "vhost-user");

    if (opts_get(o, "vdpa")) {
        /* 队列数也由 vDPA 设备决定 */
        if (!drive && !user && !opts_get(o, "num-queues"))
            return VMM_OK;
        vmm_err("%s: vdpa= takes the disk from the vDPA device, "
                "drive=, vhost-user= and num-queues= do not apply", name);
        return VMM_ERR_INVAL;
    }
    if (user && drive) {
        vmm_err("%s: vhost-user= takes the disk from the back-end process, "
                "drive= does not apply", name);
        return VMM_ERR_INVAL;
    }
    return user || opts_require(o, "drive") ? VMM_OK : VMM_ERR_INVAL;
}

/* 键 key 的值拷贝到 *out，没写时 *out 为 NULL */
static int copy_path(const struct opts *o, const char *key, char **out)
{
    const char *v = opts_get(o, key);

    *out = v ? strdup(v) : NULL;
    return v && !*out ? VMM_ERR_NOMEM : VMM_OK;
}

static int blk_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    struct blk_glue *d;
    int r;

    r = check_source(o, name);
    if (r == VMM_OK)
        r = check_iothreads(o, name);
    if (r != VMM_OK)
        return r;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    r = opts_get_uint(o, "num-queues", 1, VIRTIO_MAX_QUEUES, 0, &d->nr_queues);
    if (r == VMM_OK)
        r = virtio_bind_get_opts(&d->bind, kind, name, o);
    if (r == VMM_OK)
        r = copy_path(o, "vdpa", &d->vdpa_path);
    if (r == VMM_OK)
        r = copy_path(o, "vhost-user", &d->user_path);
    if (r != VMM_OK) {
        free(d->vdpa_path);
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int blk_pci_create(const struct opts *o, void **dev)
{
    return blk_create(o, dev, VIRTIO_BIND_PCI, "virtio-blk-pci");
}

static int blk_mmio_create(const struct opts *o, void **dev)
{
    return blk_create(o, dev, VIRTIO_BIND_MMIO, "virtio-blk-mmio");
}

static int blk_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct blk_glue *d = dev->dev;
    struct virtio_dev *vd;
    int r = VMM_OK;

    if (d->vdpa_path) {
        vd = &d->vdpa.vd;
        r = vdpa_dev_open(&d->vdpa, d->vdpa_path, VIRTIO_ID_BLOCK, d->bind.name,
                          ctx->vm, ctx->loop);
    } else if (d->user_path) {
        vd = &d->user.vu.vd;
        r = vhost_user_blk_open(&d->user, d->user_path, d->nr_queues, d->bind.name,
                                ctx->vm, ctx->loop);
    } else {
        vd = &d->blk.vd;
        virtio_blk_init(&d->blk, d->bind.name, dev->blk,
                        d->nr_queues ? d->nr_queues : (unsigned)ctx->vm->nr_vcpus);
        r = virtio_spread_groups(vd, dev->iothreads, dev->nr_iothreads);
    }
    return r != VMM_OK ? r : virtio_bind_attach(&d->bind, vd, ctx);
}

static void blk_reset(void *dev)
{
    struct blk_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define BLK_PROPS "driver", "drive", "num-queues", "vdpa", "vhost-user", "iothreads"

static const char *const blk_pci_props[] = {
    BLK_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const blk_mmio_props[] = {
    BLK_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define BLK_SOURCES "on drive=, vdpa=/dev/vhost-vdpa-N or vhost-user=SOCKET "         \
                    "(num-queues= defaults to the vCPU count), "             \
                    "iothreads=ID1[:ID2...] spreads the queues over --iothread threads"

const struct vmm_device_type virtio_blk_pci_device_type = {
    .name   = "virtio-blk-pci",
    .desc   = "virtio disk (modern virtio-pci) " BLK_SOURCES ", ioeventfd=/irqfd= default on",
    .props  = blk_pci_props,
    .create = blk_pci_create,
    .attach = blk_attach,
    .reset  = blk_reset,
};

const struct vmm_device_type virtio_blk_mmio_device_type = {
    .name   = "virtio-blk-mmio",
    .desc   = "virtio disk (virtio-mmio) " BLK_SOURCES
              ", discovery=acpi|cmdline (default acpi), ioeventfd= default on",
    .props  = blk_mmio_props,
    .create = blk_mmio_create,
    .attach = blk_attach,
    .reset  = blk_reset,
};
