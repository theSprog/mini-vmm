/* src/virtio/fs.c — VMM 自己提供的 virtio 文件系统，见 include/virtio/fs.h */
#include <stddef.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "fs/fuse_server.h"
#include "virtio/fs.h"

_Static_assert(offsetof(struct virtio_fs, vd) == 0, "vd is cast back to struct virtio_fs");
_Static_assert(sizeof(struct virtio_fs_config) == 40, "config layout");
_Static_assert(VIRTIO_FS_QUEUE_SIZE <= VIRTIO_MSGQ_SEGS, "a chain can fill the queue");

static int fs_handle(void *server, const struct iovec *in, int n_in, const struct iovec *out,
                     int n_out, bool *slow)
{
    return fuse_server_handle(server, in, n_in, out, n_out, slow);
}

static bool fs_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    return virtio_msgq_run(&((struct virtio_fs *)vd)->mq, vd, qi);
}

static void fs_reset(struct virtio_dev *vd)
{
    fuse_server_reset(((struct virtio_fs *)vd)->server);
}

static const struct virtio_dev_ops fs_ops = {
    .handle_queue = fs_handle_queue,
    .reset        = fs_reset,
};

int virtio_fs_init(struct virtio_fs *f, const char *name, const char *path, uint32_t owner,
                   unsigned nr_vcpus)
{
    const unsigned max = VIRTIO_MAX_QUEUES - VIRTIO_FS_HIPRIO_QUEUES;
    struct virtio_dev *vd = &f->vd;

    f->server = fuse_server_new(path, owner, name);
    if (!f->server)
        return VMM_ERR_SYS;
    f->mq.handle    = fs_handle;
    f->mq.server    = f->server;
    f->mq.min_shape = "FUSE request needs a 40-byte header and room for a 16-byte reply";
    vd->name       = name;
    vd->device_id  = VIRTIO_ID_FS;
    vd->ops        = &fs_ops;
    vd->nr_queues  = VIRTIO_FS_HIPRIO_QUEUES + (nr_vcpus < max ? nr_vcpus : max);
    vd->queue_size = VIRTIO_FS_QUEUE_SIZE;
    /* 1.4 的 5.11.6.2：设备可以按任意次序处理请求 */
    vd->unordered_queues = ~0u;
    vd->config     = &f->cfg;
    vd->config_len = sizeof(f->cfg);
    virtio_group_all(vd);
    vmm_info("%s: sharing %s", name, path);
    virtio_fs_set_queues(&f->cfg, vd->nr_queues, name);
    return VMM_OK;
}
