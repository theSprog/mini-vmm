/* src/virtio/virtqueue.c — virtqueue 的公共接口和 split 格式，接口和约定见
 * include/virtio/virtqueue.h；packed 格式在 virtqueue_packed.c
 *
 * guest 内存里的环随时可能被 vCPU 并发改写，所以对环的读取遵守两条（packed
 * 一侧同样遵守，同步字段换成描述符的 flags）：
 *   - 每个字段只读一次，读进局部变量后只用局部变量。否则检查时读到的值和
 *     使用时读到的值可以不同（TOCTOU），越界检查就形同虚设。descriptor
 *     整条拷进局部再加编译器屏障，防止编译器把对局部的使用改回重读源地址。
 *   - 和驱动之间的先后顺序只靠 idx 字段：acquire 读 avail.idx 之后才读
 *     avail ring 和 descriptor，used 条目写完之后 release 写 used.idx。
 * 字段都是小端，读写经 le*toh / htole*，在 x86 上是空操作。
 */
#include <endian.h>
#include <inttypes.h>
#include <string.h>

#include "vmm.h"
#include "virtio/virtqueue_impl.h"

/* 三块环在 guest 内存里的布局，来自 spec 的 Split Virtqueues 一章 */
struct vq_ring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct vq_ring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];    /* num 项，之后是 used_event */
};

struct vq_ring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vq_ring_used {
    uint16_t                 flags;
    uint16_t                 idx;
    struct vq_ring_used_elem ring[];   /* num 项，之后是 avail_event */
};

_Static_assert(sizeof(struct vq_ring_desc) == 16, "descriptor layout");
_Static_assert(sizeof(struct vq_ring_used_elem) == 8, "used element layout");


/* indirect table 的地址 spec 没有要求对齐，不能按字段做原子读，也不能
 * 把它当 struct vq_ring_desc 指针用（未对齐的结构体指针本身就是未定义
 * 行为），所以按字节地址整条拷贝；拷贝后加编译器屏障同样保证每个字段只
 * 取一次 */
static void load_desc(struct vq_ring_desc *d, const unsigned char *src)
{
    memcpy(d, src, sizeof(*d));
    vq_barrier();
    d->addr  = le64toh(d->addr);
    d->len   = le32toh(d->len);
    d->flags = le16toh(d->flags);
    d->next  = le16toh(d->next);
}

static uint16_t *used_event(const struct vq *q)
{
    return &q->split.avail->ring[q->cfg.num];
}

static uint16_t *avail_event(const struct vq *q)
{
    return (uint16_t *)&q->split.used->ring[q->cfg.num];
}

/* ------------------------------------------------------------------ */
/* 启用与复位                                                          */
/* ------------------------------------------------------------------ */

int vq_map_ring(struct vq *q, const char *name, uint64_t gpa,
                uint64_t len, uint64_t align, void **hva)
{
    if (gpa & (align - 1)) {
        vmm_guest_warn("virtqueue %u: %s ring at GPA 0x%" PRIx64
                       " is not %" PRIu64 "-byte aligned",
                       q->cfg.index, name, gpa, align);
        return VMM_ERR_GUEST;
    }
    if (q->mem.map(q->mem.opaque, gpa, len, hva)) {
        vmm_guest_warn("virtqueue %u: %s ring GPA [0x%" PRIx64 ", +0x%" PRIx64
                       ") is not guest RAM", q->cfg.index, name, gpa, len);
        return VMM_ERR_GUEST;
    }
    return 0;
}

