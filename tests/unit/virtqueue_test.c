/* tests/unit/virtqueue_test.c — split virtqueue 设备侧
 *
 * 链接真实的 src/virtio/virtqueue.c，guest 内存是一块合成的镜像，用例自己
 * 扮演驱动：按 spec 的布局写 descriptor table 和 avail ring，读 used ring。
 * 判据全部来自 spec 的 Split Virtqueues 一章：chain 的展开结果、used 条目
 * 的内容和发布时机、idx 按 16 位回绕、EVENT_IDX 和 flags 两套通知抑制
 * 规则，以及每一类违规都让队列 broken、只留一条诊断、之后不再取 chain。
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
/* 4 GiB 以上的一大段假 RAM，只用来构造总长超过 32 位的 chain：map 返回的
 * HVA 指回 g_mem 开头，virtqueue 不解引用 buffer，所以不会越界 */
#define BIG_GPA    0x100000000ull
#define BIG_SIZE   0x200000000ull

#define DESC_GPA   0x1000u
#define AVAIL_GPA  0x2000u
#define USED_GPA   0x3000u
#define TABLE_GPA  0x8000u      /* indirect table */
#define BUF_GPA    0x10000u

static uint8_t  g_mem[MEM_SIZE] __attribute__((aligned(4096)));
static unsigned g_zero_len_maps;

