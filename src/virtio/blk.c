/* src/virtio/blk.c — virtio 磁盘，语义见 include/virtio/blk.h */
#include <endian.h>
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "opts.h"
#include "block/blockdev.h"
#include "vhost/vdpa.h"
#include "virtio/blk.h"
#include "virtio/bind.h"

#define SECTOR_SIZE    512u
#define FEATURE(bit)   (1ULL << (bit))

_Static_assert(offsetof(struct virtio_blk, vd) == 0, "vd is cast back to struct virtio_blk");
_Static_assert(sizeof(struct virtio_blk_outhdr) == 16, "request header layout");
_Static_assert(sizeof(struct virtio_blk_discard_write_zeroes) == 16, "segment layout");
_Static_assert(VIRTIO_BLK_CONFIG_LEN == 60, "config layout");
_Static_assert(VIRTIO_BLK_QUEUE_SIZE <= BLK_MAX_IOV, "one request is one backend call");
_Static_assert(VIRTIO_MAX_QUEUES >= VMM_MAX_VCPUS, "one queue per vCPU");

/* 一个请求。请求头在开始处理时拷贝出来，之后 guest 再改它也不影响检查过的值 */
struct blk_req {
    const struct vq_elem *e;
    unsigned              qi;
    uint32_t              type;
    uint64_t              sector;
    uint32_t              out_len;   /* 请求头之后设备可读的字节数 */
    uint32_t              in_len;    /* 状态字节之前设备可写的字节数 */
    bool                  flushed;   /* 执行过 blk_flush */
};

/* 请求不合法时的诊断，值是状态字节。是宏而不是函数，这样每种错误各自计数 */
#define bad_req(b, r, st, fmt, ...)                                           \
    ({                                                                        \
        virtio_guest_warn(&(b)->vd, "queue %u: request type %u sector %llu: " fmt, \
                          (r)->qi, (r)->type, (unsigned long long)(r)->sector, \
                          ##__VA_ARGS__);                                     \
        (uint8_t)(st);                                                        \
    })

/* ------------------------------------------------------------------ */
/* 按字节数切 chain                                                    */
/* ------------------------------------------------------------------ */

/* 数据部分：设备可读的是请求头之后，设备可写的是状态字节之前 */
static int out_data(struct virtio_blk *b, const struct blk_req *r)
{
    return vq_seg_slice(b->iov, r->e->seg, r->e->n_out, sizeof(struct virtio_blk_outhdr), r->out_len);
}

static int in_data(struct virtio_blk *b, const struct blk_req *r)
{
    return vq_seg_slice(b->iov, r->e->seg + r->e->n_out, r->e->n_in, 0, r->in_len);
}

/* used 条目的 len 说的是从头开始连续写过多少字节，状态字节在最后，所以它前面的
 * 数据部分也必须真的写过。没有数据可给的请求写 0 */
static void zero_in_data(struct virtio_blk *b, const struct blk_req *r)
{
    int i, n = in_data(b, r);

    for (i = 0; i < n; i++)
        memset(b->iov[i].iov_base, 0, b->iov[i].iov_len);
}

/* ------------------------------------------------------------------ */
/* 各种请求，返回状态字节                                              */
/* ------------------------------------------------------------------ */

static bool accepted(const struct virtio_blk *b, unsigned feature)
{
    return b->vd.driver_features & FEATURE(feature);
}

static bool past_end(const struct virtio_blk *b, uint64_t sector, uint64_t nr)
{
    return sector > b->sectors || nr > b->sectors - sector;
}

static uint8_t do_flush(struct virtio_blk *b, struct blk_req *r)
{
    r->flushed = true;
    return blk_flush(b->blk) == VMM_OK ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
}

/* 写数据成功之后：驱动没接受 FLUSH 时，报告完成之前要落盘（5.2.6.2） */
static uint8_t write_done(struct virtio_blk *b, struct blk_req *r)
{
    return accepted(b, VIRTIO_BLK_F_FLUSH) ? VIRTIO_BLK_S_OK : do_flush(b, r);
}

static uint8_t do_rw(struct virtio_blk *b, struct blk_req *r, bool write)
{
    uint32_t len = write ? r->out_len : r->in_len;
    int n, rc;

    if (write && b->blk->read_only)
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "write to a read-only device");
    if (len % SECTOR_SIZE)
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "data length %u is not a multiple of 512", len);
    if (past_end(b, r->sector, len / SECTOR_SIZE))
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "%u bytes are past the end (%llu sectors)",
                       len, (unsigned long long)b->sectors);
    n = write ? out_data(b, r) : in_data(b, r);
    rc = write ? blk_pwritev(b->blk, b->iov, n, r->sector * SECTOR_SIZE)
               : blk_preadv(b->blk, b->iov, n, r->sector * SECTOR_SIZE);
    if (rc != VMM_OK)
        return VIRTIO_BLK_S_IOERR;
    return write ? write_done(b, r) : VIRTIO_BLK_S_OK;
}

