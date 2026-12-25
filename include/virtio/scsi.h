/* include/virtio/scsi.h — virtio SCSI 控制器：用 virtqueue 传送 SCSI 命令
 *
 * 命令的内容由 scsi/target.h 解释，这里只管三件 transport 的事：
 *
 *   请求队列（2..n） 一条 chain 是一条命令：设备可读的是 LUN、tag、CDB 和 Data-Out，设
 *                    备可写的是 status、residual、sense 和 Data-In。
 *   控制队列（0）    task management：中止某条命令、复位某个 logical unit 等。
 *   事件队列（1）    设备主动报告 LUN 的增减和参数变化。LUN 在启动时就定了，没有事件可
 *                    报，也就不提供 HOTPLUG 和 CHANGE，驱动放进来的 buffer 一直留着。
 *
 * 一条命令有两层结果。response 说命令有没有送到：target 不存在、CDB 要的数据比 buffer
 * 长等，这时 status 无意义；response 为 OK 时才看 status，它是设备执行命令的结果。
 *
 * CDB 和 sense 在 chain 里占多少字节由配置空间的 cdb_size、sense_size 决定，驱动可以改
 * （默认 32 和 96）。更长的 CDB 只看前 SCSI_CDB_MAX 字节，多出来的 sense 位置填 0。
 *
 * task management 与命令的顺序：驱动中止一条命令，成功之后就会收回它的 buffer，所以设
 * 备回答之前，在它之前发出的命令必须都已完成（5.6.6.2）。命令是同步执行的，没有执行到
 * 一半的，但可能有已经放进请求队列、设备还没取的。因此先把请求队列处理一遍再回答，每
 * 个队列最多处理 Queue Size 批，在它之前发出的一定包括在内。
 *
 * 不实现 REPORT LUNS well known logical unit（地址 C1 01）：这个地址里没有 target，而
 * LUN 是按 target 编号的，回答不了“是谁的清单”。对任何 target 的任何 LUN 发 REPORT LUNS
 * 都能得到那个 target 的清单。
 *
 * 全部队列在一个组里依次处理：处理控制队列时要把请求队列也处理一遍，而磁盘的 unit
 * attention 和 sense 是所有队列共用的状态。
 *
 * 参考：OASIS VirtIO 1.4 第 5.6 节（SCSI Host Device）；linux/virtio_scsi.h。
 */
#ifndef VMM_VIRTIO_SCSI_H
#define VMM_VIRTIO_SCSI_H

#include <linux/virtio_scsi.h>

#include "scsi/target.h"
#include "virtio/msgq.h"
#include "virtio/virtio.h"

#define VIRTIO_SCSI_CTRLQ       0
#define VIRTIO_SCSI_EVENTQ      1
#define VIRTIO_SCSI_REQQ        2       /* 第一个请求队列 */
#define VIRTIO_SCSI_MAX_REQQ    (VIRTIO_MAX_QUEUES - VIRTIO_SCSI_REQQ)
#define VIRTIO_SCSI_QUEUE_SIZE  256
/* 命令头和结果各占一段 */
#define VIRTIO_SCSI_SEG_MAX     (VIRTIO_SCSI_QUEUE_SIZE - 2)
#define VIRTIO_SCSI_TARGETS     256     /* 地址里的 target 是一个字节 */

struct virtio_scsi {
    struct virtio_dev         vd;
    struct virtio_scsi_config cfg;      /* 小端 */
    struct scsi_target       *targets[VIRTIO_SCSI_TARGETS];
    struct virtio_msgq        ctrl, req;
    /* 一条命令的数据区，所有请求队列共用一份 */
    struct iovec              data[VIRTIO_MSGQ_SEGS];
};

/* 填好 s->vd，之后交给某个 transport 挂载。s 已清零，nr_queues 是请求队列数，在
 * 1..VIRTIO_SCSI_MAX_REQQ。guest 逐个扫描 0..max_target，数字小，设备就出现得快 */
void virtio_scsi_init(struct virtio_scsi *s, const char *name, unsigned nr_queues,
                      unsigned max_target);
unsigned virtio_scsi_max_target(const struct virtio_scsi *s);

/* 把磁盘接到 target 的 lun 上，在 guest 运行之前调用。编号被占用时返回 VMM_ERR_INVAL */
int  virtio_scsi_plug(struct virtio_scsi *s, unsigned target, unsigned lun,
                      struct scsi_disk *disk);

#endif /* VMM_VIRTIO_SCSI_H */