static int test_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (len == 0) {
        g_zero_len_maps++;
        return -1;
    }
    if (gpa >= BIG_GPA && gpa < BIG_GPA + BIG_SIZE &&
        len <= BIG_GPA + BIG_SIZE - gpa) {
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

/* ------------------------------------------------------------------ */
/* 驱动一侧                                                            */
/* ------------------------------------------------------------------ */

struct drv {
    uint16_t num;
    uint16_t avail_idx;
};

static void put16(uint64_t gpa, uint16_t v) { memcpy(g_mem + gpa, &v, 2); }
static void put32(uint64_t gpa, uint32_t v) { memcpy(g_mem + gpa, &v, 4); }
static void put64(uint64_t gpa, uint64_t v) { memcpy(g_mem + gpa, &v, 8); }
static uint16_t get16(uint64_t gpa) { uint16_t v; memcpy(&v, g_mem + gpa, 2); return v; }
static uint32_t get32(uint64_t gpa) { uint32_t v; memcpy(&v, g_mem + gpa, 4); return v; }

static void desc_at(uint64_t table, unsigned i, uint64_t addr, uint32_t len,
                    uint16_t flags, uint16_t next)
{
    uint64_t p = table + 16ull * i;

    put64(p, addr);
    put32(p + 8, len);
    put16(p + 12, flags);
    put16(p + 14, next);
}

static void desc(unsigned i, uint64_t addr, uint32_t len, uint16_t flags,
                 uint16_t next)
{
    desc_at(DESC_GPA, i, addr, len, flags, next);
}

static void avail_add(struct drv *d, uint16_t head)
{
    put16(AVAIL_GPA + 4 + 2u * (d->avail_idx % d->num), head);
    d->avail_idx++;
    put16(AVAIL_GPA + 2, d->avail_idx);
}

static uint16_t used_idx(void)               { return get16(USED_GPA + 2); }
static uint16_t used_flags(void)             { return get16(USED_GPA); }
static uint32_t used_id(struct drv *d, uint16_t i)  { return get32(USED_GPA + 4 + 8u * (i % d->num)); }
static uint32_t used_len(struct drv *d, uint16_t i) { return get32(USED_GPA + 8 + 8u * (i % d->num)); }
static void set_used_event(struct drv *d, uint16_t v) { put16(AVAIL_GPA + 4 + 2u * d->num, v); }
static uint16_t avail_event(struct drv *d)   { return get16(USED_GPA + 4 + 8u * d->num); }

/* 驱动决定要不要 kick（spec 2.7.10，Linux 的 vring_need_event）：avail idx
 * 从 old 前进到 new 时，越过了 avail_event 才 kick */
static bool need_event(uint16_t event, uint16_t new_idx, uint16_t old)
{
    return (uint16_t)(new_idx - event - 1) < (uint16_t)(new_idx - old);
}

static int start(struct vq *q, struct drv *d, uint16_t num, bool event_idx,
                 bool indirect)
{
    struct vq_config cfg = {
        .index = 3, .num = num,
        .desc_gpa = DESC_GPA, .avail_gpa = AVAIL_GPA, .used_gpa = USED_GPA,
        .event_idx = event_idx, .indirect = indirect,
    };

    memset(g_mem, 0, sizeof(g_mem));
    d->num = num;
    d->avail_idx = 0;
    g_logs = 0;
    g_last_log[0] = 0;
    return vq_enable(q, &cfg, &g_vq_mem);
}

/* 数组比交给 vq_pop 的 cap 大：cap 检查写错时多出来的段落在数组里，
 * 由断言判出来，而不是先被 ASan 当成越界写终止 */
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
    CHECK(strstr(g_last_log, want) != NULL,
          "diagnostic \"%s\" lacks \"%s\"", g_last_log, want);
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
    struct drv d;
    struct vq_config cfg;

    T_CASE("enable rejects bad queue size, alignment and placement");
    CHECK_U64(start(&q, &d, 0, false, false), (uint64_t)VMM_ERR_GUEST, "num 0");
    CHECK(vq_broken(&q), "broken after bad num");
    CHECK_U64(start(&q, &d, 6, false, false), (uint64_t)VMM_ERR_GUEST, "num 6");
    CHECK(strstr(g_last_log, "queue size 6") != NULL, "log: %s", g_last_log);
    CHECK_U64(start(&q, &d, 32768, false, false), 0, "num 32768 is legal");
    vq_reset(&q);
    CHECK(!vq_broken(&q), "reset clears broken");

    cfg = (struct vq_config){ .index = 3, .num = 8, .desc_gpa = DESC_GPA,
                              .avail_gpa = AVAIL_GPA, .used_gpa = USED_GPA };
    cfg.desc_gpa = DESC_GPA + 8;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "desc align");
    cfg.desc_gpa = DESC_GPA;
    cfg.avail_gpa = AVAIL_GPA + 1;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "avail align");
    cfg.avail_gpa = AVAIL_GPA;
    cfg.used_gpa = USED_GPA + 2;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "used align");
    /* used ring 末尾的 avail_event 落进 hole：6 + 8 * 8 = 70 字节 */
    cfg.used_gpa = HOLE_START - 68;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "used tail in hole");
    CHECK(strstr(g_last_log, "used ring") != NULL, "log: %s", g_last_log);
    cfg.used_gpa = HOLE_START - 72;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), 0, "used ring just below the hole");
    cfg.used_gpa = USED_GPA;
    /* avail 末尾的 used_event 落进 hole：6 + 2 * 8 = 22 字节 */
    cfg.avail_gpa = HOLE_START - 20;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "avail tail in hole");
    cfg.avail_gpa = AVAIL_GPA;
    cfg.desc_gpa = MEM_SIZE - 16 * 8 + 16;
    CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), (uint64_t)VMM_ERR_GUEST, "desc past RAM");
}

static void test_empty_and_round_trip(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("single buffer round trip");
    CHECK_U64(start(&q, &d, 8, false, false), 0, "enable");
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "nothing posted");

    desc(5, BUF_GPA, 64, VQ_DESC_F_WRITE, 0);
    avail_add(&d, 5);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    CHECK_U64(e.ref.id, 5, "head");
    CHECK_U64(e.n_out, 0, "n_out");
    CHECK_U64(e.n_in, 1, "n_in");
    CHECK_PTR(e.seg[0].hva, g_mem + BUF_GPA, "hva");
    CHECK_U64(e.seg[0].gpa, BUF_GPA, "gpa");
    CHECK_U64(e.seg[0].len, 64, "len");
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "one entry only");

    vq_push(&q, &e, 40);
    CHECK_U64(used_idx(), 0, "push alone does not publish");
    vq_flush(&q);
    CHECK_U64(used_idx(), 1, "flush publishes");
    CHECK_U64(used_id(&d, 0), 5, "used id");
    CHECK_U64(used_len(&d, 0), 40, "used len");
    CHECK_U64(g_logs, 0, "no diagnostics");
}

