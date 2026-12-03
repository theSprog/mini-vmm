/* tools/payload/virtio/fuzz.c — guest 侧的 virtio-pci fuzz
 *
 * 反复做：把设备带到（或接近）正常运行状态，随机写 transport 寄存器、配置
 * 空间、MSI-X table 和队列内容，其间不停 kick；然后复位，用正常流程要一次
 * 随机数。判据有两条：VMM 自己不出错（host 侧用 ASan/UBSan 构建，看有没有
 * 报告），以及无论之前写过什么，复位之后设备都恢复可用。
 *
 * 命令行：seconds=N seed=N。时间按 RTC 的秒数；同一个 seed 生成同一串操作，
 * 但 I/O 线程和 vCPU 之间的交错不可重现。
 *
 * payload 没有 IDT，和设备共用一份内存，随机的内容不能打到自己：
 *   - 设备会写的地址和环的位置只取 SCRATCH、低端内存或者 RAM 之外，长度再大
 *     熵设备一次也只写 VIRTIO_RNG_MAX_FILL 字节。
 *   - 环可以互相重叠，于是 avail ring 的表项会被当成描述符的地址。越界的
 *     head 都带最高位，拼出来的地址不会落进 payload。
 *   - MSI-X 的消息只用 fixed 投递：NMI、INIT 会让没有 IDT 的 CPU triple fault。
 */
#include "lib.h"

static uint64_t g_rng;
static unsigned g_used, g_broken, g_rounds;

static uint64_t rnd64(void)     /* xorshift64* */
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 2685821657736338717ull;
}

static uint32_t rnd(uint32_t n) { return (uint32_t)((rnd64() >> 32) % n); }
static bool     one_in(uint32_t n) { return rnd(n) == 0; }

/* 每轮随机选的非法程度：队列内容里平均每这么多处有一处非法。任何一处非法都让
 * 队列坏到下次复位，固定用高比例的话，队列几乎没有机会处理正常请求，环回绕、
 * 分批、通知抑制这些路径就走不到 */
static uint32_t g_rarity = 8;
static bool     bad(void) { return one_in(g_rarity); }

/* 设备可以去读写、打坏了也没关系的地址，加上各种非法地址 */
static uint64_t any_gpa(void)
{
    if (!bad())
        return SCRATCH_BASE + rnd(SCRATCH_SIZE - 0x10000);
    switch (rnd(5)) {
    case 0:  return RAM_END - rnd(0x2000);              /* 横跨 RAM 结尾 */
    case 1:  return RAM_END + rnd(0x10000000);
    case 2:  return 0xC0000000u + rnd(0x10000);         /* BAR 一带 */
    case 3:  return ~0ull - rnd(0x2000);                /* 加上长度会回绕 */
    default: return rnd64() | 1ull << 40;
    }
}

static uint32_t any_len(void)
{
    if (bad())
        return one_in(2) ? 0xFFFFFFFFu - rnd(32) : rnd(0x1000000);
    return one_in(16) ? 0 : one_in(16) ? rnd(0x10000) : rnd(512);
}

static uint16_t any_index(void)
{
    return (uint16_t)(bad() ? 0x8000 | rnd(0x8000) : rnd(QSIZE));
}

static struct desc any_desc(bool in_table)
{
    struct desc d = { any_gpa(), any_len(), F_WRITE, any_index() };

    /* chain 平均很短，随机的 next 才不至于总是成环 */
    if (one_in(6))
        d.flags |= F_NEXT;
    if (bad())
        d.flags &= (uint16_t)~F_WRITE;
    if (one_in(64))
        d.flags |= 0x8000;          /* 未定义的位，设备应当忽略 */
    if (in_table ? bad() : one_in(6)) {
        d.flags = (uint16_t)(F_INDIRECT | (bad() ? F_NEXT : 0));
        d.addr = TABLE_GPA + 16 * rnd(16);
        d.len = bad() ? any_len() : 16 * (1 + rnd(QSIZE));
    }
    return d;
}

/* 一条依次相连的长 chain，段数在设备上限两侧。随机的 next 总是先成环，拼不出
 * 这样的 chain，设备那边的段数上限就从来没有被碰到过 */
static void long_chain(void)
{
    volatile struct desc *t = (volatile struct desc *)(uintptr_t)TABLE_GPA;
    unsigned i, n = 1 + rnd(2 * QSIZE), head = rnd(QSIZE);

    for (i = 0; i < n; i++)
        t[i] = (struct desc){ any_gpa(), 1 + rnd(64),
                              (uint16_t)(F_WRITE | (i + 1 < n ? F_NEXT : 0)), (uint16_t)(i + 1) };
    put_desc(head, TABLE_GPA, 16 * n, F_INDIRECT, 0);
    make_avail((uint16_t)head);
}

