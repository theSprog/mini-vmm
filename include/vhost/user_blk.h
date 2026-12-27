/* include/vhost/user_blk.h — 由 vhost-user 后端进程提供的 virtio 磁盘
 *
 * 协议和队列全在 vhost/user_dev.h，这里只有磁盘这一种设备特有的部分：可以提供哪些
 * feature，以及配置空间里要改的一个字段。
 *
 * 配置空间由后端给，打开时读一次。num_queues 换成本设备实际的队列数，因为后端
 * 报的是它自己支持的数量，驱动照着它会去找不存在的队列。
 *
 * 不提供的 feature：
 *   - CONFIG_WCE 允许驱动写配置空间切换缓存模式，用 FLUSH 已经能表达同样的语义；
 *   - 字段超出 VIRTIO_BLK_CONFIG_LEN 的（SECURE_ERASE、ZONED、LIFETIME），驱动
 *     接受之后会去读这些字段。
 */
#ifndef VMM_VHOST_USER_BLK_H
#define VMM_VHOST_USER_BLK_H

#include <linux/virtio_blk.h>

#include "vhost/user_dev.h"

struct vhost_user_blk {
    struct vhost_user_dev    dev;
    struct virtio_blk_config cfg;
};

/* 参数和失败时的约定见 vhost_user_dev_open。b 已清零 */
int vhost_user_blk_open(struct vhost_user_blk *b, const char *path, unsigned nr_queues,
                        const char *name, struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_BLK_H */