static void test_chain(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("chain splits into out then in segments");
    CHECK_U64(start(&q, &d, 8, false, false), 0, "enable");
    desc(2, BUF_GPA,          16, VQ_DESC_F_NEXT, 7);
    desc(7, BUF_GPA + 0x100,  32, VQ_DESC_F_NEXT, 0);
    desc(0, BUF_GPA + 0x200,   0, VQ_DESC_F_NEXT | VQ_DESC_F_WRITE, 4);
    desc(4, BUF_GPA + 0x300, 512, VQ_DESC_F_NEXT | VQ_DESC_F_WRITE, 1);
    desc(1, BUF_GPA + 0x500,   1, VQ_DESC_F_WRITE, 0);
    avail_add(&d, 2);
    e = new_elem();
    g_zero_len_maps = 0;
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    CHECK_U64(e.ref.id, 2, "head");
    CHECK_U64(e.n_out, 2, "n_out");
    CHECK_U64(e.n_in, 2, "n_in: the zero-length descriptor takes no segment");
    CHECK_U64(g_zero_len_maps, 0, "zero-length descriptor is never mapped");
    CHECK_U64(e.seg[0].gpa, BUF_GPA, "seg0");
    CHECK_U64(e.seg[1].gpa, BUF_GPA + 0x100, "seg1");
    CHECK_U64(e.seg[2].gpa, BUF_GPA + 0x300, "seg2");
    CHECK_U64(e.seg[2].len, 512, "seg2 len");
    CHECK_U64(e.seg[3].gpa, BUF_GPA + 0x500, "seg3");
    CHECK_PTR(e.seg[3].hva, g_mem + BUF_GPA + 0x500, "seg3 hva");

    T_CASE("chain of the full queue size is accepted");
    CHECK_U64(start(&q, &d, 4, false, false), 0, "enable");
    desc(3, BUF_GPA, 8, VQ_DESC_F_NEXT, 0);
    desc(0, BUF_GPA, 8, VQ_DESC_F_NEXT, 1);
    desc(1, BUF_GPA, 8, VQ_DESC_F_NEXT, 2);
    desc(2, BUF_GPA, 8, 0, 0);
    avail_add(&d, 3);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "4-descriptor chain in a 4-entry queue");
    CHECK_U64(e.n_out, 4, "n_out");
}

static void test_indirect(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("indirect table after direct descriptors");
    CHECK_U64(start(&q, &d, 4, false, true), 0, "enable");
    desc(1, BUF_GPA, 10, VQ_DESC_F_NEXT, 2);
    desc(2, TABLE_GPA, 3 * 16, VQ_DESC_F_INDIRECT, 0);
    /* table 里的 next 是表内下标；表比队列长也合法 */
    desc_at(TABLE_GPA, 0, BUF_GPA + 0x100, 20, VQ_DESC_F_NEXT, 2);
    desc_at(TABLE_GPA, 2, BUF_GPA + 0x200, 30, VQ_DESC_F_NEXT | VQ_DESC_F_WRITE, 1);
    desc_at(TABLE_GPA, 1, BUF_GPA + 0x300, 40, VQ_DESC_F_WRITE, 0);
    avail_add(&d, 1);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    CHECK_U64(e.ref.id, 1, "head is the direct chain head");
    CHECK_U64(e.n_out, 2, "n_out");
    CHECK_U64(e.n_in, 2, "n_in");
    CHECK_U64(e.seg[0].len, 10, "direct seg");
    CHECK_U64(e.seg[1].gpa, BUF_GPA + 0x100, "table entry 0");
    CHECK_U64(e.seg[2].gpa, BUF_GPA + 0x200, "table entry 2");
    CHECK_U64(e.seg[3].gpa, BUF_GPA + 0x300, "table entry 1");
    vq_push(&q, &e, 70);
    vq_flush(&q);
    CHECK_U64(used_id(&d, 0), 1, "used id is the head");

    T_CASE("indirect table longer than the queue");
    CHECK_U64(start(&q, &d, 2, false, true), 0, "enable");
    desc(0, TABLE_GPA, 6 * 16, VQ_DESC_F_INDIRECT, 0);
    for (unsigned i = 0; i < 6; i++)
        desc_at(TABLE_GPA, i, BUF_GPA + i * 0x10, 4,
                i < 5 ? VQ_DESC_F_NEXT : 0, i + 1);
    avail_add(&d, 0);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "6 entries via a 2-entry queue");
    CHECK_U64(e.n_out, 6, "n_out");
}

