/* src/virtio/pmem.c — virtio 持久内存，见 include/virtio/pmem.h */
#include <endian.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "opts.h"
#include "block/blockdev.h"
#include "virtio/bind.h"
#include "virtio/pmem.h"

_Static_assert(sizeof(struct virtio_pmem_req) == 4 && sizeof(struct virtio_pmem_resp) == 4,
               "request layout");
_Static_assert(offsetof(struct virtio_pmem, vd) == 0, "vd is cast back to struct virtio_pmem");

static int handle_request(void *server, const struct iovec *in, int n_in,
                          const struct iovec *out, int n_out, bool *slow)
{
    struct virtio_pmem *p = server;
    struct virtio_pmem_resp resp = { .ret = htole32((uint32_t)-1) };
    struct virtio_pmem_req req;

    if (iov_read(in, n_in, 0, &req, sizeof(req)) < sizeof(req) ||
        iov_len(out, n_out) < sizeof(resp))
        return -1;
    if (le32toh(req.type) != VIRTIO_PMEM_REQ_TYPE_FLUSH) {
        virtio_guest_warn(&p->vd, "request type %u is not supported", le32toh(req.type));
    } else {
        *slow = true;
        /* 映射里的改动就是文件页缓存里的脏页，和 write() 写进去的没有区别 */
        if (blk_flush(p->blk) == VMM_OK)
            resp.ret = 0;
    }
    return (int)iov_write(out, n_out, 0, &resp, sizeof(resp));
}

static bool pmem_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    return virtio_msgq_run(&((struct virtio_pmem *)vd)->req, vd, qi);
}

static const struct virtio_dev_ops pmem_ops = {
    .handle_queue = pmem_handle_queue,
};

void virtio_pmem_init(struct virtio_pmem *p, const char *name, struct blockdev *blk,
                      uint64_t gpa)
{
    p->blk            = blk;
    p->cfg.start      = htole64(gpa);
    p->cfg.size       = htole64(blk->size);
    p->req.handle     = handle_request;
    p->req.server     = p;
    p->req.min_shape  = "a request needs 4 bytes and room for a response of 4 bytes";

    p->vd.name       = name;
    p->vd.device_id  = VIRTIO_ID_PMEM;
    p->vd.ops        = &pmem_ops;
    p->vd.nr_queues  = 1;
    p->vd.queue_size = VIRTIO_PMEM_QUEUE_SIZE;
    p->vd.unordered_queues = ~0u;       /* 每个 flush 只管它提交之前的写 */
    p->vd.config     = &p->cfg;
    p->vd.config_len = sizeof(p->cfg);
    virtio_group_all(&p->vd);
}

/* ------------------------------------------------------------------ */
/* --device virtio-pmem-pci / virtio-pmem-mmio                         */
/* ------------------------------------------------------------------ */

struct pmem_glue {
    struct virtio_bind bind;
    struct virtio_pmem pmem;
};

static int pmem_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                       const char *name)
{
    struct pmem_glue *d;
    int r;

    if (!opts_require(o, "drive"))
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    r = virtio_bind_get_opts(&d->bind, kind, name, o);
    if (r != VMM_OK) {
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int pmem_pci_create(const struct opts *o, void **dev)
{
    return pmem_create(o, dev, VIRTIO_BIND_PCI, "virtio-pmem-pci");
}

static int pmem_mmio_create(const struct opts *o, void **dev)
{
    return pmem_create(o, dev, VIRTIO_BIND_MMIO, "virtio-pmem-mmio");
}

static int check_drive(const struct vmm_device *dev)
{
    const struct blockdev *blk = dev->blk;

    /* 设备没有办法告诉驱动内存是只读的，guest 会照常写，写到一半才发现不行 */
    if (blk->read_only) {
        vmm_err("--device %s: drive %s is read-only, and virtio-pmem cannot tell the guest so",
                dev->arg, blk->id);
        return VMM_ERR_INVAL;
    }
    if (blk->size == 0 || blk->size % VIRTIO_PMEM_ALIGN) {
        vmm_err("--device %s: drive %s: the size must be a multiple of %llu MiB, got %llu bytes",
                dev->arg, blk->id, VIRTIO_PMEM_ALIGN >> 20, (unsigned long long)blk->size);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

static int pmem_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct pmem_glue *d = dev->dev;
    struct blockdev *blk = dev->blk;
    uint64_t gpa = mem_free_gpa(ctx->vm);
    void *hva;
    int r = check_drive(dev);

    if (r == VMM_OK)
        r = blk_map(blk, &hva);
    if (r != VMM_OK)
        return r;
    r = mem_add_file(ctx->vm, gpa, blk->size, hva, blk->fd);
    if (r != VMM_OK) {
        munmap(hva, blk->size);
        return r;
    }
    vmm_info("%s: drive %s at GPA 0x%llx, %llu MiB", d->bind.name, blk->id,
             (unsigned long long)gpa, (unsigned long long)blk->size >> 20);
    virtio_pmem_init(&d->pmem, d->bind.name, blk, gpa);
    r = virtio_spread_groups(&d->pmem.vd, dev->iothreads, dev->nr_iothreads);
    return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->pmem.vd, ctx);
}

static void pmem_reset(void *dev)
{
    struct pmem_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

static const char *const pmem_pci_props[] = {
    "driver", "drive", "iothreads", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const pmem_mmio_props[] = {
    "driver", "drive", "iothreads", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define PMEM_DESC "persistent memory: maps the whole drive= into guest memory, /dev/pmemN. " \
                  "iothreads=ID flushes it on an --iothread thread"

VMM_DEVICE_TYPE(virtio_pmem_pci_device_type) = {
    .name   = "virtio-pmem-pci",
    .desc   = "virtio (modern virtio-pci) " PMEM_DESC,
    .props  = pmem_pci_props,
    .create = pmem_pci_create,
    .attach = pmem_attach,
    .reset  = pmem_reset,
};

VMM_DEVICE_TYPE(virtio_pmem_mmio_device_type) = {
    .name   = "virtio-pmem-mmio",
    .desc   = "virtio (virtio-mmio) " PMEM_DESC,
    .props  = pmem_mmio_props,
    .create = pmem_mmio_create,
    .attach = pmem_attach,
    .reset  = pmem_reset,
};