int vq_enable(struct vq *q, const struct vq_config *cfg,
              const struct vq_mem *mem)
{
    uint64_t n = cfg->num;
    void *desc, *avail, *used;

    memset(q, 0, sizeof(*q));
    q->cfg = *cfg;
    q->mem = *mem;

    if (cfg->packed) {
        if (vqp_enable(q) != 0) {
            q->broken = true;
            return VMM_ERR_GUEST;
        }
        q->enabled = true;
        return 0;
    }
    if (n == 0 || n > VQ_MAX_SIZE || (n & (n - 1))) {
        vmm_guest_warn("virtqueue %u: queue size %u is not a power of 2 in 1..%u",
                       cfg->index, cfg->num, VQ_MAX_SIZE);
        q->broken = true;
        return VMM_ERR_GUEST;
    }

    /* 各块环的大小和对齐来自 spec。avail 和 used 末尾的 used_event /
     * avail_event 不论是否协商 EVENT_IDX 都计入，spec 给出的大小就包含它们 */
    if (vq_map_ring(q, "descriptor", cfg->desc_gpa, 16 * n, 16, &desc) ||
        vq_map_ring(q, "avail", cfg->avail_gpa, 6 + 2 * n, 2, &avail) ||
        vq_map_ring(q, "used", cfg->used_gpa, 6 + 8 * n, 4, &used)) {
        q->broken = true;
        return VMM_ERR_GUEST;
    }

    q->split.desc  = desc;
    q->split.avail = avail;
    q->split.used  = used;
    q->enabled     = true;
    return 0;
}

void vq_split_rings(const struct vq *q, void *hva[3])
{
    hva[0] = q->split.desc;
    hva[1] = q->split.avail;
    hva[2] = q->split.used;
}

uint16_t vq_split_next_avail(const struct vq *q)
{
    return q->split.last_avail;
}

void vq_split_resume(struct vq *q)
{
    uint16_t idx = vq_ld16(&q->split.used->idx);

    q->split.last_avail     = idx;
    q->split.used_idx       = idx;
    q->split.signalled_used = idx;
}

void vq_reset(struct vq *q)
{
    memset(q, 0, sizeof(*q));
}

bool vq_broken(const struct vq *q)
{
    return q->broken;
}

/* ------------------------------------------------------------------ */
/* 取 chain                                                            */
/* ------------------------------------------------------------------ */

/* 沿 chain 走的位置。table/size 起初是队列自己的 descriptor table，遇到
 * INDIRECT 后换成那张 indirect table */
struct walk {
    uint16_t             head;
    const unsigned char *table;
    unsigned             size;
    unsigned             idx;
    unsigned             steps;     /* 在当前这张表里走过的 descriptor 数 */
    bool                 indirect;
    uint64_t             total;     /* 已经走过的长度之和 */
};

/* chain 里某条 descriptor 不合法：打一条诊断，队列进入 broken，值是 VQ_BROKEN。
 * 是宏而不是函数，这样每种错误各自计数 */
#define bad_desc(q, w, d, why)                                                \
    ({                                                                        \
        vmm_guest_warn("virtqueue %u: %s: head %u, %s desc %u addr 0x%" PRIx64 \
                       " len %" PRIu32 " flags 0x%x next %u",                 \
                       (q)->cfg.index, why, (w)->head,                        \
                       (w)->indirect ? "indirect" : "direct", (w)->idx,       \
                       (d)->addr, (d)->len, (d)->flags, (d)->next);           \
        (q)->broken = true;                                                   \
        VQ_BROKEN;                                                            \
    })

/* d 带 INDIRECT：检查后把 w 切到它指向的 indirect table。spec 允许 chain
 * 先有若干 direct descriptor，最后一条是 INDIRECT */
static enum vq_pop_result enter_indirect(struct vq *q, struct walk *w,
                                         const struct vq_ring_desc *d)
{
    void *hva;

    if (!q->cfg.indirect)
        return bad_desc(q, w, d, "INDIRECT without VIRTIO_F_INDIRECT_DESC");
    if (w->indirect)
        return bad_desc(q, w, d, "INDIRECT inside an indirect table");
    if (d->flags & VQ_DESC_F_NEXT)
        return bad_desc(q, w, d, "INDIRECT together with NEXT");
    if (d->len == 0 || d->len % sizeof(struct vq_ring_desc))
        return bad_desc(q, w, d,
                        "indirect table length is not a positive multiple of 16");
    if (q->mem.map(q->mem.opaque, d->addr, d->len, &hva))
        return bad_desc(q, w, d, "indirect table is not guest RAM");

    w->table    = hva;
    /* next 只有 16 位，更后面的项走不到，走过 65536 步也必然成环。截断不改变
     * 任何合法 chain，只是不让驱动用一张声明为几 GiB 的表加上长度为 0 的自环
     * 把本线程（连同它持有的锁）占住 */
    w->size     = d->len / sizeof(struct vq_ring_desc);
    if (w->size > UINT16_MAX + 1u)
        w->size = UINT16_MAX + 1u;
    w->indirect = true;
    w->steps    = 0;
    w->idx      = 0;
    return VQ_GOT;
}

