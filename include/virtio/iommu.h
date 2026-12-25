/* include/virtio/iommu.h — virtio-iommu 设备：给 guest 一个 IOMMU
 *
 * 规范是 VirtIO spec 的 “IOMMU Device”。真实的 IOMMU 把映射放在内存里的页表中，由硬件去读；
 * virtio-iommu 没有页表，每次改映射都是一个请求，映射存在设备里（iommu_space.h）。
 *
 *   请求队列  驱动挂端点、建删映射、查询端点的属性
 *   事件队列  设备报告被拒绝的 DMA，驱动事先放好空 buffer
 *
 * 翻译发生在 DMA 的路上：PCI 总线对每次 DMA 调 virtio_iommu_translate（pci/pci.h 的 struct
 * pci_iommu），没有映射就拒绝这次访问并报告一个 fault。
 *
 * 两个队列都不分组，在主循环上持 io_lock 处理；经过总线的 DMA 也都持 io_lock 发起。所以请求归
 * 还给驱动之后，不会还有 DMA 正在按旧映射翻译。但设备可以拿着翻译好的 host 指针继续传输，直
 * 到那一次命令完成：等设备停下再撤销映射是驱动的责任，真实硬件上也是这样。
 */
#ifndef VMM_VIRTIO_IOMMU_H
#define VMM_VIRTIO_IOMMU_H

#include <linux/virtio_iommu.h>

#include "virtio/iommu_space.h"
#include "virtio/virtio.h"

#define VIRTIO_IOMMU_QUEUE_SIZE 256
#define VIRTIO_IOMMU_VQ_REQUEST 0
#define VIRTIO_IOMMU_VQ_EVENT   1

struct virtio_iommu {
    struct virtio_dev          vd;
    struct virtio_iommu_config cfg;
    struct iommu_space         space;
    bool                       boot_bypass;     /* cfg.bypass 上电时的值 */
    /* 平台上有没有这个端点 */
    bool                     (*endpoint_exists)(void *opaque, uint32_t ep);
    void                      *opaque;
    uint64_t                   faults;          /* 被拒绝的访问，整机复位之后也不清零 */
    uint64_t                   faults_lost;     /* 其中没有 buffer 可报告的 */
};

/* 填好 io->vd，之后交给某个 transport 挂载。io 已清零，endpoint_exists 和 opaque 已填。
 * resv_start 和 resv_last 是中断消息的地址范围：端点写这里就是发中断，不经过翻译 */
void virtio_iommu_init(struct virtio_iommu *io, const char *name, bool bypass,
                       uint64_t resv_start, uint64_t resv_last);

/* 整机复位：bypass 回到上电时的值。设备复位不动它，否则重新加载驱动会让设备突然能访问全部
 * 内存 */
void virtio_iommu_system_reset(struct virtio_iommu *io);

/* 端点 ep 访问 [addr, addr+len) 的开头部分，参数和 iommu_translate 相同。拒绝时返回 false，
 * 并向驱动报告。持 io_lock */
bool virtio_iommu_translate(struct virtio_iommu *io, uint32_t ep, uint64_t addr, uint64_t len,
                            bool write, uint64_t *gpa, uint64_t *run);

#endif /* VMM_VIRTIO_IOMMU_H */
