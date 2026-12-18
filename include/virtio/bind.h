/* include/virtio/bind.h — --device 胶水里和 transport 有关的部分
 *
 * 同一个设备类型有 virtio-<设备>-pci 和 virtio-<设备>-mmio 两个 --device
 * 类型，差别只在挂到哪个 transport 上、接受哪些 transport 属性。设备的
 * 胶水对象里放一个 struct virtio_bind，create、attach、reset 经它转给选定
 * 的 transport，于是每个设备只写一份胶水。
 */
#ifndef VMM_VIRTIO_BIND_H
#define VMM_VIRTIO_BIND_H

#include "virtio/mmio_transport.h"
#include "virtio/pci_transport.h"

enum virtio_bind_kind { VIRTIO_BIND_PCI, VIRTIO_BIND_MMIO };

struct virtio_bind {
    enum virtio_bind_kind kind;
    const char           *name;     /* --device 类型名，日志和报错用 */
    union {
        struct virtio_pci  pci;
        struct virtio_mmio mmio;
    };
};

/* 记下 kind 和 name，读该 transport 的属性 */
int  virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                          const struct opts *o);
int  virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx);
void virtio_bind_reset(struct virtio_bind *b);

#endif /* VMM_VIRTIO_BIND_H */
