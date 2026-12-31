/* 玩具设备：两个队列，收到请求就原样还回，写入长度为零。 */
#ifndef TEST_VIRTIO_TOY_H
#define TEST_VIRTIO_TOY_H

#include "virtio/virtio.h"

static const uint8_t toy_config[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };

static bool toy_handle(struct virtio_dev *vd, unsigned qi)
{
    struct vq_seg seg[8];
    struct vq_elem e = { .seg = seg, .cap = 8 };
    struct vq *q = &vd->queues[qi].vq;

    do {
        vq_kick_disable(q);
        while (vq_pop(q, &e) == VQ_GOT)
            vq_push(q, &e, 0);
        vq_flush(q);
        virtio_queue_notify(vd, qi);
    } while (vq_kick_enable(q));
    return false;
}

static const struct virtio_dev_ops toy_ops = { .handle_queue = toy_handle };

#endif /* TEST_VIRTIO_TOY_H */
