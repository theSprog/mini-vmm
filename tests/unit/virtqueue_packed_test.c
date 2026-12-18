/* tests/unit/virtqueue_packed_test.c — packed virtqueue 设备侧
 *
 * 链接真实的 src/virtio/virtqueue.c 和 virtqueue_packed.c，guest 内存是一块
 * 合成的镜像，用例自己扮演驱动：按 spec 2.8 的布局往 descriptor ring 上放
 * chain（第一项的 flags 最后写），按自己的 used wrap counter 读 used 描述符。
 * 判据取自 OASIS VirtIO 1.3 第 2.8 节：
 *   - 可用：AVAIL 等于驱动的 wrap counter、USED 与之相反；已用：两位都等于
 *     设备的 wrap counter；双方 wrap counter 从 1 开始，走过环尾翻转（2.8.1）
 *   - buffer ID 取 chain 最后一项的（2.8.6），used 描述符按完成顺序写在设备
 *     自己的 used 位置上，之后跳过 chain 的项数（2.8.6、2.8.12），一批里第一
 *     个最后标记（2.8.9），WRITE 表示写过数据（2.8.3）
 *   - indirect table 里只有 WRITE 有意义（2.8.7），INDIRECT 不能出现在 NEXT
 *     串起来的 chain 里（2.8.19）
 *   - event suppression 的 ENABLE / DISABLE / DESC（2.8.10、2.8.14）
 *   - Queue Size 不必是 2 的幂，各区的对齐（2.8.10.1）
 * 另有一组差分用例：同一串请求分别经 split 和 packed 交给设备，设备拿到的
 * 段必须完全一样，这是“设备代码不感知 ring 格式”的直接判据。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "virtio/virtqueue.h"
#include "harness.h"

/* ------------------------------------------------------------------ */
/* 桩：日志                                                            */
/* ------------------------------------------------------------------ */

int vmm_log_level = -1;
static char     g_last_log[512];
static unsigned g_logs;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    g_logs++;
}

/* ------------------------------------------------------------------ */
/* 合成的 guest 内存                                                   */
/* ------------------------------------------------------------------ */

#define MEM_SIZE   0x200000u
#define HOLE_START 0x180000u    /* map 拒绝的一段，扮演没有 RAM 的地址 */
#define HOLE_END   0x181000u
#define BIG_GPA    0x100000000ull   /* 只用来构造总长超过 32 位的 chain */
#define BIG_SIZE   0x200000000ull

#define DESC_GPA   0x1000u      /* packed：descriptor ring */
#define DRIVER_GPA 0x0f00u      /* packed：driver event suppression */
#define DEVICE_GPA 0x0f10u      /* packed：device event suppression */
#define SDESC_GPA  0x40000u     /* split：descriptor table */
#define SAVAIL_GPA 0x50000u
#define SUSED_GPA  0x60000u
#define TABLE_GPA  0x8000u      /* indirect table */
#define BIG_TABLE  0x80000u     /* 放得下 INDIRECT_MAX + 1 项的 indirect table */
#define BUF_GPA    0x10000u

#define F_NEXT     VQ_DESC_F_NEXT
#define F_WRITE    VQ_DESC_F_WRITE
#define F_INDIRECT VQ_DESC_F_INDIRECT
#define F_AVAIL    (1u << 7)
#define F_USED     (1u << 15)

static uint8_t g_mem[MEM_SIZE] __attribute__((aligned(4096)));

static int test_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (len == 0)
        return -1;
    if (gpa >= BIG_GPA && gpa < BIG_GPA + BIG_SIZE && len <= BIG_GPA + BIG_SIZE - gpa) {
        *hva = g_mem;
        return 0;
    }
    if (gpa >= MEM_SIZE || len > MEM_SIZE - gpa)
        return -1;
    if (gpa < HOLE_END && gpa + len > HOLE_START)
        return -1;
    *hva = g_mem + gpa;
    return 0;
}

static const struct vq_mem g_vq_mem = { .map = test_map };

static void put16(uint64_t gpa, uint16_t v) { memcpy(g_mem + gpa, &v, 2); }
static void put32(uint64_t gpa, uint32_t v) { memcpy(g_mem + gpa, &v, 4); }
static void put64(uint64_t gpa, uint64_t v) { memcpy(g_mem + gpa, &v, 8); }
static uint16_t get16(uint64_t gpa) { uint16_t v; memcpy(&v, g_mem + gpa, 2); return v; }
static uint32_t get32(uint64_t gpa) { uint32_t v; memcpy(&v, g_mem + gpa, 4); return v; }

/* ------------------------------------------------------------------ */
/* packed 驱动一侧                                                     */
/* ------------------------------------------------------------------ */

/* 一段 buffer：write 表示设备可写 */
struct piece {
    uint64_t addr;
    uint32_t len;
    bool     write;
};

