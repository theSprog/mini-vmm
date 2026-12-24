/* include/vhost/user_fs.h — 由 vhost-user 后端进程提供的 virtio 文件系统
 *
 * virtio-fs 的请求就是 FUSE 请求：guest 内核的 FUSE 客户端把 open、read、rename
 * 这些操作编码成消息放进队列，后端进程（例如 virtiofsd）在 host 目录上执行。
 * VMM 不解释请求，协议全在 vhost/user.h，这里只有这种设备特有的部分：
 *
 *   - 队列：0 号是 hiprio，只放 FORGET 和 INTERRUPT，从 1 号起是普通请求。请求
 *     队列全被占满时，FORGET 仍要送得出去，所以两者分开。
 *   - 配置空间：tag 是 guest 挂载时用的名字，由 VMM 给而不问后端，因为后端不一定
 *     提供配置空间，同一个目录叫什么也是这台 VM 的事；num_request_queues 是本设备
 *     实际的请求队列数。
 *
 * 不提供 VIRTIO_FS_F_NOTIFICATION：它让 1 号变成通知队列，驱动和后端都要支持，
 * 否则两边对队列编号的理解就错开一位。也没有 DAX 窗口（shared memory region 0），
 * 把 host 文件映射进去要后端反过来向 VMM 发请求，vhost/user.h 没有这条通道；驱动
 * 发现没有窗口时用 FUSE_READ、FUSE_WRITE 传数据。
 *
 * 参考：OASIS VirtIO 的 File System Device；linux/virtio_fs.h。
 */
#ifndef VMM_VHOST_USER_FS_H
#define VMM_VHOST_USER_FS_H

#include <linux/virtio_fs.h>

#include "vhost/user.h"

/* 驱动一个请求里的页数不超过 Queue Size 减去几个头，FUSE 一个请求最多 1 MiB
 * （256 个 4 KiB 页），环小于这个数就把大读写拆开，多出来回 */
#define VHOST_USER_FS_QUEUE_SIZE 1024

struct vhost_user_fs {
    struct vhost_user       vu;
    struct virtio_fs_config cfg;
};

/* 记下 tag，长度必须是 1 到 36 字节，否则报错并返回 VMM_ERR_INVAL。要在 open 之前
 * 调用。f 已清零 */
int vhost_user_fs_set_tag(struct vhost_user_fs *f, const char *tag, const char *name);

/* 参数和失败时的约定见 vhost_user_open */
int vhost_user_fs_open(struct vhost_user_fs *f, const char *path, const char *name,
                       struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_FS_H */
