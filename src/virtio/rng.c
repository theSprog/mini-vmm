/* src/virtio/rng.c — virtio 熵设备，语义见 include/virtio/rng.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "virtio/pci_transport.h"
#include "virtio/rng.h"

/* 往 e 的 in 段里写随机字节，返回写了多少。返回 0 表示 host 一个字节都给
 * 不出来 */
static uint32_t fill(const struct vq_elem *e)
{
    uint32_t total = 0;
    unsigned i;

    for (i = 0; i < e->n_in && total < VIRTIO_RNG_MAX_FILL; i++) {
        uint32_t want = e->seg[i].len, done = 0;

        if (want > VIRTIO_RNG_MAX_FILL - total)
            want = VIRTIO_RNG_MAX_FILL - total;
        while (done < want) {
            ssize_t n = getrandom((uint8_t *)e->seg[i].hva + done, want - done, 0);

            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                vmm_err("virtio-rng: getrandom failed: %s", strerror(errno));
                return total + done;
            }
            done += (uint32_t)n;
        }
        total += done;
    }
    return total;
}

_Static_assert(offsetof(struct virtio_rng, vd) == 0, "vd is cast back to struct virtio_rng");

static bool rng_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_rng *rng = (struct virtio_rng *)vd;
    struct vq *q = &vd->queues[qi].vq;
    struct vq_elem e = { .seg = rng->seg, .cap = VIRTIO_RNG_QUEUE_SIZE };
    unsigned left = VIRTIO_RNG_BATCH;
    uint32_t written;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            if (e.n_out || !e.n_in) {
                vq_fail_elem(q, &e, "entropy request needs device-writable buffers only");
                break;
            }
            written = fill(&e);
            if (!written) {
                virtio_device_error(vd, "no entropy from the host");
                return false;
            }
            vq_push(q, &e, written);
            left--;
        }
        vq_flush(q);
        virtio_queue_notify(vd, qi);
        /* 通知还关着就返回：下一轮由本层重新写 eventfd 触发，不靠驱动 kick */
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

static const struct virtio_dev_ops rng_ops = {
    .handle_queue = rng_handle_queue,
};

void virtio_rng_init(struct virtio_rng *rng, const char *name)
{
    rng->vd.name       = name;
    rng->vd.device_id  = VIRTIO_ID_RNG;
    rng->vd.ops        = &rng_ops;
    rng->vd.nr_queues  = 1;
    rng->vd.queue_size = VIRTIO_RNG_QUEUE_SIZE;
}

/* ------------------------------------------------------------------ */
/* --device virtio-rng-pci                                             */
/* ------------------------------------------------------------------ */

struct virtio_rng_pci {
    struct virtio_pci vp;
    struct virtio_rng rng;
};

static int rng_pci_create(const struct opts *o, void **dev)
{
    struct virtio_rng_pci *d;

    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_pci_get_opts(&d->vp, o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    virtio_rng_init(&d->rng, "virtio-rng-pci");
    *dev = d;
    return VMM_OK;
}

static int rng_pci_attach(const struct vmm_device *dev,
                          const struct vmm_attach_ctx *ctx)
{
    struct virtio_rng_pci *d = dev->dev;

    return virtio_pci_attach(&d->vp, &d->rng.vd, ctx);
}

static void rng_pci_reset(void *dev)
{
    struct virtio_rng_pci *d = dev;

    virtio_pci_reset(&d->vp);
}

static const char *const rng_pci_props[] = { "driver", VIRTIO_PCI_PROPS, NULL };

const struct vmm_device_type virtio_rng_pci_device_type = {
    .name   = "virtio-rng-pci",
    .desc   = "virtio entropy device (modern virtio-pci), fed by the host's getrandom, ioeventfd=/irqfd= default on",
    .props  = rng_pci_props,
    .create = rng_pci_create,
    .attach = rng_pci_attach,
    .reset  = rng_pci_reset,
};