struct drv {
    uint16_t num;
    uint16_t next;          /* 下一个要放的位置 */
    bool     wrap;          /* 驱动的 avail wrap counter */
    uint16_t used;          /* 下一个要读的 used 位置 */
    bool     used_wrap;
    uint16_t ndesc[VQ_MAX_SIZE];    /* 每个 buffer ID 占的项数 */
};

static struct drv g_d;

static void raw(uint16_t slot, uint64_t addr, uint32_t len, uint16_t id, uint16_t flags)
{
    uint64_t p = DESC_GPA + 16ull * slot;

    put64(p, addr);
    put32(p + 8, len);
    put16(p + 12, id);
    put16(p + 14, flags);
}

static uint16_t avail_bits(bool wrap)
{
    return wrap ? F_AVAIL : F_USED;
}

static void drv_advance(struct drv *d, uint16_t *pos, bool *wrap, uint16_t n)
{
    *pos = (uint16_t)(*pos + n);
    if (*pos >= d->num) {
        *pos = (uint16_t)(*pos - d->num);
        *wrap = !*wrap;
    }
}

/* 把 n 段放成一条 chain，buffer ID 写在每一项里（Linux 驱动的做法），head
 * 的 flags 最后写。返回 head 的位置 */
static uint16_t post(struct drv *d, const struct piece *p, unsigned n, uint16_t id)
{
    uint16_t head = d->next, head_flags = 0;
    unsigned i;

    for (i = 0; i < n; i++) {
        uint16_t f = avail_bits(d->wrap) | (p[i].write ? F_WRITE : 0) | (i + 1 < n ? F_NEXT : 0);

        raw(d->next, p[i].addr, p[i].len, id, i == 0 ? 0 : f);
        if (i == 0)
            head_flags = f;
        drv_advance(d, &d->next, &d->wrap, 1);
    }
    /* head 那一项的 flags 写 0 已经让它不可用（AVAIL == USED）；最后写真值 */
    put16(DESC_GPA + 16ull * head + 14, head_flags);
    d->ndesc[id] = (uint16_t)n;
    return head;
}

static uint16_t post1(struct drv *d, uint64_t addr, uint32_t len, bool write, uint16_t id)
{
    const struct piece p = { addr, len, write };

    return post(d, &p, 1, id);
}

/* 放一个 INDIRECT 描述符，表在 TABLE_GPA，n 项 */
static void post_indirect(struct drv *d, unsigned n, uint16_t extra_flags, uint16_t id)
{
    raw(d->next, TABLE_GPA, 16u * n, id, avail_bits(d->wrap) | F_INDIRECT | extra_flags);
    d->ndesc[id] = 1;
    drv_advance(d, &d->next, &d->wrap, 1);
}

static void table_entry(unsigned i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t id)
{
    uint64_t p = TABLE_GPA + 16ull * i;

    put64(p, addr);
    put32(p + 8, len);
    put16(p + 12, id);
    put16(p + 14, flags);
}

/* 驱动读下一个 used 描述符：已用时填 *id、*len、*flags 并前进 */
static bool get_used(struct drv *d, uint16_t *id, uint32_t *len, uint16_t *flags)
{
    uint64_t p = DESC_GPA + 16ull * d->used;
    uint16_t f = get16(p + 14);

    if (!!(f & F_AVAIL) != d->used_wrap || !!(f & F_USED) != d->used_wrap)
        return false;
    *id = get16(p + 12);
    *len = get32(p + 8);
    *flags = f;
    drv_advance(d, &d->used, &d->used_wrap, d->ndesc[*id]);
    return true;
}

static int start(struct vq *q, uint16_t num, bool event_idx, bool indirect)
{
    struct vq_config cfg = {
        .index = 3, .num = num, .packed = true,
        .desc_gpa = DESC_GPA, .avail_gpa = DRIVER_GPA, .used_gpa = DEVICE_GPA,
        .event_idx = event_idx, .indirect = indirect,
    };

    memset(g_mem, 0, sizeof(g_mem));
    memset(&g_d, 0, sizeof(g_d));
    g_d.num = num;
    g_d.wrap = g_d.used_wrap = true;
    g_logs = 0;
    g_last_log[0] = 0;
    return vq_enable(q, &cfg, &g_vq_mem);
}

/* 数组比交给 vq_pop 的 cap 大：cap 检查写错时多出来的段落在数组里，由断言
 * 判出来，而不是先被 ASan 当成越界写终止 */
#define SEG_CAP 8
static struct vq_seg g_seg[SEG_CAP + 8];

static struct vq_elem new_elem(void)
{
    struct vq_elem e = { .seg = g_seg, .cap = SEG_CAP };

    memset(g_seg, 0, sizeof(g_seg));
    return e;
}