const char *vq_add_buf(struct vq *q, struct vq_elem *e, uint64_t *total, const struct vq_buf *b)
{
    struct vq_seg *s;
    unsigned n;
    void *hva;

    if (!b->write && e->n_in)
        return "device-readable descriptor after a device-writable one";
    *total += b->len;
    if (*total > UINT32_MAX)
        return "chain length exceeds 4 GiB";
    if (b->len == 0)
        return NULL;

    n = (unsigned)e->n_out + e->n_in;
    if (n >= e->cap)
        return "chain has more segments than the device accepts";
    if (q->mem.map(q->mem.opaque, b->addr, b->len, &hva))
        return "buffer is not guest RAM";

    s = &e->seg[n];
    s->hva = hva;
    s->gpa = b->addr;
    s->len = b->len;
    if (b->write)
        e->n_in++;
    else
        e->n_out++;
    return NULL;
}

/* 把一条普通 descriptor 追加成 e 的一段 */
static enum vq_pop_result add_seg(struct vq *q, struct walk *w,
                                  struct vq_elem *e,
                                  const struct vq_ring_desc *d)
{
    const struct vq_buf b = {
        .addr = d->addr, .len = d->len, .write = d->flags & VQ_DESC_F_WRITE,
    };
    const char *why = vq_add_buf(q, e, &w->total, &b);

    return why ? bad_desc(q, w, d, why) : VQ_GOT;
}

/* 从 head 开始展开整条 chain 填进 e */
static enum vq_pop_result read_chain(struct vq *q, struct vq_elem *e,
                                     uint16_t head)
{
    struct walk w = {
        .head  = head,
        .table = (const unsigned char *)q->split.desc,
        .size  = q->cfg.num,
        .idx   = head,
    };
    struct vq_ring_desc d = {0};
    enum vq_pop_result r;

    e->ref = (struct vq_ref){ .id = head, .cursor = q->split.last_avail };
    e->n_out = e->n_in = 0;

    for (;;) {
        /* 每张表里走过的 descriptor 不会多于表的项数，多了必然成环。
         * spec 要求整条 chain 不长于 Queue Size，direct 部分正好是这个
         * 上限；indirect table 的项数由驱动自己声明，以它为上限。
         * 报错时 d 还是上一条 descriptor，它的 next 就是成环的那一跳 */
        if (++w.steps > w.size)
            return bad_desc(q, &w, &d,
                            "descriptor chain loops or is longer than its table");
        load_desc(&d, w.table + w.idx * sizeof(struct vq_ring_desc));

        if (d.flags & VQ_DESC_F_INDIRECT) {
            r = enter_indirect(q, &w, &d);
            if (r != VQ_GOT)
                return r;
            continue;
        }

        r = add_seg(q, &w, e, &d);
        if (r != VQ_GOT)
            return r;

        if (!(d.flags & VQ_DESC_F_NEXT))
            return VQ_GOT;
        if (d.next >= w.size)
            return bad_desc(q, &w, &d, "next index out of range");
        w.idx = d.next;
    }
}

enum vq_pop_result vq_pop(struct vq *q, struct vq_elem *e)
{
    uint16_t avail_idx, head, pending;
    enum vq_pop_result r;

    if (q->broken)
        return VQ_BROKEN;
    if (!q->enabled)
        return VQ_EMPTY;
    if (q->cfg.packed)
        return vqp_pop(q, e);