static uint8_t do_get_id(struct virtio_blk *b, struct blk_req *r)
{
    char id[VIRTIO_BLK_ID_BYTES] = { 0 };
    size_t done = 0;
    int i, n;

    if (r->in_len != sizeof(id))
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "ID buffer is %u bytes, not %d",
                       r->in_len, VIRTIO_BLK_ID_BYTES);
    /* 正好 20 字节时没有结尾的 NUL，更长的截断 */
    memcpy(id, b->blk->id, strnlen(b->blk->id, sizeof(id)));
    n = in_data(b, r);
    for (i = 0; i < n; i++) {
        memcpy(b->iov[i].iov_base, id + done, b->iov[i].iov_len);
        done += b->iov[i].iov_len;
    }
    return VIRTIO_BLK_S_OK;
}

/* 丢弃或清零的一段，格式已经是 host 字节序 */
struct range {
    uint64_t sector;
    uint32_t nr;
    uint32_t flags;
};

static uint8_t check_range(struct virtio_blk *b, struct blk_req *r, const struct range *g)
{
    bool zeroes = r->type == VIRTIO_BLK_T_WRITE_ZEROES;

    if (g->flags & ~(zeroes ? VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP : 0u))
        return bad_req(b, r, VIRTIO_BLK_S_UNSUPP, "segment flags 0x%x not supported", g->flags);
    if (g->nr > (zeroes ? VIRTIO_BLK_MAX_ZEROES_SECTORS : VIRTIO_BLK_MAX_DISCARD_SECTORS))
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "segment of %u sectors is over the limit",
                       g->nr);
    if (past_end(b, g->sector, g->nr))
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "segment sector %llu + %u is past the end",
                       (unsigned long long)g->sector, g->nr);
    return VIRTIO_BLK_S_OK;
}

static uint8_t do_range(struct virtio_blk *b, struct blk_req *r, const struct range *g)
{
    uint64_t off = g->sector * SECTOR_SIZE, len = (uint64_t)g->nr * SECTOR_SIZE;
    int rc;

    if (r->type == VIRTIO_BLK_T_DISCARD)
        rc = blk_discard(b->blk, off, len);
    else
        rc = blk_write_zeroes(b->blk, off, len, g->flags & VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP);
    if (rc == VMM_OK)
        return VIRTIO_BLK_S_OK;
    return rc == VMM_ERR_UNSUPPORTED ? VIRTIO_BLK_S_UNSUPP : VIRTIO_BLK_S_IOERR;
}

static uint8_t do_ranges(struct virtio_blk *b, struct blk_req *r)
{
    bool zeroes = r->type == VIRTIO_BLK_T_WRITE_ZEROES;
    unsigned i, max = zeroes ? VIRTIO_BLK_MAX_ZEROES_SEG : VIRTIO_BLK_MAX_DISCARD_SEG;
    struct virtio_blk_discard_write_zeroes raw[VIRTIO_BLK_MAX_DISCARD_SEG];
    struct range g[VIRTIO_BLK_MAX_DISCARD_SEG];
    unsigned n = r->out_len / sizeof(raw[0]);
    uint8_t st = VIRTIO_BLK_S_OK;

    if (!accepted(b, zeroes ? VIRTIO_BLK_F_WRITE_ZEROES : VIRTIO_BLK_F_DISCARD))
        return bad_req(b, r, VIRTIO_BLK_S_UNSUPP, "feature was not negotiated");
    if (n == 0 || r->out_len % sizeof(raw[0]) || n > max)
        return bad_req(b, r, VIRTIO_BLK_S_IOERR, "%u bytes of segments, expected 1..%u of 16",
                       r->out_len, max);
    vq_iov_copy_out(raw, b->iov, out_data(b, r));
    /* 全部检查完再动手：一个不合法的请求不留下做了一半的结果 */
    for (i = 0; i < n && st == VIRTIO_BLK_S_OK; i++) {
        g[i] = (struct range){ le64toh(raw[i].sector), le32toh(raw[i].num_sectors),
                               le32toh(raw[i].flags) };
        st = check_range(b, r, &g[i]);
    }
    for (i = 0; i < n && st == VIRTIO_BLK_S_OK; i++)
        st = do_range(b, r, &g[i]);
    return st == VIRTIO_BLK_S_OK && zeroes ? write_done(b, r) : st;
}