static void fuzz_rings(void)
{
    unsigned i, n = rnd(8);

    for (i = 0; i < n; i++) {
        if (one_in(3))
            ((volatile struct desc *)(uintptr_t)TABLE_GPA)[rnd(2 * QSIZE)] = any_desc(true);
        else
            DESC[rnd(QSIZE)] = any_desc(false);
    }
    if (one_in(32))
        long_chain();
    for (i = rnd(16); i; i--)
        make_avail(any_index());
    if (bad())
        AVAIL->idx = (uint16_t)rnd(0x10000);
    if (one_in(16))
        AVAIL->flags = (uint16_t)rnd(2);
    if (one_in(8))
        AVAIL->ring[QSIZE] = (uint16_t)rnd(0x10000);    /* used_event */
    kick();
    /* 一半时候等设备追上，另一半让驱动和设备同时动同一个环 */
    if (one_in(2))
        for (i = 0; i < 200 && USED->idx != AVAIL->idx; i++)
            (void)inb(0x3FD);
}

static void fuzz_common(void)
{
    static const struct { uint8_t off, size; } f[] = {
        { VIRTIO_PCI_COMMON_DFSELECT, 4 },  { VIRTIO_PCI_COMMON_GFSELECT, 4 },
        { VIRTIO_PCI_COMMON_GF, 4 },        { VIRTIO_PCI_COMMON_MSIX, 2 },
        { VIRTIO_PCI_COMMON_STATUS, 1 },    { VIRTIO_PCI_COMMON_Q_SELECT, 2 },
        { VIRTIO_PCI_COMMON_Q_SIZE, 2 },    { VIRTIO_PCI_COMMON_Q_MSIX, 2 },
        { VIRTIO_PCI_COMMON_Q_ENABLE, 2 },  { VIRTIO_PCI_COMMON_Q_DESCLO, 4 },
        { VIRTIO_PCI_COMMON_Q_AVAILLO, 4 }, { VIRTIO_PCI_COMMON_Q_USEDLO, 4 },
        { VIRTIO_PCI_COMMON_Q_DESCHI, 4 },  { VIRTIO_PCI_COMMON_Q_AVAILHI, 4 },
        { VIRTIO_PCI_COMMON_Q_USEDHI, 4 },
    };
    unsigned i = rnd(sizeof(f) / sizeof(f[0]));
    uint32_t v;

    if (f[i].off >= VIRTIO_PCI_COMMON_Q_DESCLO)
        /* 高半部基本只写 0，否则环几乎总在 RAM 之外 */
        v = f[i].off % 8 ? (one_in(8) ? (uint32_t)rnd64() : 0) : (uint32_t)any_gpa() & ~15u;
    else
        v = one_in(4) ? (uint32_t)rnd64() : rnd(f[i].size == 1 ? 256 : 70);
    /* 低 32 位的地址若取自 64 位的非法值，可能正好落在 payload 里 */
    if (f[i].off >= VIRTIO_PCI_COMMON_Q_DESCLO && f[i].off % 8 == 0 &&
        v >= PAYLOAD_BASE - 0x10000 && v < PAYLOAD_END)
        v = SCRATCH_BASE;
    mmio_write(V.common + f[i].off, f[i].size, v);
}

/* BAR0 里任意位置、任意宽度，包括跨出结尾 */
static void fuzz_bar0(void)
{
    uintptr_t a = V.bar0 + 0x1000 * rnd(4) + rnd(one_in(4) ? 0x1000 : 0x48);
    unsigned size = 1u << rnd(3);

    if (a >= V.bar0 + VIRTIO_PCI_COMMON_Q_DESCLO && a < V.bar0 + 0x38)
        return;                 /* 环地址由 fuzz_common 写，那里避开了 payload */
    if (one_in(2))
        mmio_write(a, size, (uint32_t)rnd64());
    else
        (void)mmio_read(a, size);
}

static void fuzz_msix(void)
{
    uint32_t off = 4 * rnd(one_in(8) ? 0x400 : 8), v = (uint32_t)rnd64();

    switch (off % 16) {
    case 0:  v = one_in(8) ? v : 0xFEE00000u; break;
    case 4:  v = one_in(8) ? v : 0; break;
    case 8:  v &= 0xFF; break;                  /* fixed 投递 */
    default: v = rnd(2); break;
    }
    mmio_write(V.bar1 + off, 4, v);
    if (one_in(32))
        cfg_write(V.msix + PCI_MSIX_FLAGS, 2, rnd(4) << 14);
}

