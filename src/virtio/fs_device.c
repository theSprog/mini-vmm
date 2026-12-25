/* src/virtio/fs_device.c — --device virtio-fs-pci / virtio-fs-mmio，见
 * include/virtio/fs_device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "fs/hostdir.h"
#include "opts.h"
#include "vhost/user_fs.h"
#include "virtio/bind.h"
#include "virtio/fs.h"
#include "virtio/fs_device.h"

struct fs_glue {
    struct virtio_bind bind;
    char              *path;        /* socket 或共享目录 */
    bool               vhost_user;
    unsigned           owner;
    union {
        struct vhost_user_fs user;
        struct virtio_fs     fs;
    };
};

static int fs_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                     const char *name)
{
    const char *user = opts_get(o, "vhost-user"), *dir = opts_get(o, "shared-dir");
    const char *tag = opts_require(o, "tag");
    struct fs_glue *d;
    int r;

    if (!user == !dir) {
        vmm_err("%s: needs either shared-dir= or vhost-user=", name);
        return VMM_ERR_INVAL;
    }
    if (user && opts_get(o, "owner")) {
        vmm_err("%s: owner= goes with shared-dir=, a vhost-user back end maps users itself", name);
        return VMM_ERR_INVAL;
    }
    if (user && opts_get(o, "iothreads")) {
        vmm_err("%s: iothreads= does not apply, the queues are processed outside this process",
                name);
        return VMM_ERR_INVAL;
    }
    if (!tag)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    d->vhost_user = user;
    r = virtio_bind_get_opts(&d->bind, kind, name, o);
    if (r == VMM_OK)
        r = virtio_fs_set_tag(user ? &d->user.cfg : &d->fs.cfg, tag, name);
    if (r == VMM_OK)
        r = opts_get_uint(o, "owner", 0, HOSTDIR_MAX_OWNER, 0, &d->owner);
    if (r == VMM_OK && !(d->path = strdup(user ? user : dir)))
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
    struct virtio_dev *vd = d->vhost_user ? &d->user.vu.vd : &d->fs.vd;
    int r;

    if (d->vhost_user)
        r = vhost_user_fs_open(&d->user, d->path, d->bind.name, ctx->vm, ctx->loop);
    else
        r = virtio_fs_init(&d->fs, d->bind.name, d->path, d->owner,
                           (unsigned)ctx->vm->nr_vcpus);
    if (r == VMM_OK && !d->vhost_user)
        r = virtio_spread_groups(vd, dev->iothreads, dev->nr_iothreads);
    return r != VMM_OK ? r : virtio_bind_attach(&d->bind, vd, ctx);
}

static void fs_reset(void *dev)
{
    struct fs_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

#define FS_PROPS "driver", "shared-dir", "owner", "vhost-user", "tag", "iothreads"

static const char *const fs_pci_props[] = {
    FS_PROPS, VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const fs_mmio_props[] = {
    FS_PROPS, VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define FS_SOURCE "sharing shared-dir=PATH, or the directory of a virtiofsd at "      \
                  "vhost-user=SOCKET; mounted in the guest by tag=NAME. With shared-dir= files of " \
                  "the user running vmm belong to owner=UID in the guest, default 0, " \
                  "and iothreads=ID serves them on an --iothread thread"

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
