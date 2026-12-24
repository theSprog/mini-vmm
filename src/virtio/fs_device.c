/* src/virtio/fs_device.c — --device virtio-fs-pci / virtio-fs-mmio，见
 * include/virtio/fs_device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "vhost/user_fs.h"
#include "virtio/bind.h"
#include "virtio/fs_device.h"

struct fs_glue {
    struct virtio_bind   bind;
    char                *path;
    struct vhost_user_fs fs;
};

static int fs_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                     const char *name)
{
    const char *path = opts_require(o, "vhost-user"), *tag = opts_require(o, "tag");
    struct fs_glue *d;
    int r;

    if (!path || !tag)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    r = virtio_bind_get_opts(&d->bind, kind, name, o);
    if (r == VMM_OK)
        r = vhost_user_fs_set_tag(&d->fs, tag, name);
    if (r == VMM_OK && !(d->path = strdup(path)))
        r = VMM_ERR_NOMEM;
    if (r != VMM_OK) {
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int fs_pci_create(const struct opts *o, void **dev)
{
    return fs_create(o, dev, VIRTIO_BIND_PCI, "virtio-fs-pci");
}

static int fs_mmio_create(const struct opts *o, void **dev)
{
    return fs_create(o, dev, VIRTIO_BIND_MMIO, "virtio-fs-mmio");
}

static int fs_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct fs_glue *d = dev->dev;
    int r = vhost_user_fs_open(&d->fs, d->path, d->bind.name, ctx->vm, ctx->loop);

    return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->fs.vu.vd, ctx);
}

static void fs_reset(void *dev)
{
    struct fs_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define FS_PROPS "driver", "vhost-user", "tag"

static const char *const fs_pci_props[] = {
    FS_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const fs_mmio_props[] = {
    FS_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define FS_SOURCE "shared directory served by a virtiofsd at vhost-user=SOCKET, " \
                  "mounted in the guest by tag=NAME"

const struct vmm_device_type virtio_fs_pci_device_type = {
    .name   = "virtio-fs-pci",
    .desc   = "virtio file system (modern virtio-pci), " FS_SOURCE,
    .props  = fs_pci_props,
    .create = fs_pci_create,
    .attach = fs_attach,
    .reset  = fs_reset,
};

const struct vmm_device_type virtio_fs_mmio_device_type = {
    .name   = "virtio-fs-mmio",
    .desc   = "virtio file system (virtio-mmio), " FS_SOURCE,
    .props  = fs_mmio_props,
    .create = fs_mmio_create,
    .attach = fs_attach,
    .reset  = fs_reset,
};
