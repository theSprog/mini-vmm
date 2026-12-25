/* src/virtio/rng.c — virtio 熵设备，语义见 include/virtio/rng.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "virtio/bind.h"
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
                virtio_data_error(vd, "no entropy from the host");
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
    rng->vd.unordered_queues = ~0u;     /* 每个 buffer 里都是互不相干的随机数 */
}

/* ------------------------------------------------------------------ */
/* --device virtio-rng-pci / virtio-rng-mmio                           */
/* ------------------------------------------------------------------ */

struct rng_glue {
    struct virtio_bind bind;
    struct virtio_rng  rng;
};

static int rng_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    struct rng_glue *d;

    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    virtio_rng_init(&d->rng, name);
    *dev = d;
    return VMM_OK;
}

static int rng_pci_create(const struct opts *o, void **dev)
{
    return rng_create(o, dev, VIRTIO_BIND_PCI, "virtio-rng-pci");
}

static int rng_mmio_create(const struct opts *o, void **dev)
{
    return rng_create(o, dev, VIRTIO_BIND_MMIO, "virtio-rng-mmio");
}

static int rng_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct rng_glue *d = dev->dev;

    return virtio_bind_attach(&d->bind, &d->rng.vd, ctx);
}

static void rng_reset(void *dev)
{
    struct rng_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

static const char *const rng_pci_props[] = { "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL };
static const char *const rng_mmio_props[] = { "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL };

VMM_DEVICE_TYPE(virtio_rng_pci_device_type) = {
    .name   = "virtio-rng-pci",
    .desc   = "virtio entropy device (modern virtio-pci), fed by the host's getrandom, ioeventfd=/irqfd= default on",
    .props  = rng_pci_props,
    .create = rng_pci_create,
    .attach = rng_attach,
    .reset  = rng_reset,
};

VMM_DEVICE_TYPE(virtio_rng_mmio_device_type) = {
    .name   = "virtio-rng-mmio",
    .desc   = "virtio entropy device (virtio-mmio), fed by the host's getrandom, discovery=acpi|cmdline (default acpi), ioeventfd= default on",
    .props  = rng_mmio_props,
    .create = rng_mmio_create,
    .attach = rng_attach,
    .reset  = rng_reset,
};
