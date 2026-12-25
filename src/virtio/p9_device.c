/* src/virtio/p9_device.c — --device virtio-9p-pci / virtio-9p-mmio，见
 * include/virtio/p9_device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "fs/hostdir.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/p9.h"
#include "virtio/p9_device.h"

struct p9_glue {
    struct virtio_bind bind;
    char              *dir, *tag;
    unsigned           owner;
    struct virtio_p9   p9;
};

static int p9_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                     const char *name)
{
    const char *dir = opts_require(o, "shared-dir"), *tag = opts_require(o, "tag");
    struct p9_glue *d;
    int r;

    if (!dir || !tag)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    d->dir = strdup(dir);
    d->tag = strdup(tag);
    r = d->dir && d->tag ? virtio_bind_get_opts(&d->bind, kind, name, o) : VMM_ERR_NOMEM;
    if (r == VMM_OK)
        r = opts_get_uint(o, "owner", 0, HOSTDIR_MAX_OWNER, 0, &d->owner);
    if (r != VMM_OK) {
        free(d->dir);
        free(d->tag);
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int p9_pci_create(const struct opts *o, void **dev)
{
    return p9_create(o, dev, VIRTIO_BIND_PCI, "virtio-9p-pci");
}

static int p9_mmio_create(const struct opts *o, void **dev)
{
    return p9_create(o, dev, VIRTIO_BIND_MMIO, "virtio-9p-mmio");
}

static int p9_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct p9_glue *d = dev->dev;
    int r = virtio_p9_init(&d->p9, d->bind.name, d->dir, d->owner, d->tag);

    if (r == VMM_OK)
        r = virtio_spread_groups(&d->p9.vd, dev->iothreads, dev->nr_iothreads);
    return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->p9.vd, ctx);
}

static void p9_reset(void *dev)
{
    struct p9_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define P9_PROPS "driver", "shared-dir", "owner", "tag", "iothreads"

static const char *const p9_pci_props[] = {
    P9_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const p9_mmio_props[] = {
    P9_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define P9_SOURCE "sharing shared-dir=PATH, mounted in the guest by tag=NAME; files of the user "  \
                  "running vmm belong to owner=UID in the guest, default 0. "     \
                  "iothreads=ID serves it on an --iothread thread"

const struct vmm_device_type virtio_9p_pci_device_type = {
    .name   = "virtio-9p-pci",
    .desc   = "virtio 9P file system (modern virtio-pci), " P9_SOURCE,
    .props  = p9_pci_props,
    .create = p9_pci_create,
    .attach = p9_attach,
    .reset  = p9_reset,
};

const struct vmm_device_type virtio_9p_mmio_device_type = {
    .name   = "virtio-9p-mmio",
    .desc   = "virtio 9P file system (virtio-mmio), " P9_SOURCE,
    .props  = p9_mmio_props,
    .create = p9_mmio_create,
    .attach = p9_attach,
    .reset  = p9_reset,
};