static void test_idx_wrap(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;
    unsigned i, bad = 0;

    T_CASE("avail and used idx wrap past 65535");
    CHECK_U64(start(&q, &d, 4, false, false), 0, "enable");
    for (i = 0; i < 70000; i++) {
        uint16_t head = i % 4;

        desc(head, BUF_GPA + head * 0x100, 8, VQ_DESC_F_WRITE, 0);
        avail_add(&d, head);
        e = new_elem();
        if (vq_pop(&q, &e) != VQ_GOT || e.ref.id != head) {
            bad++;
            break;
        }
        vq_push(&q, &e, i & 7);
        vq_flush(&q);
        if (used_idx() != (uint16_t)(i + 1) ||
            used_id(&d, (uint16_t)i) != head ||
            used_len(&d, (uint16_t)i) != (i & 7)) {
            bad++;
            break;
        }
    }
    CHECK_U64(bad, 0, "round trip %u", i);
    CHECK_U64(g_logs, 0, "no diagnostics");

    T_CASE("a full queue of entries across the wrap");
    /* 现在 last_avail == 70000 mod 65536；一次放满 4 个 */
    for (i = 0; i < 4; i++) {
        desc(i, BUF_GPA, 8, 0, 0);
        avail_add(&d, i);
    }
    for (i = 0; i < 4; i++) {
        e = new_elem();
        CHECK_U64(vq_pop(&q, &e), VQ_GOT, "entry %u", i);
        CHECK_U64(e.ref.id, i, "head %u", i);
    }
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "drained");
}

static void test_notify_flags(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("without EVENT_IDX: interrupt unless NO_INTERRUPT");
    CHECK_U64(start(&q, &d, 8, false, false), 0, "enable");
    vq_flush(&q);
    CHECK(!vq_should_interrupt(&q), "nothing pushed");
    desc(0, BUF_GPA, 8, VQ_DESC_F_WRITE, 0);
    avail_add(&d, 0);
    e = new_elem();
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(vq_should_interrupt(&q), "flags 0");
    CHECK(!vq_should_interrupt(&q), "already decided for this push");
    put16(AVAIL_GPA, VQ_AVAIL_F_NO_INTERRUPT);
    avail_add(&d, 0);
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(!vq_should_interrupt(&q), "NO_INTERRUPT");
    /* used_event 不起作用 */
    put16(AVAIL_GPA, 0);
    set_used_event(&d, 100);
    avail_add(&d, 0);
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(vq_should_interrupt(&q), "used_event ignored without EVENT_IDX");

    T_CASE("without EVENT_IDX: kick disable/enable via used flags");
    vq_kick_disable(&q);
    CHECK_U64(used_flags(), VQ_USED_F_NO_NOTIFY, "disable");
    CHECK(!vq_kick_enable(&q), "no new work");
    CHECK_U64(used_flags(), 0, "enable");
    vq_kick_disable(&q);
    avail_add(&d, 0);
    CHECK(vq_kick_enable(&q), "work arrived while disabled");
}