/* 队列因违规进入 broken：只有一条诊断且包含 want，之后也不再取 chain */
static void expect_reject(struct vq *q, const char *want)
{
    struct vq_elem e = new_elem();
    unsigned logs = g_logs;

    CHECK_U64(vq_pop(q, &e), VQ_BROKEN, "pop on a bad chain");
    CHECK_U64(g_logs - logs, 1, "one diagnostic");
    CHECK(strstr(g_last_log, want) != NULL, "diagnostic \"%s\" lacks \"%s\"", g_last_log, want);
    CHECK(strstr(g_last_log, "virtqueue 3") != NULL,
          "diagnostic \"%s\" lacks the queue index", g_last_log);
    CHECK(vq_broken(q), "queue is broken");
    CHECK_U64(vq_pop(q, &e), VQ_BROKEN, "pop after broken");
    CHECK_U64(g_logs - logs, 1, "no second diagnostic");
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void test_enable_checks(void)
{
    struct vq q;
    struct vq_config cfg = {
        .index = 3, .num = 8, .packed = true,
        .desc_gpa = DESC_GPA, .avail_gpa = DRIVER_GPA, .used_gpa = DEVICE_GPA,
    };

    T_CASE("enable: size, alignment and placement");
    CHECK_U64(start(&q, 0, false, false), VMM_ERR_GUEST, "size 0");
    CHECK(strstr(g_last_log, "queue size") != NULL, "names the size: %s", g_last_log);
    CHECK(vq_broken(&q), "broken after a bad enable");
    CHECK_U64(start(&q, 5, false, false), 0, "size 5: packed needs no power of 2");
    CHECK_U64(start(&q, VQ_MAX_SIZE, false, false), 0, "size 32768");
    cfg.desc_gpa = DESC_GPA + 8;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), VMM_ERR_GUEST, "descriptor ring 8-byte aligned");
    cfg.desc_gpa = DESC_GPA;
    cfg.avail_gpa = DRIVER_GPA + 2;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), VMM_ERR_GUEST, "driver area 2-byte aligned");
    CHECK(strstr(g_last_log, "driver event suppression") != NULL, "names it: %s", g_last_log);
    cfg.avail_gpa = DRIVER_GPA;
    cfg.used_gpa = HOLE_START;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), VMM_ERR_GUEST, "device area in a hole");
    cfg.used_gpa = DEVICE_GPA;
    cfg.desc_gpa = MEM_SIZE - 16 * 4;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), VMM_ERR_GUEST, "ring runs past RAM");
}

static void test_round_trip(void)
{
    struct vq q;
    struct vq_elem e;
    const struct piece p[3] = {
        { BUF_GPA, 16, false }, { BUF_GPA + 0x100, 512, true }, { BUF_GPA + 0x400, 1, true },
    };
    uint16_t id, f;
    uint32_t len;

    T_CASE("empty ring, then one chain out and back");
    start(&q, 8, false, false);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "zeroed ring is empty");
    post(&g_d, p, 3, 5);
    /* buffer ID 只看最后一项：把前两项的 ID 改掉 */
    put16(DESC_GPA + 12, 0x1111);
    put16(DESC_GPA + 16 + 12, 0x2222);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    CHECK_U64(e.ref.id, 5, "buffer ID from the last descriptor");
    CHECK_U64(e.n_out, 1, "one out segment");
    CHECK_U64(e.n_in, 2, "two in segments");
    CHECK_U64(e.seg[1].gpa, BUF_GPA + 0x100, "segment order");
    CHECK(e.seg[0].hva == g_mem + BUF_GPA, "segment maps to guest memory");
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "nothing more");

    vq_push(&q, &e, 300);
    CHECK(!get_used(&g_d, &id, &len, &f), "push alone does not publish");
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f), "flush publishes");
    CHECK_U64(id, 5, "used ID");
    CHECK_U64(len, 300, "used length");
    CHECK_U64(f & F_WRITE, F_WRITE, "WRITE: the device wrote data");
    CHECK_U64(g_d.used, 3, "driver skips the whole chain");

    T_CASE("a used buffer the device did not write has no WRITE");
    post1(&g_d, BUF_GPA, 8, false, 2);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    vq_push(&q, &e, 0);
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f), "published");
    CHECK_U64(f & F_WRITE, 0, "no WRITE");
    CHECK_U64(len, 0, "length 0");
}

/* 环尾两侧：chain 跨过环尾，跨过之后的项按翻转后的 wrap counter 可用；used
 * 位置同样翻转，驱动按翻转后的 wrap counter 读到 */
