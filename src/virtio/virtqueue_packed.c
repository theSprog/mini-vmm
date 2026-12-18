/* src/virtio/virtqueue_packed.c — packed virtqueue 的设备侧，接口和约定见
 * include/virtio/virtqueue.h，和 split 共用的部分见 virtio/virtqueue_impl.h
 *
 * 环上只有一种结构：描述符。驱动把描述符的 AVAIL 位置成自己的 wrap
 * counter、USED 位置成相反值，表示它可用；设备把 AVAIL 和 USED 都置成自己
 * 的 wrap counter，表示用完。双方的 wrap counter 都从 1 开始，各自走过环尾
 * 时翻转，所以同一个槽位上“可用”和“已用”的含义每圈交替，靠比较 wrap
 * counter 区分新旧。
 *
 * 同步只靠 flags：驱动先写好 addr、len、id，再 release 写 flags；这里先
 * acquire 读 flags，确认可用之后才读其余字段，每个字段只读一次。设备写 used
 * 描述符时反过来，先写 id、len，再 release 写 flags（见 vqp_flush）。
 *
 * 参考：OASIS VirtIO 1.3 第 2.8 节 Packed Virtqueues。
 */
#include <inttypes.h>
#include <string.h>

#include "vmm.h"
#include "virtio/virtqueue_impl.h"

/* 布局来自 spec 2.8.13、2.8.14 */
struct vq_packed_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t id;
    uint16_t flags;
};

struct vq_event {
    uint16_t off_wrap;  /* bit 0-14 描述符位置，bit 15 那一圈的 wrap counter */
    uint16_t flags;     /* bit 0-1 是下面的 EV_* */
};

_Static_assert(sizeof(struct vq_packed_desc) == 16, "packed descriptor layout");
_Static_assert(sizeof(struct vq_event) == 4, "event suppression layout");

#define PD_F_AVAIL  (1u << 7)
#define PD_F_USED   (1u << 15)

#define EV_ENABLE   0
#define EV_DISABLE  1
#define EV_DESC     2   /* 只在协商了 EVENT_IDX 时有效 */
#define EV_MASK     3
#define EV_WRAP     (1u << 15)

/* spec 不限制 indirect table 的长度。这里给一个上限，免得驱动用一张声明为
 * 几 GiB、全是长度 0 的表把本线程（连同它持有的锁）长时间占住；任何设备
 * 能接受的段数都远低于它 */
#define INDIRECT_MAX VQ_MAX_SIZE

/* cursor（struct vq_ref）的编码：bit 0-14 位置，bit 15 wrap counter */
#define CURSOR_WRAP (1u << 15)

static bool desc_avail(uint16_t flags, bool wrap)
{
    return !!(flags & PD_F_AVAIL) == wrap && !!(flags & PD_F_USED) != wrap;
}

static void advance(const struct vq *q, uint16_t *pos, bool *wrap, uint16_t n)
{
    uint32_t p = (uint32_t)*pos + n;

    if (p >= q->cfg.num) {
        p -= q->cfg.num;
        *wrap = !*wrap;
    }
    *pos = (uint16_t)p;
}

/* 把 (位置, wrap counter) 排成一条每 2 * num 循环一次的直线：wrap counter
 * 为 1 的一圈在前半，为 0 的一圈在后半。比较两个位置的先后只需要模 2 * num
 * 的减法 */
static uint32_t lin(const struct vq *q, uint16_t pos, bool wrap)
{
    return wrap ? pos : (uint32_t)pos + q->cfg.num;
}

/* [from, to) 在模 2 * num 的直线上是否包含 x */
static bool lin_between(const struct vq *q, uint32_t x, uint32_t from, uint32_t to)
{
    uint32_t m = 2u * q->cfg.num;

    return (x + m - from) % m < (to + m - from) % m;
}