static void test_notify_event_idx(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;
    unsigned i;

    T_CASE("EVENT_IDX: interrupt only when used idx passes used_event");
    CHECK_U64(start(&q, &d, 8, true, false), 0, "enable");
    for (i = 0; i < 8; i++)
        desc(i, BUF_GPA, 8, VQ_DESC_F_WRITE, 0);

    /* used_event = 0：驱动要第一个条目完成就通知 */
    set_used_event(&d, 0);
    avail_add(&d, 0);
    e = new_elem();
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(vq_should_interrupt(&q), "entry 0 published, used_event 0");

    /* used_event = 3：发布条目 1、2 时不通知，发布 3 时通知 */
    set_used_event(&d, 3);
    for (i = 1; i <= 2; i++) {
        avail_add(&d, i);
        vq_pop(&q, &e);
        vq_push(&q, &e, 8);
        vq_flush(&q);
        CHECK(!vq_should_interrupt(&q), "entry %u, used_event 3", i);
    }
    /* flags 的 NO_INTERRUPT 在 EVENT_IDX 下被忽略 */
    put16(AVAIL_GPA, VQ_AVAIL_F_NO_INTERRUPT);
    avail_add(&d, 3);
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(vq_should_interrupt(&q), "entry 3 published, used_event 3");

    /* 一批发布越过 used_event 也只判一次 */
    set_used_event(&d, 5);
    for (i = 4; i <= 6; i++) {
        avail_add(&d, i);
        vq_pop(&q, &e);
        vq_push(&q, &e, 8);
    }
    vq_flush(&q);
    CHECK(vq_should_interrupt(&q), "entries 4..6 published, used_event 5");
    /* used_event 停在已经越过的位置，不再通知 */
    avail_add(&d, 7);
    vq_pop(&q, &e);
    vq_push(&q, &e, 8);
    vq_flush(&q);
    CHECK(!vq_should_interrupt(&q), "entry 7 published, used_event 5 already passed");

    T_CASE("EVENT_IDX: kick enable writes avail_event, disable leaves flags");
    vq_kick_disable(&q);
    CHECK_U64(used_flags(), 0, "flags untouched");
    CHECK(!vq_kick_enable(&q), "no new work");
    CHECK_U64(avail_event(&d), 8, "avail_event = next entry to take");
    avail_add(&d, 0);
    CHECK(vq_kick_enable(&q), "work arrived");

    /* 设备可以留着已发布的 buffer 不取（virtio-net 接收时剩下的 buffer 放不下
     * 一个大帧），这时请求的必须是“下一个新 buffer”的 kick。驱动用 spec
     * 2.7.10 的 vring_need_event 判断：avail_event 落在本次发布之前的旧 idx
     * 后面时，以后放多少 buffer 都不会 kick */
    T_CASE("EVENT_IDX: kick enable with buffers left asks for a kick on the next one");
    CHECK(vq_kick_enable(&q), "the buffer is still there");
    avail_add(&d, 1);
    CHECK(need_event(avail_event(&d), d.avail_idx, (uint16_t)(d.avail_idx - 1)),
          "the driver kicks for the next buffer (avail_event %u, avail idx %u)",
          avail_event(&d), d.avail_idx);

    /* 刚请求过 kick 又关掉（复查时发现了新 buffer，或者改为轮询）：驱动还没有
     * 越过 avail_event，设备必须把它移开，否则下一次发布照样 kick */
    T_CASE("EVENT_IDX: kick disable takes back a request not used yet");
    vq_kick_enable(&q);
    vq_kick_disable(&q);
    avail_add(&d, 2);
    CHECK(!need_event(avail_event(&d), d.avail_idx, (uint16_t)(d.avail_idx - 1)),
          "no kick for the next buffer (avail_event %u, avail idx %u)",
          avail_event(&d), d.avail_idx);
    /* 一次发布能放的 buffer 不超过队列大小，上限是 32768 */
    CHECK(!need_event(avail_event(&d), (uint16_t)(d.avail_idx - 1 + 32768),
                      (uint16_t)(d.avail_idx - 1)),
          "no kick for the largest batch a driver can publish");
    CHECK(vq_kick_enable(&q), "buffers are waiting");
    avail_add(&d, 3);
    CHECK(need_event(avail_event(&d), d.avail_idx, (uint16_t)(d.avail_idx - 1)),
          "enable asks for a kick again");
}

/* vq_rewind 退回 first 和它之后取出的全部 chain，下次从 first 重新取 */
static void test_rewind(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e, first;
    struct vq_seg s[SEG_CAP];

    T_CASE("rewind gives back the chains from the first one on");
    start(&q, &d, 8, false, false);
    for (unsigned i = 0; i < 3; i++) {
        desc(i, BUF_GPA, 8, VQ_DESC_F_WRITE, 0);
        avail_add(&d, (uint16_t)i);
    }
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "first chain");
    first = (struct vq_elem){ .seg = s, .cap = SEG_CAP };
    CHECK_U64(vq_pop(&q, &first), VQ_GOT, "second chain");
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "third chain");
    vq_rewind(&q, &first.ref);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "second again");
    CHECK_U64(e.ref.id, 1, "its head");
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "third again");
    CHECK_U64(e.ref.id, 2, "its head");
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "then empty");
}