static void test_wrap(void)
{
    struct vq q;
    struct vq_elem e;
    const struct piece p3[3] = {
        { BUF_GPA, 8, false }, { BUF_GPA + 8, 8, false }, { BUF_GPA + 16, 8, true },
    };
    uint16_t id, f;
    uint32_t len;
    unsigned round, got = 0;

    T_CASE("chain across the end of a non-power-of-2 ring");
    start(&q, 5, false, false);
    e = new_elem();
    post(&g_d, p3, 3, 0);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "first chain");
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f), "first used");
    post(&g_d, p3, 3, 1);           /* 位置 3、4、0 */
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "chain across the end");
    CHECK_U64(e.n_out + e.n_in, 3, "three segments");
    CHECK_U64(e.ref.ndesc, 3, "three descriptors");
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f), "used at position 3");
    CHECK_U64(id, 1, "its ID");
    CHECK_U64(g_d.used, 1, "driver's used position wrapped to 1");
    CHECK(!g_d.used_wrap, "and its used wrap counter flipped");
    post1(&g_d, BUF_GPA, 8, true, 2);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "chain in the second lap");
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f), "used in the second lap");
    CHECK_U64(f & (F_AVAIL | F_USED), 0, "both bits 0 in the second lap");

    T_CASE("many laps with chains of every length");
    start(&q, 7, false, false);
    for (round = 0; round < 200; round++) {
        struct piece p[7];
        unsigned n = 1 + round % 7, i;

        for (i = 0; i < n; i++)
            p[i] = (struct piece){ BUF_GPA + 64 * i, 64, i == n - 1 };
        post(&g_d, p, n, (uint16_t)(round % 7));
        e = new_elem();
        if (vq_pop(&q, &e) != VQ_GOT || e.ref.id != round % 7 || e.n_out + e.n_in != n)
            break;
        vq_push(&q, &e, round);
        vq_flush(&q);
        if (!get_used(&g_d, &id, &len, &f) || id != round % 7 || len != round)
            break;
        got++;
    }
    CHECK_U64(got, 200, "every round trip came back intact");
}

/* 完成顺序和取出顺序不同时，used 描述符按完成顺序依次写在 used 位置上；
 * 一批里第一个最后标记，所以 flush 之前驱动一个也看不到 */
static void test_order_and_batch(void)
{
    struct vq q;
    struct vq_elem a, b, c;
    struct vq_seg sa[2], sb[2], sc[2];
    const struct piece p2[2] = { { BUF_GPA, 8, false }, { BUF_GPA + 8, 8, true } };
    uint16_t id, f;
    uint32_t len;

    T_CASE("out-of-order completion fills used positions in completion order");
    start(&q, 8, false, false);
    a = (struct vq_elem){ .seg = sa, .cap = 2 };
    b = (struct vq_elem){ .seg = sb, .cap = 2 };
    c = (struct vq_elem){ .seg = sc, .cap = 2 };
    post(&g_d, p2, 2, 4);       /* 位置 0、1 */
    post1(&g_d, BUF_GPA, 8, true, 6);   /* 位置 2 */
    post1(&g_d, BUF_GPA, 8, true, 7);   /* 位置 3 */
    CHECK_U64(vq_pop(&q, &a), VQ_GOT, "a");
    CHECK_U64(vq_pop(&q, &b), VQ_GOT, "b");
    CHECK_U64(vq_pop(&q, &c), VQ_GOT, "c");
    vq_push(&q, &b, 1);
    vq_push(&q, &c, 2);
    vq_push(&q, &a, 3);
    CHECK_U64(get16(DESC_GPA + 14) & F_USED, 0, "first of the batch not yet marked");
    CHECK_U64(get16(DESC_GPA + 16 + 14) & F_USED, F_USED, "later ones already marked");
    CHECK(!get_used(&g_d, &id, &len, &f), "driver sees nothing before flush");
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f) && id == 6, "b first, at position 0");
    CHECK(get_used(&g_d, &id, &len, &f) && id == 7, "c at position 1");
    CHECK(get_used(&g_d, &id, &len, &f) && id == 4, "a at position 2");
    CHECK_U64(g_d.used, 4, "positions 0..3 consumed");
    CHECK(!get_used(&g_d, &id, &len, &f), "nothing more");
}