int vqp_enable(struct vq *q)
{
    uint64_t n = q->cfg.num;
    void *desc, *driver, *device;

    if (n == 0 || n > VQ_MAX_SIZE) {
        vmm_guest_warn("virtqueue %u: queue size %u is not in 1..%u",
                       q->cfg.index, q->cfg.num, VQ_MAX_SIZE);
        return VMM_ERR_GUEST;
    }
    /* 大小和对齐来自 spec 2.8.10.1 */
    if (vq_map_ring(q, "descriptor", q->cfg.desc_gpa, 16 * n, 16, &desc) ||
        vq_map_ring(q, "driver event suppression", q->cfg.avail_gpa, 4, 4, &driver) ||
        vq_map_ring(q, "device event suppression", q->cfg.used_gpa, 4, 4, &device))
        return VMM_ERR_GUEST;
    q->packed.desc       = desc;
    q->packed.driver     = driver;
    q->packed.device     = device;
    q->packed.avail_wrap = true;
    q->packed.used_wrap  = true;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 取 chain                                                            */
/* ------------------------------------------------------------------ */

/* chain 不合法：打一条诊断，队列进入 broken，值是 VQ_BROKEN。start 是 chain
 * 头的 cursor，slot 是出问题的描述符所在位置（indirect table 里的项另说明）。
 * 是宏而不是函数，这样每种错误各自计数 */
#define bad_chain(q, start, where, slot, d, why)                                  \
    ({                                                                            \
        vmm_guest_warn("virtqueue %u: %s: chain at %u (wrap %u), %s %u addr 0x%" \
                       PRIx64 " len %" PRIu32 " id %u flags 0x%x",                \
                       (q)->cfg.index, why, (start) & ~CURSOR_WRAP,               \
                       !!((start) & CURSOR_WRAP), where, slot, (d)->addr,         \
                       (d)->len, (d)->id, (d)->flags);                            \
        (q)->broken = true;                                                       \
        VQ_BROKEN;                                                                \
    })

/* 读位置 pos 上 flags 已知可用的描述符的其余字段。flags 由调用方 acquire
 * 读过，这里的读排在它后面；拷进局部后加编译器屏障，每个字段只取一次 */
static void load_ring_desc(const struct vq *q, uint16_t pos, uint16_t flags,
                           struct vq_packed_desc *d)
{
    const struct vq_packed_desc *src = &q->packed.desc[pos];

    d->addr  = le64toh(__atomic_load_n(&src->addr, __ATOMIC_RELAXED));
    d->len   = le32toh(__atomic_load_n(&src->len, __ATOMIC_RELAXED));
    d->id    = vq_ld16(&src->id);
    d->flags = flags;
    vq_barrier();
}

/* indirect table 的地址 spec 没有要求对齐，按字节整条拷贝，理由同 split 的
 * load_desc */
static void load_table_desc(struct vq_packed_desc *d, const unsigned char *src)
{
    memcpy(d, src, sizeof(*d));
    vq_barrier();
    d->addr  = le64toh(d->addr);
    d->len   = le32toh(d->len);
    d->id    = le16toh(d->id);
    d->flags = le16toh(d->flags);
}

/* 环上的描述符 d 带 INDIRECT：把它指向的表逐项追加成 e 的段。spec 2.8.7：
 * 表里只有 WRITE 有意义，NEXT、INDIRECT、buffer ID 都由设备忽略，表项按顺序
 * 全部属于这个 buffer；INDIRECT 描述符自己的 WRITE 也被忽略 */
static enum vq_pop_result read_indirect(struct vq *q, struct vq_elem *e, uint16_t start,
                                        uint16_t slot, const struct vq_packed_desc *d,
                                        uint64_t *total)
{
    const unsigned char *table;
    struct vq_packed_desc t;
    void *hva;
    unsigned n, i;

    if (!q->cfg.indirect)
        return bad_chain(q, start, "desc", slot, d, "INDIRECT without VIRTIO_F_INDIRECT_DESC");
    if (d->len == 0 || d->len % sizeof(struct vq_packed_desc))
        return bad_chain(q, start, "desc", slot, d,
                         "indirect table length is not a positive multiple of 16");
    n = d->len / sizeof(struct vq_packed_desc);
    if (n > INDIRECT_MAX)
        return bad_chain(q, start, "desc", slot, d, "indirect table has too many entries");
    if (q->mem.map(q->mem.opaque, d->addr, d->len, &hva))
        return bad_chain(q, start, "desc", slot, d, "indirect table is not guest RAM");

    table = hva;
    for (i = 0; i < n; i++) {
        struct vq_buf b;
        const char *why;

        load_table_desc(&t, table + i * sizeof(t));
        b = (struct vq_buf){ .addr = t.addr, .len = t.len, .write = t.flags & VQ_DESC_F_WRITE };
        why = vq_add_buf(q, e, total, &b);
        if (why)
            return bad_chain(q, start, "indirect entry", i, &t, why);
    }
    return VQ_GOT;
}

/* 从 next_avail 开始取一个 buffer。spec 2.8.6、2.8.17：chain 里除最后一项外
 * 都带 NEXT，驱动先写好其余各项、最后才让第一项可用，所以看到第一项可用时
 * 整条 chain 都必须已经可用；buffer ID 在最后一项里；chain 可以跨过环尾，
 * 跨过之后的项按翻转后的 wrap counter 判断 */
enum vq_pop_result vqp_pop(struct vq *q, struct vq_elem *e)
{
    uint16_t pos = q->packed.next_avail, start, flags, ndesc = 0;
    bool wrap = q->packed.avail_wrap;
    struct vq_packed_desc d;
    uint64_t total = 0;

    start = (uint16_t)(pos | (wrap ? CURSOR_WRAP : 0));
    flags = vq_ld16_acquire(&q->packed.desc[pos].flags);
    if (!desc_avail(flags, wrap))
        return VQ_EMPTY;

    e->n_out = e->n_in = 0;
    for (;;) {
        uint16_t slot = pos;

        load_ring_desc(q, pos, flags, &d);
        ndesc++;
        if (flags & VQ_DESC_F_INDIRECT) {
            enum vq_pop_result r;

            /* spec 2.8.19：带 INDIRECT 的描述符不能出现在 NEXT 串起来的 chain 里 */
            if (ndesc > 1 || (flags & VQ_DESC_F_NEXT))
                return bad_chain(q, start, "desc", slot, &d, "INDIRECT inside a chain");
            r = read_indirect(q, e, start, slot, &d, &total);
            if (r != VQ_GOT)
                return r;
        } else {
            const struct vq_buf b = {
                .addr = d.addr, .len = d.len, .write = flags & VQ_DESC_F_WRITE,
            };
            const char *why = vq_add_buf(q, e, &total, &b);

            if (why)
                return bad_chain(q, start, "desc", slot, &d, why);
        }
        advance(q, &pos, &wrap, 1);
        if (!(flags & VQ_DESC_F_NEXT))
            break;
        /* spec 2.8.17：chain 不长于 Queue Size。再走就回到了 chain 自己的头 */
        if (ndesc == q->cfg.num)
            return bad_chain(q, start, "desc", slot, &d, "chain is longer than the queue size");
        flags = vq_ld16_acquire(&q->packed.desc[pos].flags);
        if (!desc_avail(flags, wrap)) {
            load_ring_desc(q, pos, flags, &d);
            return bad_chain(q, start, "desc", pos, &d,
                             "chain continues into a descriptor that is not available");
        }
    }

    e->ref = (struct vq_ref){ .id = d.id, .ndesc = ndesc, .cursor = start };
    q->packed.next_avail = pos;
    q->packed.avail_wrap = wrap;
    return VQ_GOT;
}

void vqp_rewind(struct vq *q, const struct vq_ref *first)
{
    q->packed.next_avail = (uint16_t)(first->cursor & ~CURSOR_WRAP);
    q->packed.avail_wrap = first->cursor & CURSOR_WRAP;
}

/* ------------------------------------------------------------------ */
/* 归还与通知                                                          */
/* ------------------------------------------------------------------ */

/* used 描述符按完成的顺序写在设备自己的 used 位置上，之后跳过这个 buffer
 * 在环上占的项数（spec 2.8.6、2.8.12），和 buffer 当初在哪个位置被取出无关。
 * 写进去的槽位一定是设备已经读过的：used 一侧走过的项数不超过已经取出的。
 *
 * 一批 push 里第一个 used 描述符的 flags 留到 vq_flush 才写：驱动按顺序检查
 * 下一个位置，第一个不变它就看不到后面任何一个，所以后面的 flags 可以随写
 * 随放，整批只要 vq_flush 一次 release（spec 2.8.9 对一批里第一个描述符的
 * 要求也是最后才标记）。 */
void vqp_push(struct vq *q, const struct vq_elem *e, uint32_t written)
{
    uint16_t slot = q->packed.next_used;
    struct vq_packed_desc *d = &q->packed.desc[slot];
    uint16_t flags = q->packed.used_wrap ? (PD_F_AVAIL | PD_F_USED) : 0;

    /* spec 2.8.3：WRITE 表示设备往这个 buffer 写过数据 */
    if (written)
        flags |= VQ_DESC_F_WRITE;
    vq_st16(&d->id, e->ref.id);
    vq_st32(&d->len, written);
    if (q->packed.batch_open) {
        vq_st16(&d->flags, flags);
    } else {
        q->packed.batch_slot  = slot;
        q->packed.batch_flags = flags;
        q->packed.batch_open  = true;
    }
    advance(q, &q->packed.next_used, &q->packed.used_wrap, e->ref.ndesc);
    q->pushed = true;
}

void vqp_flush(struct vq *q)
{
    if (!q->packed.batch_open)
        return;
    /* release：这一批所有 used 描述符的 id、len、flags 先于它对驱动可见 */
    __atomic_store_n(&q->packed.desc[q->packed.batch_slot].flags,
                     htole16(q->packed.batch_flags), __ATOMIC_RELEASE);
    q->packed.batch_open = false;
}

/* spec 2.8.10：driver event suppression 的 flags 是 ENABLE 时每次都通知，
 * DISABLE 时不通知，DESC 时只在 off_wrap 指的那个位置被用掉时通知，也就是
 * 它落在这次新写的 used 范围 [上次判断时的位置, 现在的位置) 里。DESC 没有
 * EVENT_IDX 时无效，保留值 3 也无效，两者都按 ENABLE 处理：多通知一次驱动
 * 只是多查一次环，少通知会让它一直等 */
bool vqp_should_interrupt(struct vq *q)
{
    uint32_t old = q->packed.signalled, now;
    uint16_t flags, ow;

    /* 全屏障：used 描述符的写先于对 driver event suppression 的读，理由同
     * split 的 used.idx 与 used_event */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    now = lin(q, q->packed.next_used, q->packed.used_wrap);
    q->packed.signalled = (uint16_t)now;
    q->pushed = false;

    /* acquire：驱动先写 off_wrap 再写 flags */
    flags = vq_ld16_acquire(&q->packed.driver->flags) & EV_MASK;
    if (flags == EV_DISABLE)
        return false;
    if (flags != EV_DESC || !q->cfg.event_idx)
        return true;
    ow = vq_ld16(&q->packed.driver->off_wrap);
    if ((ow & ~EV_WRAP) >= q->cfg.num)
        return true;
    return lin_between(q, lin(q, ow & ~EV_WRAP, ow & EV_WRAP), old, now);
}

void vqp_kick_disable(struct vq *q)
{
    vq_st16(&q->packed.device->flags, EV_DISABLE);
}

/* 协商了 EVENT_IDX 时用 DESC 指向 next_avail，请驱动只为下一个 buffer kick
 * 一次，对应 split 的 avail_event。用 ENABLE 也不丢通知，但从这里到设备线程
 * 醒来写 DISABLE 之间，驱动每放一个 buffer 都会 kick 一次。
 *
 * DESC 只在 next_avail 还没有可用描述符时成立：设备把取出的 buffer 退回
 * （vq_rewind）后 next_avail 落在驱动已经走过的位置，驱动下一次放入的范围不
 * 会越过它，再也不 kick。所以复查发现它可用时改写 ENABLE；这时本来就有活要
 * 干，调用方会再关掉 kick 去取 */
bool vqp_kick_enable(struct vq *q)
{
    struct vq_event *ev = q->packed.device;
    uint16_t flags;
    bool pending;

    if (q->cfg.event_idx) {
        vq_st16(&ev->off_wrap,
                (uint16_t)(q->packed.next_avail | (q->packed.avail_wrap ? EV_WRAP : 0)));
        /* release：驱动按 flags 解释 off_wrap，off_wrap 要先可见 */
        __atomic_store_n(&ev->flags, htole16(EV_DESC), __ATOMIC_RELEASE);
    } else {
        vq_st16(&ev->flags, EV_ENABLE);
    }
    /* 全屏障：先让驱动看到“请 kick”，再复查下一个位置，理由同 split */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    flags = vq_ld16_acquire(&q->packed.desc[q->packed.next_avail].flags);
    pending = desc_avail(flags, q->packed.avail_wrap);
    if (pending && q->cfg.event_idx)
        vq_st16(&ev->flags, EV_ENABLE);
    return pending;
}