static void test_fail_elem(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("device-side rejection of an element");
    CHECK_U64(start(&q, &d, 8, false, false), 0, "enable");
    desc(0, BUF_GPA + 0x40, 8, 0, 0);
    avail_add(&d, 0);
    avail_add(&d, 0);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop");
    vq_fail_elem(&q, &e, "test wants only device-writable buffers");
    CHECK(vq_broken(&q), "broken");
    CHECK(g_logs >= 2, "header and one segment line");
    CHECK(strstr(g_last_log, "0x10040") != NULL, "segment GPA logged: %s", g_last_log);
    CHECK_U64(vq_pop(&q, &e), VQ_BROKEN, "no more chains");
    vq_push(&q, &e, 0);
    vq_flush(&q);
    CHECK_U64(used_idx(), 0, "push on a broken queue is dropped");

    vq_reset(&q);
    CHECK(!vq_broken(&q), "reset clears broken");
    CHECK_U64(vq_pop(&q, &e), VQ_EMPTY, "reset queue is disabled");
}

/* 每类违规单独开一个干净的队列 */
static void test_rejections(void)
{
    struct vq q;
    struct drv d;
    struct vq_elem e;

    T_CASE("reject: avail idx more than a queue ahead");
    start(&q, &d, 8, false, false);
    desc(0, BUF_GPA, 8, 0, 0);
    put16(AVAIL_GPA + 2, 9);
    expect_reject(&q, "ahead");

    T_CASE("accept: avail idx exactly a queue ahead");
    start(&q, &d, 8, false, false);
    put16(AVAIL_GPA + 2, 8);
    e = new_elem();
    desc(0, BUF_GPA, 8, 0, 0);
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "8 pending in an 8-entry queue");

    T_CASE("reject: head out of range");
    start(&q, &d, 8, false, false);
    avail_add(&d, 8);
    expect_reject(&q, "head 8");

    T_CASE("reject: next out of range");
    start(&q, &d, 8, false, false);
    desc(0, BUF_GPA, 8, VQ_DESC_F_NEXT, 8);
    avail_add(&d, 0);
    expect_reject(&q, "next index");

    T_CASE("reject: chain loops");
    start(&q, &d, 8, false, false);
    desc(0, BUF_GPA, 8, VQ_DESC_F_NEXT, 1);
    desc(1, BUF_GPA, 8, VQ_DESC_F_NEXT, 0);
    avail_add(&d, 0);
    expect_reject(&q, "loops");

    T_CASE("reject: chain loops inside an indirect table");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 2 * 16, VQ_DESC_F_INDIRECT, 0);
    desc_at(TABLE_GPA, 0, BUF_GPA, 8, VQ_DESC_F_NEXT, 1);
    desc_at(TABLE_GPA, 1, BUF_GPA, 8, VQ_DESC_F_NEXT, 0);
    avail_add(&d, 0);
    expect_reject(&q, "loops");

    T_CASE("reject: indirect next beyond the table");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 2 * 16, VQ_DESC_F_INDIRECT, 0);
    desc_at(TABLE_GPA, 0, BUF_GPA, 8, VQ_DESC_F_NEXT, 2);
    avail_add(&d, 0);
    expect_reject(&q, "indirect desc 0");

    T_CASE("reject: buffer past the end of RAM");
    start(&q, &d, 8, false, false);
    desc(0, MEM_SIZE - 4, 8, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "not guest RAM");

    T_CASE("reject: buffer reaching into a hole");
    start(&q, &d, 8, false, false);
    desc(0, HOLE_START - 4, 8, VQ_DESC_F_WRITE, 0);
    avail_add(&d, 0);
    expect_reject(&q, "addr 0x17fffc len 8 flags 0x2");

    T_CASE("reject: readable after writable");
    start(&q, &d, 8, false, false);
    desc(0, BUF_GPA, 8, VQ_DESC_F_NEXT | VQ_DESC_F_WRITE, 1);
    desc(1, BUF_GPA, 8, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "device-readable descriptor after");

    T_CASE("reject: zero-length readable after writable");
    start(&q, &d, 8, false, false);
    desc(0, BUF_GPA, 8, VQ_DESC_F_NEXT | VQ_DESC_F_WRITE, 1);
    desc(1, BUF_GPA, 0, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "device-readable descriptor after");

    T_CASE("reject: INDIRECT without negotiation");
    start(&q, &d, 8, false, false);
    desc(0, TABLE_GPA, 16, VQ_DESC_F_INDIRECT, 0);
    desc_at(TABLE_GPA, 0, BUF_GPA, 8, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "VIRTIO_F_INDIRECT_DESC");

    T_CASE("reject: INDIRECT with NEXT");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 16, VQ_DESC_F_INDIRECT | VQ_DESC_F_NEXT, 1);
    desc(1, BUF_GPA, 8, 0, 0);
    desc_at(TABLE_GPA, 0, BUF_GPA, 8, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "together with NEXT");

    T_CASE("reject: nested indirect");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 16, VQ_DESC_F_INDIRECT, 0);
    desc_at(TABLE_GPA, 0, TABLE_GPA + 0x100, 16, VQ_DESC_F_INDIRECT, 0);
    desc_at(TABLE_GPA + 0x100, 0, BUF_GPA, 8, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "inside an indirect table");

    T_CASE("reject: indirect table length 0");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 0, VQ_DESC_F_INDIRECT, 0);
    avail_add(&d, 0);
    expect_reject(&q, "multiple of 16");

    T_CASE("reject: indirect table length not a multiple of 16");
    start(&q, &d, 8, false, true);
    desc(0, TABLE_GPA, 24, VQ_DESC_F_INDIRECT, 0);
    avail_add(&d, 0);
    expect_reject(&q, "multiple of 16");

    T_CASE("reject: indirect table outside RAM");
    start(&q, &d, 8, false, true);
    desc(0, HOLE_START, 16, VQ_DESC_F_INDIRECT, 0);
    avail_add(&d, 0);
    expect_reject(&q, "indirect table is not guest RAM");

    T_CASE("reject: total length beyond 32 bits");
    start(&q, &d, 8, false, false);
    desc(0, BIG_GPA, 0x80000000u, VQ_DESC_F_NEXT, 1);
    desc(1, BIG_GPA, 0x80000000u, 0, 0);
    avail_add(&d, 0);
    expect_reject(&q, "4 GiB");

    T_CASE("reject: more segments than the device accepts");
    start(&q, &d, 16, false, false);
    for (unsigned i = 0; i <= SEG_CAP; i++)
        desc(i, BUF_GPA, 8, i < SEG_CAP ? VQ_DESC_F_NEXT : 0, i + 1);
    avail_add(&d, 0);
    expect_reject(&q, "more segments");

    T_CASE("accept: exactly cap segments");
    start(&q, &d, 16, false, false);
    for (unsigned i = 0; i < SEG_CAP; i++)
        desc(i, BUF_GPA, 8, i < SEG_CAP - 1 ? VQ_DESC_F_NEXT : 0, i + 1);
    avail_add(&d, 0);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "cap segments");
    CHECK_U64(e.n_out, SEG_CAP, "n_out");

    T_CASE("reset after broken makes the queue usable again");
    start(&q, &d, 8, false, false);
    avail_add(&d, 9);
    expect_reject(&q, "head 9");
    vq_reset(&q);
    {
        struct vq_config cfg = { .index = 3, .num = 8, .desc_gpa = DESC_GPA,
                                 .avail_gpa = AVAIL_GPA, .used_gpa = USED_GPA };

        /* 驱动复位后从 idx 0 重新开始 */
        memset(g_mem, 0, sizeof(g_mem));
        d.avail_idx = 0;
        CHECK_U64(vq_enable(&q, &cfg, &g_vq_mem), 0, "re-enable");
    }
    desc(1, BUF_GPA, 8, 0, 0);
    avail_add(&d, 1);
    e = new_elem();
    CHECK_U64(vq_pop(&q, &e), VQ_GOT, "pop after reset");
    CHECK_U64(e.ref.id, 1, "head");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    test_enable_checks();
    test_empty_and_round_trip();
    test_chain();
    test_indirect();
    test_idx_wrap();
    test_notify_flags();
    test_notify_event_idx();
    test_rewind();
    test_fail_elem();
    test_rejections();
    return T_SUMMARY();
}
