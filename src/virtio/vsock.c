/* src/virtio/vsock.c — virtio socket 设备的队列，见 include/virtio/vsock.h */
#include <endian.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "virtio/vsock.h"

_Static_assert(sizeof(struct virtio_vsock_hdr) == 44, "packet header layout");
_Static_assert(offsetof(struct virtio_vsock, vd) == 0, "vd is cast back to struct virtio_vsock");
_Static_assert(VIRTIO_VSOCK_QUEUE_SIZE <= VSOCK_MAX_SEGS, "a chain fits the protocol layer");

static struct virtio_vsock *of(struct virtio_dev *vd)
{
    return (struct virtio_vsock *)vd;
}

/* 协议层有包要发了。交给 I/O 线程的下一轮，和驱动 kick 走同一条路 */
static void wake_rx(void *opaque)
{
    struct virtio_vsock *s = opaque;

    if (!s->filling && virtio_queue_live(&s->vd, VSOCK_RXQ))
        virtio_kick(&s->vd, VSOCK_RXQ);
}

/* 往一个接收 buffer 里放一个包。返回 false 表示没有包，buffer 没有动 */
static bool fill_one(struct virtio_vsock *s, struct vq *q, struct vq_elem *e)
{
    const struct vq_seg *in = e->seg + e->n_out;
    const uint64_t room = vq_seg_len(in, e->n_in);
    struct iovec iov[VIRTIO_VSOCK_QUEUE_SIZE];
    struct virtio_vsock_hdr h;
    ssize_t len;
    int n;

    /* 至少要放得下一个字节的数据，否则数据永远送不出去 */
    if (e->n_out || room <= sizeof(h)) {
        vq_fail_elem(q, e, "a receive buffer must be device-writable and hold a header "
                     "and some data");
        return false;
    }
    n = vq_seg_slice(iov, in, e->n_in, sizeof(h), room - sizeof(h));
    len = vsock_next_packet(&s->proto, &h, iov, n);
    if (len < 0) {
        vq_rewind(q, &e->ref);
        return false;
    }
    n = vq_seg_slice(iov, in, e->n_in, 0, sizeof(h));
    iov_write(iov, n, 0, &h, sizeof(h));
    vq_push(q, e, (uint32_t)(sizeof(h) + (size_t)len));
    return true;
}

/* 有 buffer、有包时一直放。返回 true 表示处理够了一批，还有剩的 */
static bool run_rx(struct virtio_vsock *s)
{
    struct vq *q = &s->vd.queues[VSOCK_RXQ].vq;
    struct vq_elem e = { .seg = s->seg, .cap = VIRTIO_VSOCK_QUEUE_SIZE };
    unsigned left = VIRTIO_VSOCK_BATCH;

    vq_kick_disable(q);
    s->filling = true;
    while (left && vsock_has_packet(&s->proto)) {
        enum vq_pop_result r = vq_pop(q, &e);

        /* 只有缺 buffer 时才要驱动 kick，复查接住请求生效之前刚补的 */
        if (r == VQ_EMPTY && vq_kick_enable(q))
            continue;
        if (r != VQ_GOT || !fill_one(s, q, &e))
            break;
        left--;
    }
    s->filling = false;
    vq_flush(q);
    virtio_queue_notify(&s->vd, VSOCK_RXQ);
    if (s->tx_blocked && vsock_can_accept_packet(&s->proto)) {
        s->tx_blocked = false;
        if (virtio_queue_live(&s->vd, VSOCK_TXQ))
            virtio_kick(&s->vd, VSOCK_TXQ);
    }
    return !left && vsock_has_packet(&s->proto);
}

/* 返回 false 时队列已经 broken */
static bool take_one(struct virtio_vsock *s, struct vq *q, struct vq_elem *e)
{
    struct iovec iov[VIRTIO_VSOCK_QUEUE_SIZE];
    struct virtio_vsock_hdr h;
    uint64_t total = vq_seg_len(e->seg, e->n_out);
    int n;

    if (e->n_in || total < sizeof(h)) {
        vq_fail_elem(q, e, "a packet must be device-readable and start with a header");
        return false;
    }
    n = vq_seg_slice(iov, e->seg, e->n_out, 0, sizeof(h));
    vq_iov_copy_out(&h, iov, n);
    if (le32toh(h.len) > total - sizeof(h)) {
        vq_fail_elem(q, e, "the packet is shorter than its header says");
        return false;
    }
    n = vq_seg_slice(iov, e->seg, e->n_out, sizeof(h), le32toh(h.len));
    vsock_guest_packet(&s->proto, &h, iov, n);
    vq_push(q, e, 0);
    return true;
}

static bool run_tx(struct virtio_vsock *s)
{
    struct vq *q = &s->vd.queues[VSOCK_TXQ].vq;
    struct vq_elem e = { .seg = s->seg, .cap = VIRTIO_VSOCK_QUEUE_SIZE };
    unsigned left = VIRTIO_VSOCK_BATCH;

    do {
        vq_kick_disable(q);
        while (left && !(s->tx_blocked = !vsock_can_accept_packet(&s->proto)) &&
               vq_pop(q, &e) == VQ_GOT && take_one(s, q, &e))
            left--;
        vq_flush(q);
        virtio_queue_notify(&s->vd, VSOCK_TXQ);
        if (s->tx_blocked)
            return false;       /* run_rx 发出一些 RST 之后再来 */
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

static bool vsock_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    switch (qi) {
    case VSOCK_RXQ:
        return run_rx(of(vd));
    case VSOCK_TXQ:
        return run_tx(of(vd));
    default:
        return false;
    }
}

static void vsock_driver_ok(struct virtio_dev *vd)
{
    vsock_start(&of(vd)->proto);
}

static void vsock_reset(struct virtio_dev *vd)
{
    of(vd)->tx_blocked = false;
    vsock_stop(&of(vd)->proto);
}

static const struct virtio_dev_ops vsock_ops = {
    .handle_queue = vsock_handle_queue,
    .driver_ok    = vsock_driver_ok,
    .reset        = vsock_reset,
};

int virtio_vsock_init(struct virtio_vsock *s, const char *name)
{
    s->cfg.guest_cid = htole64(s->proto.guest_cid);
    s->proto.name    = name;
    s->proto.wake    = wake_rx;
    s->proto.opaque  = s;

    s->vd.name       = name;
    s->vd.device_id  = VIRTIO_ID_VSOCK;
    s->vd.ops        = &vsock_ops;
    s->vd.nr_queues  = VSOCK_NR_QUEUES;
    s->vd.queue_size = VIRTIO_VSOCK_QUEUE_SIZE;
    s->vd.config     = &s->cfg;
    s->vd.config_len = sizeof(s->cfg);
    return vsock_init(&s->proto);
}
