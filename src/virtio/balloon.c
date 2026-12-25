/* src/virtio/balloon.c — virtio 内存气球的队列和配置空间，见 include/virtio/balloon.h */
#include <endian.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "memory.h"
#include "virtio/balloon.h"

_Static_assert(offsetof(struct virtio_balloon, vd) == 0, "vd is cast back to the balloon");
_Static_assert(sizeof(struct virtio_balloon_stat) == 10, "statistics layout");

#define BIT(n)      (1u << (n))
#define PAGE_SHIFT  VIRTIO_BALLOON_PFN_SHIFT
/* 一次回调最多处理的请求数，之后把锁让给别人 */
#define BATCH       32

/* ------------------------------------------------------------------ */
/* inflate、deflate                                                    */
/* ------------------------------------------------------------------ */

static uint64_t discard_run(struct virtio_balloon *b, uint32_t first, uint32_t nr)
{
    uint64_t gpa = (uint64_t)first << PAGE_SHIFT, len = (uint64_t)nr << PAGE_SHIFT;

    switch (mem_discard(b->vd.vm, gpa, len)) {
    case VMM_OK:
        return len;
    case VMM_ERR_GUEST:
        virtio_guest_warn(&b->vd, "pages 0x%x to 0x%x are not all guest RAM, ignored", first,
                          first + nr - 1);
        return 0;
    default:
        return 0;
    }
}

/* 页号大多是连续的，升序或降序由 guest 的分配器决定。相邻的合并成一段，既少很多次系统
 * 调用，KVM 也只需要作废一次页表。一段不跨 RAM 的边界，否则界内的也还不成 */
static void inflate(struct virtio_balloon *b, const struct iovec *iov, int n, size_t len)
{
    const struct vmm_mem_slot *s = NULL;
    uint32_t first = 0, nr = 0;
    size_t off;

    for (off = 0; off < len; off += 4) {
        uint32_t pfn;
        uint64_t gpa;

        iov_read(iov, n, off, &pfn, sizeof(pfn));
        pfn = le32toh(pfn);
        gpa = (uint64_t)pfn << PAGE_SHIFT;
        if (nr && s && gpa >= s->gpa && gpa < s->gpa + s->size) {
            if (pfn == first + nr) {
                nr++;
                continue;
            }
            if (pfn + 1 == first) {
                first--;
                nr++;
                continue;
            }
        }
        if (nr)
            b->inflated += discard_run(b, first, nr);
        first = pfn;
        nr = 1;
        s = mem_find_slot(b->vd.vm, gpa);
    }
    if (nr)
        b->inflated += discard_run(b, first, nr);
}

/* 一个 inflate 或 deflate 请求：le32 页号的数组，全部是设备可读的。拿回去的页什么都不用
 * 做，但请求同样要检查和归还 */
static void handle_pfns(struct virtio_balloon *b, struct vq *q, const struct vq_elem *e,
                        bool in)
{
    struct iovec iov[VIRTIO_BALLOON_QUEUE_SIZE];
    uint64_t len = vq_seg_len(e->seg, e->n_out);
    int n;

    if (e->n_in || !len || len % 4 || len / 4 > VIRTIO_BALLOON_MAX_PFNS) {
        vq_fail_elem(q, e, "expected 1 to 65536 page numbers of 4 bytes, device-readable");
        return;
    }
    n = vq_seg_slice(iov, e->seg, e->n_out, 0, len);
    if (in)
        inflate(b, iov, n, len);
    vq_push(q, e, 0);
}

/* ------------------------------------------------------------------ */
/* 空闲页上报                                                          */
/* ------------------------------------------------------------------ */

/* 请求的 buffer 就是空闲内存本身，内容归还之后可以是任何东西。例外是协商了
 * PAGE_POISON：驱动说空闲页里填着 poison_val 并且以后会检查，而还掉的页再出现时是 0，
 * 所以 poison_val 不是 0 时只归还请求，不还内存 */
static void handle_report(struct virtio_balloon *b, struct vq *q, const struct vq_elem *e)
{
    unsigned i;

    if (e->n_out || !(b->vd.driver_features & BIT(VIRTIO_BALLOON_F_REPORTING))) {
        vq_fail_elem(q, e, "free page reports are device-writable and need the feature");
        return;
    }
    for (i = 0; i < e->n_in && !b->cfg.poison_val; i++)
        if (mem_discard(b->vd.vm, e->seg[i].gpa, e->seg[i].len) == VMM_OK)
            b->reported += e->seg[i].len;
    vq_push(q, e, 0);
}

/* ------------------------------------------------------------------ */
/* 统计                                                                */
/* ------------------------------------------------------------------ */

static void push_stats_buffer(struct virtio_balloon *b)
{
    struct vq_elem e = { .ref = b->stats_ref };

    b->stats_held = false;
    vq_push(&b->vd.queues[VIRTIO_BALLOON_VQ_STATS].vq, &e, 0);
}

