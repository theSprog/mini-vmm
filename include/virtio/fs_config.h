/* include/virtio/fs_config.h — virtio 文件系统里和请求由谁处理无关的部分
 *
 * virtio-fs 的请求就是 FUSE 请求：guest 内核的 FUSE 客户端把 open、read、rename
 * 这些操作编码成消息放进队列，设备在 host 目录上执行。设备自己只规定两件事：
 *
 *   - 队列：0 号是 hiprio，只放 FORGET 和 INTERRUPT，从 1 号起是普通请求。请求
 *     队列全被占满时，FORGET 仍要送得出去，所以两者分开。
 *   - 配置空间：tag 是 guest 挂载时用的名字；num_request_queues 不含 hiprio。
 *
 * 参考：OASIS VirtIO 的 File System Device；linux/virtio_fs.h。
 */
#ifndef VMM_VIRTIO_FS_CONFIG_H
#define VMM_VIRTIO_FS_CONFIG_H

#include <linux/virtio_fs.h>

#define VIRTIO_FS_HIPRIO_QUEUES 1

/* 驱动一个请求里的页数不超过 Queue Size 减去几个头，FUSE 一个请求最多 1 MiB
 * （256 个 4 KiB 页），环小于这个数就把大读写拆开，多出来回 */
#define VIRTIO_FS_QUEUE_SIZE    1024

/* 记下 tag，长度必须是 1 到 36 字节，否则报错并返回 VMM_ERR_INVAL。cfg 已清零 */
int virtio_fs_set_tag(struct virtio_fs_config *cfg, const char *tag, const char *name);

/* nr_queues 是队列总数，含 hiprio。要在 tag 之后调用 */
void virtio_fs_set_queues(struct virtio_fs_config *cfg, unsigned nr_queues, const char *name);

#endif /* VMM_VIRTIO_FS_CONFIG_H */
