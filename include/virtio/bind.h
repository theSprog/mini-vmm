/* include/virtio/bind.h — --device 胶水里和设备类型无关的部分
 *
 * 同一个设备类型有 virtio-<设备>-pci 和 virtio-<设备>-mmio 两个 --device
 * 类型，差别只在挂到哪个 transport 上、接受哪些 transport 属性。设备的
 * 胶水对象里放一个 struct virtio_bind，create、attach、reset 经它转给选定
 * 的 transport，于是每个设备只写一份胶水。
 *
 * 所有 virtio 设备都有的属性也在这里读：packed=on|off（默认 off）决定是否
 * 提供 VIRTIO_F_RING_PACKED。默认关，现有的测试和对照都建立在 split 上；
 * 提供之后 Linux 驱动总会选它。队列由别处处理的设备（vdpa=、vhost-user=）
 * 不接受 packed=on，ring 格式由处理方决定。
 */
#ifndef VMM_VIRTIO_BIND_H
#define VMM_VIRTIO_BIND_H

#include "virtio/mmio_transport.h"
#include "virtio/pci_transport.h"

enum virtio_bind_kind { VIRTIO_BIND_PCI, VIRTIO_BIND_MMIO };

/* 每个 virtio --device 类型的属性表都要带上 */
#define VIRTIO_BIND_PROPS "packed"

struct virtio_bind {
    struct virtio_bind   *next;     /* 有 id 的设备串在一起，见 virtio_bind_find */
    struct virtio_dev    *vd;
    enum virtio_bind_kind kind;
    const char           *name;     /* --device 类型名，日志和报错用 */
    bool                  packed;
    char                 *id;       /* --device 的 id=，没有时为 NULL */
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

/* 按 --device 的 id= 找已经挂上的 virtio 设备，没有时返回 NULL */
struct virtio_dev *virtio_bind_find(const char *id);

#endif /* VMM_VIRTIO_BIND_H */
