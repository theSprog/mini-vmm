/* src/vhost/user_blk.c — 由 vhost-user 后端进程提供的 virtio 磁盘，见
 * include/vhost/user_blk.h */
#include <endian.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "vhost/user_blk.h"
#include "virtio/blk.h"

#define FEATURE(bit) (1ULL << (bit))

static const struct vhost_user_class blk_class = {
    .device_id = VIRTIO_ID_BLOCK,
    .features  = FEATURE(VIRTIO_BLK_F_SIZE_MAX) | FEATURE(VIRTIO_BLK_F_SEG_MAX) |
                 FEATURE(VIRTIO_BLK_F_GEOMETRY) | FEATURE(VIRTIO_BLK_F_RO) |
                 FEATURE(VIRTIO_BLK_F_BLK_SIZE) | FEATURE(VIRTIO_BLK_F_FLUSH) |
                 FEATURE(VIRTIO_BLK_F_TOPOLOGY) | FEATURE(VIRTIO_BLK_F_MQ) |
                 FEATURE(VIRTIO_BLK_F_DISCARD) | FEATURE(VIRTIO_BLK_F_WRITE_ZEROES),
    .queue_size     = VIRTIO_BLK_QUEUE_SIZE,
    .config_len     = VIRTIO_BLK_CONFIG_LEN,
    .backend_config = true,
};

int vhost_user_blk_open(struct vhost_user_blk *b, const char *path, unsigned nr_queues,
                        const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    int r = vhost_user_dev_open(&b->dev, path, &blk_class, nr_queues, &b->cfg, name, vm, loop);

    if (r != VMM_OK)
        return r;
    b->cfg.num_queues = htole16((uint16_t)b->dev.vd.nr_queues);
    vmm_info("%s: %llu sectors%s", name, (unsigned long long)le64toh(b->cfg.capacity),
             b->dev.vd.dev_features & FEATURE(VIRTIO_BLK_F_RO) ? ", read-only" : "");
    return VMM_OK;
}
