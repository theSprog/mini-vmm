/* tests/fuzz/virtqueue_fuzz.c — virtqueue 设备侧（split 和 packed）的 libFuzzer target
 *
 * 被测是 src/virtio/virtqueue.c 和 virtqueue_packed.c：环里的每个字段都由 guest 写，是 VMM 里
 * guest 能直接控制偏移和长度的地方。输入就是 guest 内存的内容加上一串
 * “驱动在两轮处理之间改写内存”的操作，跑的是 include/virtio/virtqueue.h
 * 里写的标准处理循环。
 *
 * oracle 是 sanitizer 加几条接口契约，不需要知道正确的解析结果：
 *   1. 任何输入都不得触发 ASan/UBSan 报告，必须有限时间内返回；
 *   2. vq_pop 交出的每一段都完整落在某一块 guest RAM 里、长度大于 0，
 *      段数不超过 cap（逐字节读写一遍，越界由 ASan 报出）；
 *   3. map 从不以 0 长度被调用；
 *   4. 队列一旦 broken，vq_pop 不再返回 VQ_GOT。
 *
 * guest 内存是两块分开分配的堆内存，中间隔着一段没有 RAM 的地址，所以
 * “跨 slot”“落进 hole”的 buffer 都是真实的越界，map 漏检时 ASan 会报。
 *
 * 输入格式（不够长的部分按 0 处理）：
 *   [0]      Queue Size：split 是 1 << (b % 5)，packed 是 1 + b % 16
 *            （packed 的大小不必是 2 的幂）
 *   [1]      bit0 EVENT_IDX，bit1 INDIRECT_DESC，bit2 RING_PACKED
 *   [2]      cap = 1 + (b & 15)
 *   [3..]    slot A 的内容（SLOT_A_SIZE 字节），然后 slot B 的内容
 *   之后     每 4 字节一个操作：小端 u16 偏移（对 slot A 取模）、u16 值，
 *            写进 slot A 后跑一轮处理循环
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "virtio/virtqueue.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

/* 内存刻意很小：输入里要带着整块镜像，镜像越大 libFuzzer 越难把变异落到
 * 环上。Queue Size 最大 16，环放在 slot A 开头：desc 0x100 字节，avail
 * 38 字节，used 134 字节；packed 用同样的三个地址，两块 event suppression
 * 结构各 4 字节。布局改了要同步 tests/fuzz/mkseeds.py */
#define SLOT_A_GPA  0x0000u
#define SLOT_A_SIZE 0x0800u
#define SLOT_B_GPA  0x1000u     /* [0x800, 0x1000) 是 hole */
#define SLOT_B_SIZE 0x0400u
#define DESC_GPA    0x0000u
#define AVAIL_GPA   0x0100u
#define USED_GPA    0x0140u

#define HDR_LEN     3
#define MAX_CAP     16
#define MAX_ROUNDS  64          /* 一次输入最多跑这么多轮，保证有限时间 */

static uint8_t *slot_a, *slot_b;
static unsigned zero_len_maps;

static int fuzz_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (len == 0) {
        zero_len_maps++;
        return -1;
    }
    if (gpa >= SLOT_A_GPA && gpa < SLOT_A_GPA + SLOT_A_SIZE &&
        len <= SLOT_A_GPA + SLOT_A_SIZE - gpa) {
        *hva = slot_a + (gpa - SLOT_A_GPA);
        return 0;
    }
    if (gpa >= SLOT_B_GPA && gpa < SLOT_B_GPA + SLOT_B_SIZE &&
        len <= SLOT_B_GPA + SLOT_B_SIZE - gpa) {
        *hva = slot_b + (gpa - SLOT_B_GPA);
        return 0;
    }
    return -1;
}

static bool seg_inside(const struct vq_seg *s, const uint8_t *base, size_t size)
{
    const uint8_t *p = s->hva;

    return p >= base && p < base + size && s->len <= (size_t)(base + size - p);
}

/* 契约 2：段在 RAM 里且长度 > 0。逐字节碰一遍，让 ASan 来判越界 */
static uint32_t check_elem(const struct vq_elem *e)
{
    uint32_t written = 0;
    unsigned i, n = (unsigned)e->n_out + e->n_in;

    if (n > e->cap)
        __builtin_trap();
    for (i = 0; i < n; i++) {
        const struct vq_seg *s = &e->seg[i];
        volatile uint8_t *p = s->hva;

        if (s->len == 0)
            __builtin_trap();
        if (!seg_inside(s, slot_a, SLOT_A_SIZE) &&
            !seg_inside(s, slot_b, SLOT_B_SIZE))
            __builtin_trap();
        if (i < e->n_out) {
            (void)p[0];
            (void)p[s->len - 1];
        } else {
            p[0] = 0xa5;
            p[s->len - 1] = 0x5a;
            written += s->len;
        }
    }
    return written;
}

static void drain(struct vq *q, unsigned cap)
{
    struct vq_seg seg[MAX_CAP];
    struct vq_elem e = { .seg = seg, .cap = cap };
    unsigned again = 0;
    enum vq_pop_result r;

    do {
        vq_kick_disable(q);
        while ((r = vq_pop(q, &e)) == VQ_GOT) {
            /* 契约 4 */
            if (vq_broken(q))
                __builtin_trap();
            vq_push(q, &e, check_elem(&e));
        }
        if (r == VQ_BROKEN && !vq_broken(q))
            __builtin_trap();
        vq_flush(q);
        (void)vq_should_interrupt(q);
    } while (vq_kick_enable(q) && ++again < 4);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t hdr[HDR_LEN] = {0};
    struct vq_mem mem = { .map = fuzz_map };
    struct vq_config cfg;
    struct vq q;
    size_t n, rounds;

    n = size < HDR_LEN ? size : HDR_LEN;
    memcpy(hdr, data, n);
    data += n; size -= n;

    slot_a = calloc(1, SLOT_A_SIZE);
    slot_b = calloc(1, SLOT_B_SIZE);
    n = size < SLOT_A_SIZE ? size : SLOT_A_SIZE;
    memcpy(slot_a, data, n);
    data += n; size -= n;
    n = size < SLOT_B_SIZE ? size : SLOT_B_SIZE;
    memcpy(slot_b, data, n);
    data += n; size -= n;

    cfg = (struct vq_config){
        .index = 0,
        .num = (uint16_t)(hdr[1] & 4 ? 1u + hdr[0] % 16 : 1u << (hdr[0] % 5)),
        .desc_gpa = DESC_GPA, .avail_gpa = AVAIL_GPA, .used_gpa = USED_GPA,
        .event_idx = hdr[1] & 1, .indirect = hdr[1] & 2, .packed = hdr[1] & 4,
    };
    zero_len_maps = 0;
    if (vq_enable(&q, &cfg, &mem) == 0) {
        for (rounds = 0; ; rounds++) {
            uint16_t at, val;

            drain(&q, 1 + (hdr[2] & 15));
            if (rounds >= MAX_ROUNDS || size < 4)
                break;
            at  = (uint16_t)(data[0] | data[1] << 8);
            val = (uint16_t)(data[2] | data[3] << 8);
            data += 4; size -= 4;
            at %= SLOT_A_SIZE - 1;
            memcpy(slot_a + at, &val, 2);
        }
    }
    /* 契约 3 */
    if (zero_len_maps)
        __builtin_trap();

    free(slot_a);
    free(slot_b);
    return 0;
}