    /* acquire：驱动先写 avail ring 和 descriptor 再 release 写 idx，
     * 这里读到新 idx 之后，后面对它们的读取才能看到驱动写的内容 */
    avail_idx = vq_ld16_acquire(&q->split.avail->idx);
    pending = (uint16_t)(avail_idx - q->split.last_avail);
    if (pending == 0)
        return VQ_EMPTY;
    if (pending > q->cfg.num) {
        vmm_guest_warn("virtqueue %u: avail idx %u is %u entries ahead of "
                       "last_avail %u, more than queue size %u",
                       q->cfg.index, avail_idx, pending, q->split.last_avail, q->cfg.num);
        q->broken = true;
        return VQ_BROKEN;
    }

    head = vq_ld16(&q->split.avail->ring[q->split.last_avail & (q->cfg.num - 1)]);
    if (head >= q->cfg.num) {
        vmm_guest_warn("virtqueue %u: avail ring entry %u holds head %u, "
                       "queue size %u", q->cfg.index, q->split.last_avail, head,
                       q->cfg.num);
        q->broken = true;
        return VQ_BROKEN;
    }

    r = read_chain(q, e, head);
    if (r == VQ_GOT)
        q->split.last_avail++;
    return r;
}

void vq_fail_elem(struct vq *q, const struct vq_elem *e, const char *why)
{
    unsigned i;

    vmm_guest_warn("virtqueue %u: %s: %s %u, %u out + %u in segments",
                   q->cfg.index, why, q->cfg.packed ? "buffer id" : "head", e->ref.id,
                   e->n_out, e->n_in);
    for (i = 0; i < (unsigned)e->n_out + e->n_in; i++)
        vmm_guest_warn("virtqueue %u:   seg %u %s GPA 0x%" PRIx64 " len %" PRIu32,
                       q->cfg.index, i, i < e->n_out ? "out" : "in",
                       e->seg[i].gpa, e->seg[i].len);
    q->broken = true;
}

/* ------------------------------------------------------------------ */
/* 归还与通知                                                          */
/* ------------------------------------------------------------------ */

void vq_set_sink(struct vq *q, const struct vq_sink *sink, void *opaque)
{
    q->sink = sink;
    q->sink_opaque = opaque;
}

void vq_push(struct vq *q, const struct vq_elem *e, uint32_t written)
{
    if (!q->enabled || q->broken)
        return;
    if (q->sink)
        q->sink->push(q->sink_opaque, &e->ref, written);
    else
        vq_push_now(q, &e->ref, written);
}

void vq_push_now(struct vq *q, const struct vq_ref *ref, uint32_t written)
{
    struct vq_ring_used_elem *u;

    if (!q->enabled || q->broken)
        return;
    if (q->cfg.packed) {
        vqp_push(q, ref, written);
        return;
    }
    u = &q->split.used->ring[q->split.used_idx & (q->cfg.num - 1)];
    vq_st32(&u->id, ref->id);
    vq_st32(&u->len, written);
    q->split.used_idx++;
    q->pushed = true;
}

void vq_flush(struct vq *q)
{
    if (q->enabled && q->sink)
        q->sink->flush(q->sink_opaque);
    else
        vq_flush_now(q);
}

void vq_flush_now(struct vq *q)
{
    if (!q->enabled)
        return;
    if (q->cfg.packed) {
        vqp_flush(q);
        return;
    }
    /* release：上面写的 used 条目先于新 idx 对驱动可见 */
    __atomic_store_n(&q->split.used->idx, htole16(q->split.used_idx), __ATOMIC_RELEASE);
}

/* spec 的 vring_need_event：驱动要求设备写完下标为 event 的 used 条目
 * 后通知，判断 event 是否落在这次新发布的条目 [old, new) 里 */
static bool need_event(uint16_t event, uint16_t new_idx, uint16_t old)
{
    return (uint16_t)(new_idx - event - 1) < (uint16_t)(new_idx - old);
}