static uint8_t execute(struct virtio_blk *b, struct blk_req *r)
{
    switch (r->type) {
    case VIRTIO_BLK_T_IN:           return do_rw(b, r, false);
    case VIRTIO_BLK_T_OUT:          return do_rw(b, r, true);
    case VIRTIO_BLK_T_FLUSH:        return do_flush(b, r);
    case VIRTIO_BLK_T_GET_ID:       return do_get_id(b, r);
    case VIRTIO_BLK_T_DISCARD:
    case VIRTIO_BLK_T_WRITE_ZEROES: return do_ranges(b, r);
    default:
        return bad_req(b, r, VIRTIO_BLK_S_UNSUPP, "type not supported");
    }
}

/* ------------------------------------------------------------------ */
/* 队列                                                                */
/* ------------------------------------------------------------------ */

/* 处理一条 chain 并还回去，返回用掉的额度（见 VIRTIO_BLK_BATCH）。没有请求头或
 * 状态字节时队列进入 broken */
static unsigned handle_elem(struct virtio_blk *b, unsigned qi, struct vq_elem *e)
{
    struct vq *q = &b->vd.queues[qi].vq;
    uint64_t out = vq_seg_len(e->seg, e->n_out), in = vq_seg_len(e->seg + e->n_out, e->n_in);
    struct blk_req r = { .e = e, .qi = qi };
    struct virtio_blk_outhdr hdr;
    const struct vq_seg *last;
    uint8_t st;

    if (out < sizeof(hdr) || in < 1) {
        vq_fail_elem(q, e, "block request needs a 16-byte header and a status byte");
        return 0;
    }
    vq_iov_copy_out(&hdr, b->iov, vq_seg_slice(b->iov, e->seg, e->n_out, 0, sizeof(hdr)));
    r.type    = le32toh(hdr.type);
    r.sector  = le64toh(hdr.sector);
    /* 整条 chain 不超过 4 GiB，virtqueue 已经检查过 */
    r.out_len = (uint32_t)(out - sizeof(hdr));
    r.in_len  = (uint32_t)(in - 1);

    st = execute(b, &r);
    if (st != VIRTIO_BLK_S_OK || (r.type != VIRTIO_BLK_T_IN && r.type != VIRTIO_BLK_T_GET_ID))
        zero_in_data(b, &r);
    last = &e->seg[e->n_out + e->n_in - 1];
    ((uint8_t *)last->hva)[last->len - 1] = st;
    vq_push(q, e, (uint32_t)in);
    return r.flushed ? VIRTIO_BLK_BATCH : 1 + (unsigned)((out + in) / 65536);
}

static bool blk_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_blk *b = (struct virtio_blk *)vd;
    struct vq *q = &vd->queues[qi].vq;
    struct vq_elem e = { .seg = b->seg, .cap = VIRTIO_BLK_QUEUE_SIZE };
    unsigned left = VIRTIO_BLK_BATCH, cost;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            cost = handle_elem(b, qi, &e);
            left -= cost < left ? cost : left;
            vq_flush(q);
            virtio_queue_notify(vd, qi);
        }
        /* 通知还关着就返回：下一轮由本层重新写 eventfd 触发，不靠驱动 kick */
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

static const struct virtio_dev_ops blk_ops = {
    .handle_queue = blk_handle_queue,
};

/* ------------------------------------------------------------------ */
/* feature 和配置空间                                                  */
/* ------------------------------------------------------------------ */

void virtio_blk_init(struct virtio_blk *b, const char *name, struct blockdev *blk,
                     unsigned nr_queues)
{
    struct virtio_dev *vd = &b->vd;
    struct virtio_blk_config *c = &b->cfg;

    b->blk     = blk;
    b->sectors = blk->size / SECTOR_SIZE;

    vd->name         = name;
    vd->device_id    = VIRTIO_ID_BLOCK;
    vd->ops          = &blk_ops;
    vd->nr_queues    = nr_queues;
    vd->queue_size   = VIRTIO_BLK_QUEUE_SIZE;
    vd->config       = c;
    vd->config_len   = VIRTIO_BLK_CONFIG_LEN;
    vd->dev_features = FEATURE(VIRTIO_BLK_F_SEG_MAX) | FEATURE(VIRTIO_BLK_F_BLK_SIZE) |
                       FEATURE(VIRTIO_BLK_F_FLUSH) | FEATURE(VIRTIO_BLK_F_MQ);

    c->capacity   = htole64(b->sectors);
    c->seg_max    = htole32(VIRTIO_BLK_SEG_MAX);
    c->blk_size   = htole32(SECTOR_SIZE);
    c->num_queues = htole16((uint16_t)nr_queues);
    if (blk->read_only) {
        vd->dev_features |= FEATURE(VIRTIO_BLK_F_RO);
        return;
    }
    vd->dev_features |= FEATURE(VIRTIO_BLK_F_DISCARD) | FEATURE(VIRTIO_BLK_F_WRITE_ZEROES);
    c->max_discard_sectors      = htole32(VIRTIO_BLK_MAX_DISCARD_SECTORS);
    c->max_discard_seg          = htole32(VIRTIO_BLK_MAX_DISCARD_SEG);
    c->discard_sector_alignment = htole32(blk->alloc_size / SECTOR_SIZE);
    c->max_write_zeroes_sectors = htole32(VIRTIO_BLK_MAX_ZEROES_SECTORS);
    c->max_write_zeroes_seg     = htole32(VIRTIO_BLK_MAX_ZEROES_SEG);
    c->write_zeroes_may_unmap   = 1;
}

