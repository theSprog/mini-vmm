/* include/virtio/pmem.h — virtio 持久内存：把一个 host 文件映射成 guest 的物理内存
 *
 * 数据不经过这个设备：文件以 MAP_SHARED 映射进 VMM，再作为一个 memslot 交给 guest，
 * guest 的 load/store 直接落在 host 页缓存的那几页上。设备只做两件事：
 *
 *   配置空间   告诉驱动这段内存在哪里（start、size，都是 GPA 上的字节）
 *   队列 0     驱动要求“之前写的都要落盘”，请求和回复各 4 个字节
 *
 * 为什么要有 flush：真正的持久内存上，CPU 把 cache line 写出去数据就持久了；这里写出去只
 * 是到了 host 的内存，断电会丢，而 guest 没有别的办法让 host 落盘。
 *
 * 这段内存不进 E820，否则 guest 会把它当成普通 RAM 分给别人用。它在 guest 里有 struct
 * page，可以做别的设备的 DMA buffer，所以和 RAM 一样登记在内存模型里（memory.h）。
 *
 * 不提供 VIRTIO_PMEM_F_SHMEM_REGION：它把同一段内存改由一个 PCI BAR 描述，要求 PCI 窗口
 * 放得下整个文件，guest 得到的能力没有变化。
 *
 * 限制：
 *   - 文件在运行中被截短后，guest 访问消失的部分时 host 没有页可给，VM 停止；磁盘满时第
 *     一次写文件空洞也一样。内存访问没有地方返回错误，这是和块设备的根本区别。
 *   - guest 第一次碰到的页不在 host 页缓存里时，要等 host 读文件。guest 在用户态碰到时，
 *     KVM 的 async page fault 让它先去运行别的进程；在内核态碰到时 vCPU 只能停下。
 *
 * 参考：OASIS VirtIO 1.4 第 5.19 节（PMEM Device）；linux/virtio_pmem.h。
 */
#ifndef VMM_VIRTIO_PMEM_H
#define VMM_VIRTIO_PMEM_H

#include <linux/virtio_pmem.h>

#include "devices/device.h"
#include "virtio/msgq.h"
#include "virtio/virtio.h"

struct blockdev;

#define VIRTIO_PMEM_QUEUE_SIZE  128
/* guest 的内存热插拔以 2 MiB 为单位，凑不满的尾部它无法使用 */
#define VIRTIO_PMEM_ALIGN       (2ull << 20)

struct virtio_pmem {
    struct virtio_dev         vd;
    struct virtio_pmem_config cfg;      /* 小端 */
    struct blockdev          *blk;
    struct virtio_msgq        req;
};

/* 填好 p->vd，之后交给某个 transport 挂载。p 已清零，blk 的全部内容已经映射在 gpa 处 */
void virtio_pmem_init(struct virtio_pmem *p, const char *name, struct blockdev *blk,
                      uint64_t gpa);

/* --device virtio-pmem-pci / virtio-pmem-mmio，属性：
 *   drive=ID    承载内容的 --drive，可写，大小是 VIRTIO_PMEM_ALIGN 的整数倍 */
extern const struct vmm_device_type virtio_pmem_pci_device_type;
extern const struct vmm_device_type virtio_pmem_mmio_device_type;

#endif /* VMM_VIRTIO_PMEM_H */