bool vq_should_interrupt(struct vq *q)
{
    uint16_t old;

    if (!q->enabled || !q->pushed)
        return false;
    if (q->cfg.packed)
        return vqp_should_interrupt(q);
    old = q->split.signalled_used;

    /* 全屏障：used.idx 的写必须先于对 used_event / avail.flags 的读。
     * 否则可能读到驱动更新前的旧值而跳过通知，同时驱动看到的又是旧的
     * used.idx，以为还没完成，双方互相等待 */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    q->split.signalled_used = q->split.used_idx;
    q->pushed = false;

    if (q->cfg.event_idx)
        return need_event(vq_ld16(used_event(q)), q->split.used_idx, old);
    return !(vq_ld16(&q->split.avail->flags) & VQ_AVAIL_F_NO_INTERRUPT);
}

uint64_t vq_seg_len(const struct vq_seg *s, unsigned n)
{
    uint64_t t = 0;

    while (n--)
        t += (s++)->len;
    return t;
}

int vq_seg_slice(struct iovec *iov, const struct vq_seg *s, unsigned n, uint64_t skip,
                 uint64_t len)
{
    int k = 0;

    for (; n && len; n--, s++) {
        uint64_t part;

        if (skip >= s->len) {
            skip -= s->len;
            continue;
        }
        part = s->len - skip;
        if (part > len)
            part = len;
        iov[k].iov_base  = (uint8_t *)s->hva + skip;
        iov[k++].iov_len = part;
        len -= part;
        skip = 0;
    }
    return k;
}

void vq_iov_copy_out(void *dst, const struct iovec *iov, int n)
{
    uint8_t *d = dst;

    for (; n--; iov++) {
        memcpy(d, iov->iov_base, iov->iov_len);
        d += iov->iov_len;
    }
    vq_barrier();
}

void vq_rewind(struct vq *q, const struct vq_ref *first)
{
    if (q->cfg.packed)
        vqp_rewind(q, first);
    else
        q->split.last_avail = first->cursor;
}

void vq_kick_disable(struct vq *q)
{
    if (!q->enabled || q->broken)
        return;
    if (q->cfg.packed) {
        vqp_kick_disable(q);
        return;
    }
    /* EVENT_IDX 时 flags 由 spec 规定设备不用，驱动只看 avail_event。只是不再
     * 更新它不够：vq_kick_enable 之后驱动可能还没有越过它，下一次发布照样 kick。
     * 所以把它移到离驱动当前位置最远的地方，驱动再发布 32768 项（队列大小的
     * 上限）以内都不会越过 */
    if (q->cfg.event_idx)
        vq_st16(avail_event(q),
                (uint16_t)(vq_ld16_acquire(&q->split.avail->idx) + 0x8000));
    else
        vq_st16(&q->split.used->flags, VQ_USED_F_NO_NOTIFY);
}

bool vq_kick_enable(struct vq *q)
{
    uint16_t avail_idx;

    if (!q->enabled || q->broken)
        return false;
    if (q->cfg.packed)
        return vqp_kick_enable(q);
    /* EVENT_IDX 时请求的是“驱动已发布的之后的下一个 buffer”的 kick，所以
     * avail_event 写驱动当前的 avail.idx，而不是 last_avail。两者只在设备
     * 留着已发布的 buffer 不取时不同（virtio-net 接收时剩下的 buffer 放不下
     * 一个大帧）：写 last_avail 的话它落在驱动下次发布前的旧 idx 后面，
     * 驱动按 vring_need_event 判断永远不会再 kick */
    if (q->cfg.event_idx)
        vq_st16(avail_event(q), vq_ld16_acquire(&q->split.avail->idx));
    else
        vq_st16(&q->split.used->flags, 0);

    /* 全屏障：先让驱动看到“请 kick”，再复查 avail.idx。顺序反过来时，
     * 驱动可能恰好在复查之后放入 buffer、却在看到请求之前决定不 kick */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    avail_idx = vq_ld16_acquire(&q->split.avail->idx);
    return avail_idx != q->split.last_avail;
}
