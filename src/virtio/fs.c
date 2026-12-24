/* src/virtio/fs.c — VMM 自己提供的 virtio 文件系统，见 include/virtio/fs.h */
#include <stddef.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "fs/fuse_server.h"
#include "virtio/fs.h"

_Static_assert(offsetof(struct virtio_fs, vd) == 0, "vd is cast back to struct virtio_fs");
_Static_assert(sizeof(struct virtio_fs_config) == 40, "config layout");

/* 处理一条 chain 并还回去，返回用掉的额度 */
static unsigned handle_elem(struct virtio_fs *f, struct vq *q, struct vq_elem *e)
{
    const struct vq_seg *in = e->seg + e->n_out;
    uint64_t bytes = vq_seg_len(e->seg, (unsigned)e->n_out + e->n_in);
    bool slow = false;
    int n_out, n_in, written;

    /* 两个方向都沿用 virtqueue 的叫法：out 是设备可读的，对 FUSE 来说是请求 */
    n_out = vq_seg_slice(f->iov, e->seg, e->n_out, 0, UINT64_MAX);
    n_in  = vq_seg_slice(f->iov + n_out, in, e->n_in, 0, UINT64_MAX);
    written = fuse_server_handle(f->server, f->iov, n_out, f->iov + n_out, n_in, &slow);
    if (written < 0) {
        vq_fail_elem(q, e, "FUSE request needs a 40-byte header and room for a 16-byte reply");
        return 0;
    }
    vq_push(q, e, (uint32_t)written);
    return slow ? VIRTIO_FS_BATCH : 1 + (unsigned)(bytes / 65536);
}

static bool fs_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_fs *f = (struct virtio_fs *)vd;
    struct vq *q = &vd->queues[qi].vq;
    struct vq_elem e = { .seg = f->seg, .cap = VIRTIO_FS_QUEUE_SIZE };
    unsigned left = VIRTIO_FS_BATCH, cost;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            cost = handle_elem(f, q, &e);
            left -= cost < left ? cost : left;
            /* 不攒到一批做完，慢的请求不拖住前面已经完成的 */
            vq_flush(q);
            virtio_queue_notify(vd, qi);
        }
        /* 通知还关着就返回：下一轮由 virtio 层重新写 eventfd 触发，不靠驱动 kick */
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

static void fs_reset(struct virtio_dev *vd)
{
    fuse_server_reset(((struct virtio_fs *)vd)->server);
}

static const struct virtio_dev_ops fs_ops = {
    .handle_queue = fs_handle_queue,
    .reset        = fs_reset,
};

int virtio_fs_init(struct virtio_fs *f, const char *name, const char *path, unsigned nr_vcpus)
{
    const unsigned max = VIRTIO_MAX_QUEUES - VIRTIO_FS_HIPRIO_QUEUES;
    struct virtio_dev *vd = &f->vd;

    f->server = fuse_server_new(path, name);
    if (!f->server)
        return VMM_ERR_SYS;
    vd->name       = name;
    vd->device_id  = VIRTIO_ID_FS;
    vd->ops        = &fs_ops;
    vd->nr_queues  = VIRTIO_FS_HIPRIO_QUEUES + (nr_vcpus < max ? nr_vcpus : max);
    vd->queue_size = VIRTIO_FS_QUEUE_SIZE;
    vd->config     = &f->cfg;
    vd->config_len = sizeof(f->cfg);
    vmm_info("%s: sharing %s", name, path);
    virtio_fs_set_queues(&f->cfg, vd->nr_queues, name);
    return VMM_OK;
}