/* ------------------------------------------------------------------ */
/* --device virtio-blk-pci / virtio-blk-mmio                           */
/* ------------------------------------------------------------------ */

/* vdpa= 时磁盘整个由 vDPA 设备提供（vhost/vdpa.h），blk 不用 */
struct blk_glue {
    struct virtio_bind bind;
    struct virtio_blk  blk;
    unsigned           nr_queues;     /* 0 表示没写，attach 时取 vCPU 数 */
    char              *vdpa_path;
    struct vdpa_dev    vdpa;
};

static int blk_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    const char *vdpa = opts_get(o, "vdpa");
    struct blk_glue *d;
    unsigned nr;

    /* 存储和队列数都由 vDPA 设备决定 */
    if (vdpa && (opts_get(o, "drive") || opts_get(o, "num-queues"))) {
        vmm_err("%s: vdpa= takes the disk from the vDPA device, "
                "drive= and num-queues= do not apply", name);
        return VMM_ERR_INVAL;
    }
    if ((!vdpa && !opts_require(o, "drive")) ||
        opts_get_uint(o, "num-queues", 1, VIRTIO_MAX_QUEUES, 0, &nr) != VMM_OK)
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK ||
        (vdpa && !(d->vdpa_path = strdup(vdpa)))) {
        free(d);
        return VMM_ERR_INVAL;
    }
    d->nr_queues = nr;
    *dev = d;
    return VMM_OK;
}

static int blk_pci_create(const struct opts *o, void **dev)
{
    return blk_create(o, dev, VIRTIO_BIND_PCI, "virtio-blk-pci");
}

static int blk_mmio_create(const struct opts *o, void **dev)
{
    return blk_create(o, dev, VIRTIO_BIND_MMIO, "virtio-blk-mmio");
}

static int blk_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct blk_glue *d = dev->dev;
    struct blockdev *blk = dev->blk;
    int r;

    if (d->vdpa_path) {
        r = vdpa_dev_open(&d->vdpa, d->vdpa_path, VIRTIO_ID_BLOCK, d->bind.name,
                          ctx->vm, ctx->loop);
        return r != VMM_OK ? r : virtio_bind_attach(&d->bind, &d->vdpa.vd, ctx);
    }
    virtio_blk_init(&d->blk, d->bind.name, blk,
                    d->nr_queues ? d->nr_queues : (unsigned)ctx->vm->nr_vcpus);
    vmm_info("virtio-blk: drive %s (%llu sectors%s), %u queues", blk->id,
             (unsigned long long)d->blk.sectors, blk->read_only ? ", read-only" : "",
             d->blk.vd.nr_queues);
    if (blk->size % SECTOR_SIZE)
        vmm_warn("virtio-blk: drive %s: size %llu is not a multiple of %u, the last %llu bytes are not addressable",
                 blk->id, (unsigned long long)blk->size, SECTOR_SIZE,
                 (unsigned long long)(blk->size % SECTOR_SIZE));
    return virtio_bind_attach(&d->bind, &d->blk.vd, ctx);
}

static void blk_reset(void *dev)
{
    struct blk_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

static const char *const blk_pci_props[] = {
    "driver", "drive", "num-queues", "vdpa", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const blk_mmio_props[] = {
    "driver", "drive", "num-queues", "vdpa", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

const struct vmm_device_type virtio_blk_pci_device_type = {
    .name   = "virtio-blk-pci",
    .desc   = "virtio disk (modern virtio-pci) on drive= (num-queues= defaults to the vCPU count) or vdpa=/dev/vhost-vdpa-N, ioeventfd=/irqfd= default on",
    .props  = blk_pci_props,
    .create = blk_pci_create,
    .attach = blk_attach,
    .reset  = blk_reset,
};

const struct vmm_device_type virtio_blk_mmio_device_type = {
    .name   = "virtio-blk-mmio",
    .desc   = "virtio disk (virtio-mmio) on drive= (num-queues= defaults to the vCPU count) or vdpa=/dev/vhost-vdpa-N, discovery=acpi|cmdline (default acpi), ioeventfd= default on",
    .props  = blk_mmio_props,
    .create = blk_mmio_create,
    .attach = blk_attach,
    .reset  = blk_reset,
};
