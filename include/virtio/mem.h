/* include/virtio/mem.h — virtio 内存设备：运行中增减 guest 的内存
 *
 * 设备管着一段 guest 物理地址，分成大小相同的块，每一块插着或者没插（mem_plug.h）。谁能改
 * 这个状态是这个设备的关键：
 *
 *   host   只改一个数字 requested_size，表示希望一共插上多少
 *   guest  的驱动决定插拔哪些块，经请求队列一次次地要求；块的状态只在应答 ACK 时改变
 *
 * 分工是这样，因为拔内存时只有 guest 知道哪些块腾得出来，而插内存时它要按自己的管理单位
 * 挑位置。所以 requested_size 和 plugged_size 可以长时间不相等，这是正常状态。
 *
 * 四种应答的含义不同，驱动的反应也不同：
 *   ACK    做完了
 *   NACK   和 host 现在的意思不符：插上之后会超过 requested_size。驱动重读配置
 *   BUSY   现在不行，过一会再试：host 的内存不够，或者某个内核后端收不下
 *   ERROR  请求本身错了：没对齐、超出范围、块不在要求的状态
 *
 * 复位分两种。设备复位（驱动卸载、kexec）不改变块的状态，新的驱动从 plugged_size 看出还有
 * 内存插着。整机复位时所有块都拔出：新启动的 guest 只认识 E820 里的内存，上一个系统插上的
 * 它不会用，留着就是白占。requested_size 属于 host，两种复位都保留。
 *
 * feature：
 *   UNPLUGGED_INACCESSIBLE  提供，但是驱动不接受也照常工作。没有插上的块不该访问，碰到只会
 *                           多占 host 内存，见 mem_plug.h
 *   ACPI_PXM                不提供：它把内存归到一个 NUMA 节点，而这里没有 NUMA 拓扑
 *   PERSISTENT_SUSPEND      不提供：没有实现挂起到内存
 *
 * usable_region_size 一直等于 region_size。它是给区域很大而多半用不上的设备准备的，让驱动
 * 只为前面一段准备管理结构；这里占用由 guest 按需分配，提前放开没有代价。
 *
 * 限制：Linux 按自己的内存块（x86 上通常 128 MiB）向伙伴系统添加内存，一个内存块里没有插
 * 上的部分标成不可用，所以 requested_size 可以比 128 MiB 细，但是 size 不足它时驱动什么都
 * 插不了。
 *
 * 参考：OASIS VirtIO 1.4 第 5.15 节（Memory Device）；linux/virtio_mem.h。
 */
#ifndef VMM_VIRTIO_MEM_H
#define VMM_VIRTIO_MEM_H

#include <linux/virtio_mem.h>

#include "devices/device.h"
#include "virtio/msgq.h"
#include "virtio/virtio.h"

struct monitor;

/* 请求一次一个，驱动等到应答才发下一个 */
#define VIRTIO_MEM_QUEUE_SIZE 128

/* 以下字段都在持 io_lock 时访问 */
struct virtio_mem {
    struct virtio_dev        vd;
    struct virtio_mem_config cfg;       /* 小端 */
    struct virtio_msgq       req;
    struct vmm_vm           *vm;
    struct vmm_mem_slot     *slot;      /* 可插拔的区域 */
};

/* 填好 m->vd，之后交给某个 transport 挂载。gpa 处已经用 mem_plug_add 加好了区域。m 已清零 */
void virtio_mem_init(struct virtio_mem *m, const char *name, struct vmm_vm *vm, uint64_t gpa,
                     uint64_t requested_size);

/* 希望一共插上 size 字节，是块大小的整数倍，不超过区域的大小 */
void virtio_mem_request(struct virtio_mem *m, uint64_t size);

/* 整机复位：拔出所有块 */
void virtio_mem_system_reset(struct virtio_mem *m);

/* --device virtio-mem-pci / virtio-mem-mmio，属性：
 *   id=               必须有，monitor 的命令用它指定设备
 *   size=             最多能插多少，决定占用的 GPA 范围，占着地址不占内存
 *   requested-size=   启动时就希望插上多少，默认 0
 *   block-size=       默认 2M。越小，guest 越容易腾出整块；后端的映射和请求也越多 */
extern const struct vmm_device_type virtio_mem_pci_device_type;
extern const struct vmm_device_type virtio_mem_mmio_device_type;

/* monitor 的 virtio-mem 和 info virtio-mem */
int virtio_mem_monitor_register(struct monitor *m);

#endif /* VMM_VIRTIO_MEM_H */
