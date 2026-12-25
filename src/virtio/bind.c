/* src/virtio/bind.c — 设备胶水到 transport 的转发，见 include/virtio/bind.h */
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "virtio/bind.h"

static struct virtio_bind *g_binds;

/* 数据面在别处的设备，ring 格式由处理方定。在创建时拒绝 packed=on，不必等到打开
 * 那个设备才报错 */
static int check_split_only(const struct opts *o, const char *name)
{
    static const char *const outside[] = { "vdpa", "vhost-user" };
    unsigned i;

    for (i = 0; i < sizeof(outside) / sizeof(outside[0]); i++)
        if (opts_get(o, outside[i])) {
            vmm_err("%s: packed= does not apply to a %s= device, whoever processes the "
                    "rings chooses their format", name, outside[i]);
            return VMM_ERR_INVAL;
        }
    return VMM_OK;
}

int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{
    b->kind = kind;
    b->name = name;
    if (opts_get(o, "id") && !(b->id = strdup(opts_get(o, "id"))))
        return VMM_ERR_NOMEM;
    if (opts_get_bool(o, "packed", false, &b->packed) != VMM_OK)
        return VMM_ERR_INVAL;
    if (b->packed && check_split_only(o, name) != VMM_OK)
        return VMM_ERR_INVAL;
    return kind == VIRTIO_BIND_PCI ? virtio_pci_get_opts(&b->pci, o)
                                   : virtio_mmio_get_opts(&b->mmio, o);
}

int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    int r;

    vd->ring_packed = b->packed;
    vd->id = b->id;
    r = b->kind == VIRTIO_BIND_PCI ? virtio_pci_attach(&b->pci, vd, ctx)
                                   : virtio_mmio_attach(&b->mmio, vd, ctx);
    if (r == VMM_OK && b->id) {
        b->vd = vd;
        b->next = g_binds;
        g_binds = b;
    }
    return r;
}

struct virtio_dev *virtio_bind_find(const char *id)
{
    struct virtio_bind *b;

    for (b = g_binds; b && strcmp(b->id, id); b = b->next)
        ;
    return b ? b->vd : NULL;
}

void virtio_bind_reset(struct virtio_bind *b)
{
    if (b->kind == VIRTIO_BIND_PCI)
        virtio_pci_reset(&b->pci);
    else
        virtio_mmio_reset(&b->mmio);
}
