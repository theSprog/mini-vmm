/* include/virtio/blk.h — virtio 磁盘（--device virtio-blk-pci|virtio-blk-mmio,drive=ID[,num-queues=N]）
 *
 * 前端只管请求的格式和检查，数据由 block/blockdev.h 的后端读写，和 AHCI 用的是
 * 同一个后端。一个请求是一条 chain：16 字节的请求头（type、sector）、数据、最后
 * 一个设备可写的字节放状态。描述符怎么切分由驱动决定，请求头可以分成几段，状态
 * 字节可以和数据在同一段里，所以这里只按字节数切，不按段切。
 *
 * 错误分两类：
 *   - 找不到请求头或状态字节：没有地方报告结果，队列进入 broken，设备要求复位。
 *   - 其余的：结果写进状态字节，队列照常工作。IOERR 是请求本身不合法（越界、长度
 *     不对、写只读盘）或者后端出错，UNSUPP 是设备不支持的类型或标志。
 *
 * 写完成的含义取决于协商：驱动接受了 VIRTIO_BLK_F_FLUSH，就由它自己发 FLUSH 决定
 * 何时落盘；没接受时 spec 要求写一完成就是稳定的，这里在报告完成之前执行
 * blk_flush。不提供 VIRTIO_BLK_F_CONFIG_WCE，因为它要求驱动能写
 * device-specific configuration，而它能表达的两种模式用 FLUSH 已经够了。
 *
 * 每完成一个请求就发布并判断要不要通知，不攒到一批做完：攒着的话，一个慢的
 * FLUSH 会拖住它前面已经完成的请求。中断次数不会因此等于请求数，协商了 EVENT_IDX
 * 时驱动还没处理上一次中断，后面的完成就不会再通知。
 *
 * 限制：后端是同步的，请求在 I/O 线程上持 io_lock 完成。一次慢 I/O 期间，别的
 * vCPU 的设备访问、别的后端都要等；多个队列让 guest 的每个 CPU 有自己的队列和中断
 * 向量，但请求仍然一个接一个执行，没有并行。分批（VIRTIO_BLK_BATCH）只保证批与批
 * 之间别人能拿到锁，不缩短单个请求。
 *
 * 参考：OASIS VirtIO 1.3 第 5.2 节（Block Device）；linux/virtio_blk.h。
 */
#ifndef VMM_VIRTIO_BLK_H
#define VMM_VIRTIO_BLK_H

#include <stdint.h>
#include <sys/uio.h>
#include <linux/virtio_blk.h>

#include "devices/device.h"
#include "virtio/virtio.h"

struct blockdev;

#define VIRTIO_BLK_QUEUE_SIZE  256
/* 数据段数上限：chain 不能长于 Queue Size，请求头和状态字节各占一段 */
#define VIRTIO_BLK_SEG_MAX     (VIRTIO_BLK_QUEUE_SIZE - 2)

/* 一批的额度。每个请求用掉 1，每满 64 KiB 数据再用掉 1；FLUSH 和它触发的落盘
 * 时间没有上限，执行过就结束这一批 */
#define VIRTIO_BLK_BATCH       16

/* 丢弃和清零的上限，单位是 512 字节的扇区和段。丢弃只改元数据，可以给得大；清零
 * 在 host 没有快捷办法时要逐字节写，一个请求最多 32 MiB */
#define VIRTIO_BLK_MAX_DISCARD_SECTORS  (1u << 21)
#define VIRTIO_BLK_MAX_DISCARD_SEG      16
#define VIRTIO_BLK_MAX_ZEROES_SECTORS   (1u << 16)
#define VIRTIO_BLK_MAX_ZEROES_SEG       1

/* 配置空间到 write zeroes 的字段为止。不用 sizeof(struct virtio_blk_config)，
 * 因为它随编译机的头文件版本增长，guest 看到的布局不能跟着变 */
#define VIRTIO_BLK_CONFIG_LEN  (offsetof(struct virtio_blk_config, unused1) + 3)

struct virtio_blk {
    struct virtio_dev        vd;
    struct blockdev         *blk;
    uint64_t                 sectors;
    struct virtio_blk_config cfg;
    /* 所有队列都在 I/O 线程上依次处理，共用一份。请求可以把请求头切成任意多段，
     * 所以容量是 Queue Size 而不是 SEG_MAX 加 2，合法的请求不会因为段数被拒绝 */
    struct vq_seg            seg[VIRTIO_BLK_QUEUE_SIZE];
    struct iovec             iov[VIRTIO_BLK_QUEUE_SIZE];
};

/* 填好 b->vd，之后交给某个 transport 挂载。b 已清零，blk 已打开，nr_queues 在
 * 1..VIRTIO_MAX_QUEUES */
void virtio_blk_init(struct virtio_blk *b, const char *name, struct blockdev *blk,
                     unsigned nr_queues);

extern const struct vmm_device_type virtio_blk_pci_device_type;
extern const struct vmm_device_type virtio_blk_mmio_device_type;

#endif /* VMM_VIRTIO_BLK_H */