static void handle_stats(struct virtio_balloon *b, struct vq *q, const struct vq_elem *e)
{
    struct iovec iov[VIRTIO_BALLOON_QUEUE_SIZE];
    struct virtio_balloon_stat st;
    size_t off;
    int n;

    if (e->n_in) {
        vq_fail_elem(q, e, "statistics are device-readable");
        return;
    }
    /* 驱动最多放一个。多出来的话留新的，旧的还回去 */
    if (b->stats_held)
        push_stats_buffer(b);
    n = vq_seg_slice(iov, e->seg, e->n_out, 0, UINT64_MAX);
    b->stats_have = 0;
    for (off = 0; iov_read(iov, n, off, &st, sizeof(st)) == sizeof(st); off += sizeof(st)) {
        uint16_t tag = le16toh(st.tag);

        /* 不认识的统计项忽略，驱动可能比设备新 */
        if (tag < VIRTIO_BALLOON_S_NR) {
            b->stats[tag] = le64toh(st.val);
            b->stats_have |= BIT(tag);
        }
    }
    b->stats_ref  = e->ref;
    b->stats_held = true;
    b->stats_done(b->stats_opaque, true);
}

bool virtio_balloon_request_stats(struct virtio_balloon *b)
{
    if (!virtio_queue_live(&b->vd, VIRTIO_BALLOON_VQ_STATS))
        return false;
    if (b->stats_held) {
        push_stats_buffer(b);
        vq_flush(&b->vd.queues[VIRTIO_BALLOON_VQ_STATS].vq);
        virtio_queue_notify(&b->vd, VIRTIO_BALLOON_VQ_STATS);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* virtio 设备                                                         */
/* ------------------------------------------------------------------ */

static bool balloon_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_balloon *b = (struct virtio_balloon *)vd;
    struct vq *q = &vd->queues[qi].vq;
    struct vq_elem e = { .seg = b->seg, .cap = VIRTIO_BALLOON_QUEUE_SIZE };
    unsigned left = BATCH;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            left--;
            switch (qi) {
            case VIRTIO_BALLOON_VQ_INFLATE: handle_pfns(b, q, &e, true);  break;
            case VIRTIO_BALLOON_VQ_DEFLATE: handle_pfns(b, q, &e, false); break;
            case VIRTIO_BALLOON_VQ_STATS:   handle_stats(b, q, &e);       break;
            default:                        handle_report(b, q, &e);      break;
            }
        }
        vq_flush(q);
        virtio_queue_notify(vd, qi);
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

/* 驱动只写两个字段，spec 要求按字段的宽度访问 */
static void balloon_config_write(struct virtio_dev *vd, unsigned off, unsigned len,
                                 const void *buf)
{
    struct virtio_balloon *b = (struct virtio_balloon *)vd;

    if (len == 4 && off == offsetof(struct virtio_balloon_config, actual))
        memcpy(&b->cfg.actual, buf, 4);
    /* 空闲页里填的是什么，设备开始处理上报之前就要定下来 */
    else if (len == 4 && off == offsetof(struct virtio_balloon_config, poison_val) &&
             (vd->driver_features & BIT(VIRTIO_BALLOON_F_PAGE_POISON)) &&
             !(vd->status & VIRTIO_CONFIG_S_DRIVER_OK))
        memcpy(&b->cfg.poison_val, buf, 4);
    else
        virtio_guest_warn(vd, "config write at offset %u, %u bytes: not writable now", off, len);
}

/* 复位之后 guest 可以用全部内存，气球是空的 */
static void balloon_reset(struct virtio_dev *vd)
{
    struct virtio_balloon *b = (struct virtio_balloon *)vd;

    b->cfg.actual     = 0;
    b->cfg.poison_val = 0;
    b->stats_held     = false;
    b->stats_have     = 0;
    b->stats_done(b->stats_opaque, false);
}

static const struct virtio_dev_ops balloon_ops = {
    .handle_queue = balloon_handle_queue,
    .config_write = balloon_config_write,
    .reset        = balloon_reset,
};

void virtio_balloon_init(struct virtio_balloon *b, const char *name, bool deflate_on_oom,
                         bool free_page_reporting)
{
    b->vd.name         = name;
    b->vd.device_id    = VIRTIO_ID_BALLOON;
    b->vd.ops          = &balloon_ops;
    b->vd.nr_queues    = VIRTIO_BALLOON_NR_VQS;
    b->vd.queue_size   = VIRTIO_BALLOON_QUEUE_SIZE;
    b->vd.config       = &b->cfg;
    b->vd.config_len   = sizeof(b->cfg);
    b->vd.dev_features = BIT(VIRTIO_BALLOON_F_STATS_VQ);
    if (deflate_on_oom)
        b->vd.dev_features |= BIT(VIRTIO_BALLOON_F_DEFLATE_ON_OOM);
    /* 给空闲页填值或清零的 guest 只在能告诉设备填的是什么时才肯上报 */
    if (free_page_reporting)
        b->vd.dev_features |= BIT(VIRTIO_BALLOON_F_REPORTING) | BIT(VIRTIO_BALLOON_F_PAGE_POISON);
}

void virtio_balloon_set_target(struct virtio_balloon *b, uint32_t pages)
{
    b->cfg.num_pages = htole32(pages);
    virtio_config_changed(&b->vd);
}

uint32_t virtio_balloon_target(const struct virtio_balloon *b) { return le32toh(b->cfg.num_pages); }
uint32_t virtio_balloon_actual(const struct virtio_balloon *b) { return le32toh(b->cfg.actual); }