static void test_rewind(void)
{
    struct vq q;
    struct vq_elem a, b;
    struct vq_seg sa[4], sb[4];
    const struct piece p2[2] = { { BUF_GPA, 8, true }, { BUF_GPA + 8, 8, true } };

    T_CASE("rewind across the end of the ring");
    start(&q, 4, false, false);
    a = (struct vq_elem){ .seg = sa, .cap = 4 };
    b = (struct vq_elem){ .seg = sb, .cap = 4 };
    post1(&g_d, BUF_GPA, 8, true, 0);
    post1(&g_d, BUF_GPA, 8, true, 1);
    post1(&g_d, BUF_GPA, 8, true, 2);
    for (int i = 0; i < 3; i++) {
        CHECK_U64(vq_pop(&q, &a), VQ_GOT, "drain %d", i);
        vq_push(&q, &a, 8);
    }
    vq_flush(&q);
    post(&g_d, p2, 2, 3);       /* 位置 3、0（第二圈） */
    post1(&g_d, BUF_GPA + 16, 8, true, 0);   /* 位置 1 */
    CHECK_U64(vq_pop(&q, &a), VQ_GOT, "a, across the end");
    CHECK_U64(vq_pop(&q, &b), VQ_GOT, "b");
    CHECK_U64(vq_pop(&q, &b), VQ_EMPTY, "empty");
    vq_rewind(&q, &a.ref);
    memset(sb, 0, sizeof(sb));
    CHECK_U64(vq_pop(&q, &b), VQ_GOT, "a again");
    CHECK_U64(b.ref.id, 3, "same buffer");
    CHECK_U64(b.n_in, 2, "same segments");
    CHECK_U64(vq_pop(&q, &b), VQ_GOT, "then b again");
    CHECK_U64(b.ref.id, 0, "b's buffer");
    CHECK_U64(vq_pop(&q, &b), VQ_EMPTY, "then empty");
    /* b 的回执在第二圈（wrap counter 0）：回退要连 wrap counter 一起恢复 */
    vq_rewind(&q, &b.ref);
    CHECK_U64(vq_pop(&q, &b), VQ_GOT, "b again, from the second lap");
    CHECK_U64(b.ref.id, 0, "b's buffer again");
    CHECK_U64(g_logs, 0, "no diagnostics");
}

static void test_indirect(void)
{
    struct vq q;
    struct vq_elem e;
    uint16_t id, f;
    uint32_t len;

    T_CASE("indirect table: only WRITE counts, IDs in the table are ignored");
    start(&q, 4, false, true);
    table_entry(0, BUF_GPA, 16, F_NEXT, 99);
    table_entry(1, BUF_GPA + 0x100, 32, F_WRITE | F_INDIRECT, 98);
    table_entry(2, BUF_GPA + 0x200, 0, F_WRITE, 97);
    table_entry(3, BUF_GPA + 0x300, 64, F_WRITE | F_NEXT, 96);
    /* INDIRECT 描述符自己的 WRITE 也被忽略 */
    post_indirect(&g_d, 4, F_WRITE, 2);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    CHECK_U64(e.ref.id, 2, "ID from the ring descriptor");
    CHECK_U64(e.ref.ndesc, 1, "one descriptor in the ring");
    CHECK_U64(e.n_out, 1, "entry 0 is device-readable");
    CHECK_U64(e.n_in, 2, "entries 1 and 3 are writable, the empty one takes no segment");
    CHECK_U64(e.seg[2].gpa, BUF_GPA + 0x300, "every entry of the table belongs to the buffer");
    vq_push(&q, &e, 96);
    vq_flush(&q);
    CHECK(get_used(&g_d, &id, &len, &f) && id == 2 && len == 96, "returned");
    CHECK_U64(g_d.used, 1, "it took one position");
}

static void set_driver_event(uint16_t flags, uint16_t off, bool wrap)
{
    put16(DRIVER_GPA, (uint16_t)(off | (wrap ? 0x8000 : 0)));
    put16(DRIVER_GPA + 2, flags);
}

/* 每次放一个、取一个、还一个、判断一次 */
static bool cycle(struct vq *q)
{
    struct vq_elem e = new_elem();
    uint16_t id, f;
    uint32_t len;

    post1(&g_d, BUF_GPA, 8, true, 0);
    if (vq_pop(q, &e) != VQ_GOT)
        return false;
    vq_push(q, &e, 8);
    vq_flush(q);
    get_used(&g_d, &id, &len, &f);
    return vq_should_interrupt(q);
}

