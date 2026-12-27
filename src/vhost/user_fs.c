/* src/vhost/user_fs.c — 由 vhost-user 后端进程提供的 virtio 文件系统，见
 * include/vhost/user_fs.h */
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "vhost/user_fs.h"

static const struct vhost_user_class fs_class = {
    .device_id    = VIRTIO_ID_FS,
    .queue_size   = VIRTIO_FS_QUEUE_SIZE,
    .fixed_queues = VIRTIO_FS_HIPRIO_QUEUES,
    .config_len   = sizeof(struct virtio_fs_config),
};

int vhost_user_fs_open(struct vhost_user_fs *f, const char *path, const char *name,
                       struct vmm_vm *vm, struct event_loop *loop)
{
    int r = vhost_user_dev_open(&f->dev, path, &fs_class, 0, &f->cfg, name, vm, loop);

    if (r == VMM_OK)
        virtio_fs_set_queues(&f->cfg, f->dev.vd.nr_queues, name);
    return r;
}
