/* include/virtio/iommu_space.h — IOMMU 的地址空间：端点、域和映射
 *
 * 端点（endpoint）是一个会发起 DMA 的设备，域（domain）是一个地址空间：一组从设备看到的地址
 * （IOVA）到 GPA 的映射。guest 把端点挂到域上，端点此后发出的地址都按这个域翻译，几个端点可
 * 以共用一个域。规则来自 VirtIO spec 的 “IOMMU Device / Device operations”，这里只有规则，不
 * 知道请求怎么送来，也不知道端点是什么设备。
 *
 * 域没有单独的创建和销毁：第一个端点挂上时出现，最后一个离开时连同全部映射一起消失。
 *
 * 映射以创建它的那次 MAP 为单位，UNMAP 只能整个删掉一次 MAP 建的范围，不能切开。所以每次 MAP
 * 存成一项，各项互不重叠，按起始地址排好序，查找用二分。插入和删除要移动后面的项，代价和映射
 * 数成正比；移动的是几十字节一项的连续内存，比起送来这个请求的一次 VM exit 是小头。
 *
 * 没有自己的锁，由使用者串行化。
 */
#ifndef VMM_VIRTIO_IOMMU_SPACE_H
#define VMM_VIRTIO_IOMMU_SPACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 端点号小于它 */
#define IOMMU_MAX_ENDPOINTS 256

/* 全部域合计的映射数上限。映射存在 host 内存里而数目由 guest 决定，不设上限的话 guest 能
 * 耗尽 host 的内存 */
#define IOMMU_MAX_MAPPINGS  (1u << 20)

struct iommu_mapping {
    uint64_t start, last;       /* IOVA，闭区间，这样 64 位地址空间的最后一页也能表示 */
    uint64_t phys;
    uint32_t flags;             /* VIRTIO_IOMMU_MAP_F_* */
};

struct iommu_domain {
    struct iommu_domain  *next;
    uint32_t              id;
    bool                  bypass;       /* 恒等映射，没有自己的映射表 */
    unsigned              nr_endpoints;
    struct iommu_mapping *maps;
    size_t                nr_maps, cap;
};

struct iommu_space {
    uint64_t             granule;       /* 映射的最小单位，2 的幂 */
    uint64_t             resv_start, resv_last;     /* 不能映射的 IOVA */
    bool                 bypass;        /* 没有挂到域上的端点直接访问 GPA */
    struct iommu_domain *domains;
    struct iommu_domain *endpoint[IOMMU_MAX_ENDPOINTS];     /* 挂在哪个域上，NULL 表示没有 */
    size_t               nr_maps;       /* 全部域合计 */
};

/* 端点全部脱离，域和映射全部消失；granule、保留区和 bypass 不变 */
void iommu_space_reset(struct iommu_space *s);

/* 驱动的四种请求，返回 VIRTIO_IOMMU_S_*。ep 小于 IOMMU_MAX_ENDPOINTS，这个端点存不存在由调
 * 用方判断。范围是闭区间 [start, last]。返回错误时状态不变，唯一的例外是换域时 host 内存不够：
 * 端点已经离开了原来的域 */
uint8_t iommu_attach(struct iommu_space *s, uint32_t domain, uint32_t ep, uint32_t flags);
uint8_t iommu_detach(struct iommu_space *s, uint32_t domain, uint32_t ep);
uint8_t iommu_map(struct iommu_space *s, uint32_t domain, uint64_t start, uint64_t last,
                  uint64_t phys, uint32_t flags);
uint8_t iommu_unmap(struct iommu_space *s, uint32_t domain, uint64_t start, uint64_t last);

enum iommu_xlate {
    IOMMU_XLATE_OK = 0,
    IOMMU_XLATE_NO_DOMAIN,      /* 端点没有挂到域上，也不允许 bypass */
    IOMMU_XLATE_NO_MAPPING,     /* 地址没有映射，或者映射不允许这个方向 */
};

/* 端点 ep 访问 addr：*phys 是对应的 GPA，*run 是从 addr 起有多少字节按同一项映射翻译，至少为
 * 1，不超过 len。len 大于 0。[addr, addr+len) 跨几项映射时调用方从 addr + *run 接着问 */
enum iommu_xlate iommu_translate(const struct iommu_space *s, uint32_t ep, uint64_t addr,
                                 uint64_t len, bool write, uint64_t *phys, uint64_t *run);

#endif /* VMM_VIRTIO_IOMMU_SPACE_H */