static void test_notify(void)
{
    struct vq q;
    unsigned i, hits = 0;

    T_CASE("driver event suppression: ENABLE, DISABLE, invalid DESC");
    start(&q, 4, false, false);
    CHECK(!vq_should_interrupt(&q), "nothing pushed, no interrupt");
    CHECK(cycle(&q), "ENABLE interrupts");
    set_driver_event(1, 0, true);
    CHECK(!cycle(&q), "DISABLE suppresses");
    set_driver_event(2, 0, true);
    CHECK(cycle(&q), "DESC without EVENT_IDX counts as ENABLE");
    set_driver_event(3, 0, true);
    CHECK(cycle(&q), "reserved value 3 counts as ENABLE");

    T_CASE("DESC with EVENT_IDX: only when that position is used, wrap included");
    start(&q, 4, true, false);
    /* 位置 2、第一圈：第三次 cycle 用掉它 */
    set_driver_event(2, 2, true);
    CHECK(!cycle(&q), "position 0 used");
    CHECK(!cycle(&q), "position 1 used");
    CHECK(cycle(&q), "position 2 used");
    CHECK(!cycle(&q), "position 3 used");
    /* 位置 1 第二圈：在 used 位置回到 0 之后的第二次 */
    set_driver_event(2, 1, false);
    CHECK(!cycle(&q), "second lap position 0");
    CHECK(cycle(&q), "second lap position 1");
    /* 同一个位置、上一圈的 wrap：已经过去了，不再通知 */
    set_driver_event(2, 3, true);
    for (i = 0; i < 2; i++)
        hits += cycle(&q);
    CHECK_U64(hits, 0, "an event in an earlier lap does not fire");
    set_driver_event(2, 9, true);
    CHECK(cycle(&q), "offset beyond the ring counts as ENABLE");

    T_CASE("a batch crossing the event position interrupts once");
    start(&q, 8, true, false);
    set_driver_event(2, 1, true);
    {
        struct vq_elem e[3];
        struct vq_seg s[3][1];

        for (i = 0; i < 3; i++) {
            e[i] = (struct vq_elem){ .seg = s[i], .cap = 1 };
            post1(&g_d, BUF_GPA, 8, true, (uint16_t)i);
            vq_pop(&q, &e[i]);
        }
        for (i = 0; i < 3; i++)
            vq_push(&q, &e[i], 8);
        vq_flush(&q);
        CHECK(vq_should_interrupt(&q), "positions 0..2 include 1");
        CHECK(!vq_should_interrupt(&q), "no push since, no interrupt");
    }

    /* off_wrap 的 wrap 位属于事件那一项所在的圈，不是设备现在的圈：批量
     * 跨过环尾之后，设备已经在第二圈，事件仍指第一圈的最后一项 */
    T_CASE("an event at the last slot of a lap fires when a batch crosses the end");
    start(&q, 4, true, false);
    set_driver_event(1, 0, true);
    for (i = 0; i < 3; i++)
        cycle(&q);
    set_driver_event(2, 3, true);
    {
        struct vq_elem e[2];
        struct vq_seg s[2][1];

        for (i = 0; i < 2; i++) {
            e[i] = (struct vq_elem){ .seg = s[i], .cap = 1 };
            post1(&g_d, BUF_GPA, 8, true, (uint16_t)i);
            CHECK_U64(vq_pop(&q, &e[i]), VQ_GOT, "pop %u", i);
        }
        for (i = 0; i < 2; i++)
            vq_push(&q, &e[i], 8);
        vq_flush(&q);
        CHECK(vq_should_interrupt(&q), "positions 3 (first lap) and 0 (second lap) include 3");
    }
}

/* 放一个单项 buffer，按 Linux virtqueue_kick_prepare_packed 判断要不要
 * kick：flags 是 DESC 时只在这次放入的范围越过 off_wrap 时 kick */
static bool post_and_kick(struct drv *d, uint16_t id)
{
    uint16_t old, flags, ow, ev;

    post1(d, BUF_GPA + 64u * id, 8, true, id);
    /* Linux 的写法：越过环尾之后 old 是负数回绕成的 16 位值，不是放之前的位置 */
    old = (uint16_t)(d->next - 1);
    flags = get16(DEVICE_GPA + 2);
    if (flags != 2)
        return flags != 1;
    ow = get16(DEVICE_GPA);
    ev = ow & 0x7fff;
    if (!!(ow & 0x8000) != d->wrap)
        ev = (uint16_t)(ev - d->num);
    return (uint16_t)(d->next - ev - 1) < (uint16_t)(d->next - old);
}

static void test_kick(void)
{
    struct vq q;
    struct vq_elem e;

    T_CASE("device event suppression: DISABLE while busy, ENABLE and recheck");
    start(&q, 4, false, false);
    vq_kick_disable(&q);
    CHECK_U64(get16(DEVICE_GPA + 2), 1, "DISABLE written");
    CHECK(!vq_kick_enable(&q), "nothing pending");
    CHECK_U64(get16(DEVICE_GPA + 2), 0, "ENABLE written");
    vq_kick_disable(&q);
    post1(&g_d, BUF_GPA, 8, true, 0);
    CHECK(vq_kick_enable(&q), "a buffer arrived while disabled");
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "and it is there");
    CHECK(!vq_kick_enable(&q), "taken");
    CHECK(post_and_kick(&g_d, 1) && post_and_kick(&g_d, 2), "ENABLE: every buffer kicks");
}

/* EVENT_IDX 时打开 kick 请求的是“下一个 buffer”的那一次 kick，对应 split 的
 * avail_event。写 ENABLE 也不丢通知，但设备线程醒来写 DISABLE 之前，驱动每放
 * 一个 buffer 都 kick 一次 */
