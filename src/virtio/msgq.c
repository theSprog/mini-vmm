/* src/virtio/msgq.c — 每条 chain 是一次请求和它的回复，见 include/virtio/msgq.h */
#include "virtio/msgq.h"

/* 处理一条 chain 并还回去，返回用掉的额度 */
static unsigned handle_elem(struct virtio_msgq *m, struct vq *q, struct vq_elem *e)
{
    const struct vq_seg *in = e->seg + e->n_out;
    uint64_t bytes = vq_seg_len(e->seg, (unsigned)e->n_out + e->n_in);
    bool slow = false;
    int n_out, n_in, written;

    /* 两个方向都沿用 virtqueue 的叫法：out 是设备可读的，对服务端来说是请求 */
    n_out = vq_seg_slice(m->iov, e->seg, e->n_out, 0, UINT64_MAX);
    n_in  = vq_seg_slice(m->iov + n_out, in, e->n_in, 0, UINT64_MAX);
    written = m->handle(m->server, m->iov, n_out, m->iov + n_out, n_in, &slow);
    if (written < 0) {
        vq_fail_elem(q, e, m->min_shape);
        return 0;
    }
    vq_push(q, e, (uint32_t)written);
    return slow ? VIRTIO_MSGQ_BATCH : 1 + (unsigned)(bytes / 65536);
}

bool virtio_msgq_run(struct virtio_msgq *m, struct virtio_dev *vd, unsigned qi)
{
    struct vq *q = &vd->queues[qi].vq;
    struct vq_elem e = { .seg = m->seg, .cap = VIRTIO_MSGQ_SEGS };
    unsigned left = VIRTIO_MSGQ_BATCH, cost;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            cost = handle_elem(m, q, &e);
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
