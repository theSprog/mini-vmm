/* include/vduse/iova.h — 把 VDUSE 设备看到的 IOVA 变成本进程的指针
 *
 * 驱动放进环里的地址是 IOVA，内核按段管理：用 VDUSE_IOTLB_GET_FD 问一个地址，得到它所在的
 * 那一段的范围和一个可以 mmap 的 fd。段有两类来源，对这里没有区别：
 *   virtio-vdpa   驱动在 host 内核里。数据段是一整块 bounce buffer，内核在它和驱动真正的页
 *                 之间拷贝，本进程因此看不到驱动的其他内存；环各自是一段
 *   vhost-vdpa    驱动在 guest 里。段是 VMM 登记的 guest 内存，IOVA 就是 GPA，没有拷贝
 *
 * 问过的段留着重用。内核收回一段时（VDUSE_UPDATE_IOTLB）它不再用于新的地址，但运行中的环
 * 还映射在上面，所以要等所有环都停下才撤销映射。
 */
#ifndef VMM_VDUSE_IOVA_H
#define VMM_VDUSE_IOVA_H

#include <stdint.h>

struct vduse_region;

struct vduse_iova {
    int                  dev_fd;    /* /dev/vduse/NAME */
    struct vduse_region *regions;
};

/* struct vq_mem 的 map，opaque 是 struct vduse_iova。[iova, iova+len) 必须在同一段里 */
int  vduse_iova_map(void *opaque, uint64_t iova, uint64_t len, void **hva);

/* 和 [start, last] 有交集的段不再用于新的地址 */
void vduse_iova_invalidate(struct vduse_iova *m, uint64_t start, uint64_t last);

/* 撤销失效的段的映射。没有环在运行时调用 */
void vduse_iova_trim(struct vduse_iova *m);

#endif /* VMM_VDUSE_IOVA_H */