static void test_kick_event_idx(void)
{
    struct vq q;
    struct vq_elem e;
    unsigned round, i;

    T_CASE("EVENT_IDX: enabling kicks asks for one kick, also across the ring end");
    start(&q, 4, true, false);
    for (round = 0; round < 3; round++) {
        CHECK(!vq_kick_enable(&q), "nothing pending");
        CHECK(post_and_kick(&g_d, (uint16_t)(2 * round)), "the first buffer kicks");
        CHECK(!post_and_kick(&g_d, (uint16_t)(2 * round + 1)), "the second does not");
        vq_kick_disable(&q);
        for (i = 0; i < 2; i++) {
            e = new_elem();
            CHECK_U64(vq_pop(&q, &e), VQ_GOT, "the device takes both");
        }
    }

    T_CASE("EVENT_IDX: buffers the device left in place do not swallow the next kick");
    start(&q, 4, true, false);
    post1(&g_d, BUF_GPA, 8, true, 0);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "taken");
    vq_rewind(&q, &e.ref);
    CHECK(vq_kick_enable(&q), "the returned buffer is pending");
    CHECK(post_and_kick(&g_d, 1), "a new buffer still kicks");
}

/* chain 的结构：可用性、长度、INDIRECT 的位置 */
static void test_reject_chains(void)
{
    struct vq q;
    unsigned i;

    T_CASE("reject: head available, the rest of the chain not");
    start(&q, 8, false, false);
    raw(1, BUF_GPA, 8, 0, 0);
    raw(0, BUF_GPA, 8, 0, F_AVAIL | F_NEXT);
    expect_reject(&q, "not available");

    T_CASE("reject: chain across the end keeps the old wrap counter");
    start(&q, 4, false, false);
    g_d.next = 3;
    raw(0, BUF_GPA, 8, 1, F_AVAIL);      /* 应该是第二圈的 USED 位 */
    raw(3, BUF_GPA, 8, 1, F_AVAIL | F_NEXT);
    {
        struct vq_ref r = { .cursor = 3 | 0x8000 };

        vq_rewind(&q, &r);      /* 设备从位置 3、第一圈开始 */
    }
    expect_reject(&q, "not available");

    T_CASE("reject: chain longer than the queue size");
    start(&q, 4, false, false);
    for (i = 1; i < 4; i++)
        raw((uint16_t)i, BUF_GPA, 8, 0, F_AVAIL | F_NEXT);
    raw(0, BUF_GPA, 8, 0, F_AVAIL | F_NEXT);
    expect_reject(&q, "longer than the queue size");

    T_CASE("accept: chain exactly the queue size");
    start(&q, 4, false, false);
    {
        struct piece p[4];
        struct vq_elem e = new_elem();

        for (i = 0; i < 4; i++)
            p[i] = (struct piece){ BUF_GPA, 8, false };
        post(&g_d, p, 4, 0);
        CHECK_U64(vq_pop(&q, &e), VQ_GOT, "four descriptors");
    }

    T_CASE("reject: INDIRECT after NEXT");
    start(&q, 4, false, true);
    raw(1, TABLE_GPA, 16, 0, F_AVAIL | F_INDIRECT);
    raw(0, BUF_GPA, 8, 0, F_AVAIL | F_NEXT);
    expect_reject(&q, "INDIRECT inside a chain");

    T_CASE("reject: INDIRECT with NEXT");
    start(&q, 4, false, true);
    raw(1, BUF_GPA, 8, 0, F_AVAIL);
    raw(0, TABLE_GPA, 16, 0, F_AVAIL | F_INDIRECT | F_NEXT);
    expect_reject(&q, "INDIRECT inside a chain");

    T_CASE("a used descriptor from the previous lap is not available");
    start(&q, 4, false, false);
    raw(0, BUF_GPA, 8, 0, F_AVAIL | F_USED);
    {
        struct vq_elem e = new_elem();

        CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "AVAIL == USED is not available");
        CHECK(!vq_broken(&q), "and not an error");
    }
}

/* buffer 的内容：indirect table、方向、地址、长度、段数 */
static void test_reject_buffers(void)
{
    struct vq q;
    unsigned i;

    T_CASE("reject: INDIRECT without negotiation");
    start(&q, 4, false, false);
    post_indirect(&g_d, 1, 0, 0);
    expect_reject(&q, "without VIRTIO_F_INDIRECT_DESC");

    T_CASE("reject: indirect table lengths");
    start(&q, 4, false, true);
    raw(0, TABLE_GPA, 0, 0, F_AVAIL | F_INDIRECT);
    expect_reject(&q, "positive multiple of 16");
    start(&q, 4, false, true);
    raw(0, TABLE_GPA, 24, 0, F_AVAIL | F_INDIRECT);
    expect_reject(&q, "positive multiple of 16");
    start(&q, 4, false, true);
    raw(0, BIG_TABLE, 16u * (VQ_MAX_SIZE + 1), 0, F_AVAIL | F_INDIRECT);
    expect_reject(&q, "too many entries");
    start(&q, 4, false, true);
    raw(0, HOLE_START, 16, 0, F_AVAIL | F_INDIRECT);
    expect_reject(&q, "indirect table is not guest RAM");

    T_CASE("reject: readable after writable, in the ring and in a table");
    start(&q, 4, false, true);
    raw(1, BUF_GPA, 8, 0, F_AVAIL);
    raw(0, BUF_GPA, 8, 0, F_AVAIL | F_WRITE | F_NEXT);
    expect_reject(&q, "device-readable descriptor after a device-writable one");
    start(&q, 4, false, true);
    table_entry(0, BUF_GPA, 8, F_WRITE, 0);
    table_entry(1, BUF_GPA, 8, 0, 0);
    post_indirect(&g_d, 2, 0, 0);
    expect_reject(&q, "indirect entry 1");

    T_CASE("reject: buffers outside RAM, too long, too many segments");
    start(&q, 4, false, false);
    post1(&g_d, HOLE_START, 8, false, 0);
    expect_reject(&q, "not guest RAM");
    start(&q, 4, false, false);
    {
        const struct piece p[2] = { { BIG_GPA, 0x80000000u, false },
                                    { BIG_GPA, 0x80000000u, false } };

        post(&g_d, p, 2, 0);
    }
    expect_reject(&q, "4 GiB");
    start(&q, 16, false, false);
    {
        struct piece p[SEG_CAP + 1];

        for (i = 0; i <= SEG_CAP; i++)
            p[i] = (struct piece){ BUF_GPA, 8, false };
        post(&g_d, p, SEG_CAP + 1, 0);
    }
    expect_reject(&q, "more segments");
}

