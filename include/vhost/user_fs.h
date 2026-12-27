/* include/vhost/user_fs.h — 由 vhost-user 后端进程提供的 virtio 文件系统
 *
 * 后端进程（例如 virtiofsd）解释请求，VMM 不看内容。协议全在 vhost/user_dev.h，设备的
 * 队列和配置空间见 virtio/fs_config.h。tag 由 VMM 给而不问后端，因为后端不一定提供
 * 配置空间，同一个目录叫什么也是这台 VM 的事。
 *
 * 不提供 VIRTIO_FS_F_NOTIFICATION：它让 1 号变成通知队列，驱动和后端都要支持，
 * 否则两边对队列编号的理解就错开一位。也没有 DAX 窗口（shared memory region 0），
 * 把 host 文件映射进去要后端反过来向 VMM 发请求，vhost/user.h 没有这条通道；驱动
 * 发现没有窗口时用 FUSE_READ、FUSE_WRITE 传数据。
 */
#ifndef VMM_VHOST_USER_FS_H
#define VMM_VHOST_USER_FS_H

#include "vhost/user_dev.h"
#include "virtio/fs_config.h"

struct vhost_user_fs {
    struct vhost_user_dev   dev;
    struct virtio_fs_config cfg;    /* 打开之前先 virtio_fs_set_tag */
};

/* 参数和失败时的约定见 vhost_user_dev_open */
int vhost_user_fs_open(struct vhost_user_fs *f, const char *path, const char *name,
                       struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_FS_H */