/* 配置空间：command 的各位，以及配置访问窗口。BAR 寄存器不碰，否则 payload
 * 自己也找不到设备了 */
static void fuzz_cfg(void)
{
    unsigned data = V.window + sizeof(struct virtio_pci_cap);

    if (one_in(4)) {
        cfg_write(PCI_COMMAND, 2, (one_in(4) ? 0 : PCI_COMMAND_MEMORY) |
                                  (one_in(4) ? 0 : PCI_COMMAND_MASTER) |
                                  (one_in(4) ? PCI_COMMAND_INTX_DISABLE : 0));
        return;
    }
    cfg_write(V.window + VIRTIO_PCI_CAP_BAR, 1, one_in(8) ? rnd(256) : 0);
    /* 避开环地址寄存器，理由同 fuzz_bar0 */
    cfg_write(V.window + VIRTIO_PCI_CAP_OFFSET, 4,
              one_in(8) ? (uint32_t)rnd64() | 0x1000 : 0x1000 * rnd(4) + rnd(0x20));
    cfg_write(V.window + VIRTIO_PCI_CAP_LENGTH, 4, one_in(8) ? (uint32_t)rnd64() : 1u << rnd(3));
    if (one_in(2))
        cfg_write(data, 1u << rnd(3), (uint32_t)rnd64());
    else
        (void)cfg_read(data + rnd(4), 1);
}

/* 统计这一次运行的结果，然后复位 */
static void finish(void)
{
    cfg_write(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    if (USED->idx < 0x8000)     /* 更大的是被别的写打坏了，不是条目数 */
        g_used += USED->idx;
    g_broken += !!(status() & VIRTIO_CONFIG_S_NEEDS_RESET);
    dev_reset_all();
}

static void start(void)
{
    unsigned i;

    /* INDIRECT 基本都协商：没有它，带 INDIRECT 的描述符第一个就让队列坏掉 */
    dev_start((one_in(8) ? 0 : FEAT_INDIRECT) | rnd(2) * FEAT_EVENT_IDX);
    g_rarity = 2u << (2 * rnd(7));
    for (i = 0; i < QSIZE; i++) {
        put_desc(i, SCRATCH_BASE + 0x100000 + 0x1000 * i, 64, F_WRITE, 0);
        ((volatile struct desc *)(uintptr_t)TABLE_GPA)[i] = DESC[i];
    }
}

static bool one_round(void)
{
    unsigned n = 8 + rnd(200);

    start();
    while (n--) {
        switch (rnd(64)) {
        case 0:  fuzz_common(); break;
        case 1:  fuzz_bar0(); break;
        case 2:  fuzz_cfg(); break;
        case 3:
        case 4:  fuzz_msix(); break;
        default: fuzz_rings(); break;
        }
        /* 坏了就重新来过，留几步给“坏掉之后还继续动”的情况 */
        if (one_in(8) && (status() & VIRTIO_CONFIG_S_NEEDS_RESET)) {
            finish();
            start();
        }
    }
    finish();
    return roundtrip();
}

static uint8_t rtc_sec(void)
{
    outb(0x70, 0);
    return inb(0x71);
}

static uint64_t arg(const char *cmdline, const char *key, uint64_t dflt)
{
    const char *p, *k;

    for (p = cmdline; *p; p++) {
        for (k = key; *k && *p == *k; k++)
            p++;
        if (!*k) {
            for (dflt = 0; *p >= '0' && *p <= '9'; p++)
                dflt = dflt * 10 + (uint64_t)(*p - '0');
            return dflt;
        }
        if (!*p)
            break;
    }
    return dflt;
}

void payload_main(const char *cmdline)
{
    uint64_t seconds = arg(cmdline, "seconds=", 5), seed = arg(cmdline, "seed=", 1);
    uint64_t elapsed = 0;
    uint8_t last = rtc_sec(), now;

    g_rng = seed * 0x9E3779B97F4A7C15ull | 1;
    say("virtio_fuzz: seed %u for %u seconds\n", seed, seconds);
    while (elapsed < seconds) {
        if (!one_round()) {
            say("virtio_fuzz: FAIL: device did not recover after round %u\n",
                (uint64_t)g_rounds);
            payload_exit(1);
        }
        g_rounds++;
        now = rtc_sec();
        elapsed += now != last;
        last = now;
    }
    say("virtio_fuzz: %u rounds, %u used entries, queue broken %u times, always recovered\n",
        (uint64_t)g_rounds, (uint64_t)g_used, (uint64_t)g_broken);
}
