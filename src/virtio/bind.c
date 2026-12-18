/* src/virtio/bind.c — 设备胶水到 transport 的转发，见 include/virtio/bind.h */
#include "vmm.h"
#include "virtio/bind.h"

int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{
    b->kind = kind;
    b->name = name;
    return kind == VIRTIO_BIND_PCI ? virtio_pci_get_opts(&b->pci, o)
                                   : virtio_mmio_get_opts(&b->mmio, o);
}

int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    return b->kind == VIRTIO_BIND_PCI ? virtio_pci_attach(&b->pci, vd, ctx)
                                      : virtio_mmio_attach(&b->mmio, vd, ctx);
}

void virtio_bind_reset(struct virtio_bind *b)
{
    if (b->kind == VIRTIO_BIND_PCI)
        virtio_pci_reset(&b->pci);
    else
        virtio_mmio_reset(&b->mmio);
}