/* ------------------------------------------------------------------ */
/* 差分：同一串请求经 split 和 packed，设备拿到的段一样                 */
/* ------------------------------------------------------------------ */

/* 最小的 split 驱动：descriptor table 里第 i 个 chain 从 i * 8 开始 */
static void split_post(uint16_t num, uint16_t *avail, const struct piece *p, unsigned n,
                       uint16_t head)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        uint64_t d = SDESC_GPA + 16ull * (head + i);

        put64(d, p[i].addr);
        put32(d + 8, p[i].len);
        put16(d + 12, (uint16_t)((p[i].write ? F_WRITE : 0) | (i + 1 < n ? F_NEXT : 0)));
        put16(d + 14, (uint16_t)(head + i + 1));
    }
    put16(SAVAIL_GPA + 4 + 2u * (*avail % num), head);
    (*avail)++;
    put16(SAVAIL_GPA + 2, *avail);
}

static bool same_elem(const struct vq_elem *a, const struct vq_elem *b)
{
    unsigned i;

    if (a->n_out != b->n_out || a->n_in != b->n_in)
        return false;
    for (i = 0; i < (unsigned)a->n_out + a->n_in; i++)
        if (a->seg[i].gpa != b->seg[i].gpa || a->seg[i].len != b->seg[i].len ||
            a->seg[i].hva != b->seg[i].hva)
            return false;
    return true;
}

static void test_differential(void)
{
    struct vq sq, pq;
    struct vq_config scfg = {
        .index = 3, .num = 64, .desc_gpa = SDESC_GPA, .avail_gpa = SAVAIL_GPA,
        .used_gpa = SUSED_GPA,
    };
    struct vq_seg ss[SEG_CAP], ps[SEG_CAP];
    uint16_t avail = 0;
    unsigned round, same = 0;
    uint32_t seed = 12345;

    T_CASE("the same requests through split and packed give the device the same segments");
    start(&pq, 6, false, false);
    vq_enable(&sq, &scfg, &g_vq_mem);
    for (round = 0; round < 300; round++) {
        struct piece p[6];
        struct vq_elem se = { .seg = ss, .cap = SEG_CAP }, pe = { .seg = ps, .cap = SEG_CAP };
        unsigned n, nw, i;
        uint16_t id, f;
        uint32_t len;

        seed = seed * 1103515245u + 12345u;
        n = 1 + (seed >> 16) % 6;
        nw = (seed >> 24) % (n + 1);
        for (i = 0; i < n; i++)
            p[i] = (struct piece){ BUF_GPA + 0x40 * ((seed >> i) & 31), 1 + ((seed >> (2 * i)) & 63),
                                   i >= n - nw };
        split_post(64, &avail, p, n, (uint16_t)((round % 8) * 8));
        post(&g_d, p, n, (uint16_t)(round % 6));
        if (vq_pop(&sq, &se) != VQ_GOT || vq_pop(&pq, &pe) != VQ_GOT || !same_elem(&se, &pe))
            break;
        vq_push(&sq, &se, 1);
        vq_push(&pq, &pe, 1);
        vq_flush(&sq);
        vq_flush(&pq);
        get_used(&g_d, &id, &len, &f);
        same++;
    }
    CHECK_U64(same, 300, "every request matched");
    CHECK_U64(g_logs, 0, "no diagnostics");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    test_enable_checks();
    test_round_trip();
    test_wrap();
    test_order_and_batch();
    test_rewind();
    test_indirect();
    test_notify();
    test_kick();
    test_kick_event_idx();
    test_reject_chains();
    test_reject_buffers();
    test_differential();
    return T_SUMMARY();
}
