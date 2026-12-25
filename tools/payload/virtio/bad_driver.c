/* tools/payload/virtio/bad_driver.c — 不守约定的 virtio-rng 驱动
 *
 * 每个用例先把设备带到正常状态，再做一件违反 spec 的事，检查设备的反应：
 * 要么忽略这次访问，要么置 DEVICE_NEEDS_RESET 并发配置变更通知；然后写 0
 * 复位，重新初始化，要一次随机数，证明设备恢复可用。VMM 打的诊断由 host 侧
 * 的测试核对。
 *
 * 每个用例打一行 "ok NAME" 或 "FAIL NAME"，最后一行汇总；退出码是失败数。
 */
#include "lib.h"

static const char *g_case;
static bool        g_ok;
static unsigned    g_fails, g_cases;

#define EXPECT(cond)                                                          \
    do {                                                                      \
        if (!(cond)) {                                                        \
            say("  %s: line %u: %s\n", g_case, (uint64_t)__LINE__, #cond);    \
            g_ok = false;                                                     \
        }                                                                     \
    } while (0)

#define RUNNING  (S_INIT | VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK)
#define BROKEN   (RUNNING | VIRTIO_CONFIG_S_NEEDS_RESET)

static void quiet_polls(unsigned n)
{
    while (n--)
        (void)inb(0x3FD);
}

/* 设备认定队列坏了：NEEDS_RESET 出现、ISR 报配置变更、一个条目都没还 */
static void expect_broken(void)
{
    EXPECT(POLL_UNTIL(status() & VIRTIO_CONFIG_S_NEEDS_RESET));
    EXPECT(status() == BROKEN);
    EXPECT(mmio_read(V.isr, 1) & VIRTIO_PCI_ISR_CONFIG);
    EXPECT(USED->idx == 0);
}

/* ------------------------------------------------------------------ */
/* 正常行为                                                            */
/* ------------------------------------------------------------------ */

static void good_layout(void)
{
    EXPECT(V.notify_mult == 4 && V.notify_len >= 2);
    dev_reset();
    EXPECT(CR2(VIRTIO_PCI_COMMON_NUMQ) == 1);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == QSIZE);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_ENABLE) == 0);
    EXPECT(CR2(VIRTIO_PCI_COMMON_MSIX) == VIRTIO_MSI_NO_VECTOR);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_MSIX) == VIRTIO_MSI_NO_VECTOR);
    /* 不存在的队列 Queue Size 读 0 */
    CW2(VIRTIO_PCI_COMMON_Q_SELECT, 1);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == 0);
    CW2(VIRTIO_PCI_COMMON_Q_SELECT, 0);
}

/* INTx 路径的 ISR：完成后 bit 0 置位、PCI status 的 Interrupt Status 跟着
 * 置位，读一次 ISR 两者都清零 */
static void good_isr(void)
{
    EXPECT(roundtrip());
    EXPECT(POLL_UNTIL(cfg_read(PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
    EXPECT(mmio_read(V.isr, 1) == 1);
    EXPECT(mmio_read(V.isr, 1) == 0);
    EXPECT(!(cfg_read(PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
}

static void window_aim(uint32_t off, uint32_t len)
{
    cfg_write(V.window + VIRTIO_PCI_CAP_BAR, 1, 0);
    cfg_write(V.window + VIRTIO_PCI_CAP_OFFSET, 4, off);
    cfg_write(V.window + VIRTIO_PCI_CAP_LENGTH, 4, len);
}

/* 经 PCI 配置访问窗口读写 common configuration、发通知 */
static void good_cfg_window(void)
{
    unsigned data = V.window + sizeof(struct virtio_pci_cap);

    dev_start(0);
    window_aim((uint32_t)(V.common - V.bar0) + VIRTIO_PCI_COMMON_STATUS, 1);
    EXPECT(cfg_read(data, 1) == RUNNING);
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    make_avail(0);
    window_aim((uint32_t)(V.notify - V.bar0), 2);
    cfg_write(data, 2, 0);
    EXPECT(POLL_UNTIL(USED->idx == 1));
    window_aim((uint32_t)(V.common - V.bar0) + VIRTIO_PCI_COMMON_STATUS, 1);
    cfg_write(data, 1, 0);
    EXPECT(status() == 0);
}

static void good_indirect(void)
{
    volatile struct desc *t = (volatile struct desc *)(uintptr_t)TABLE_GPA;
    unsigned i;

    dev_start(FEAT_INDIRECT);
    for (i = 0; i < 4; i++)
        t[i] = (struct desc){ BUF_GPA + 0x1000 * i, 32,
                              (uint16_t)(F_WRITE | (i < 3 ? F_NEXT : 0)), (uint16_t)(i + 1) };
    put_desc(5, TABLE_GPA, 4 * sizeof(struct desc), F_INDIRECT, 0);
    make_avail(5);
    kick();
    EXPECT(POLL_UNTIL(USED->idx == 1));
    EXPECT(USED->ring[0].id == 5 && USED->ring[0].len == 128);
}

/* ------------------------------------------------------------------ */
/* 坏的队列内容                                                        */
/* ------------------------------------------------------------------ */

static void bad_gpa(void)
{
    dev_start(0);
    put_desc(0, ram_end + 0x1000, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    expect_broken();
}

static void bad_gpa_wrap(void)
{
    dev_start(0);
    put_desc(0, ~0ull - 15, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    expect_broken();
}

static void bad_loop(void)
{
    dev_start(0);
    put_desc(3, BUF_GPA, 64, F_WRITE | F_NEXT, 4);
    put_desc(4, BUF_GPA, 64, F_WRITE | F_NEXT, 3);
    make_avail(3);
    kick();
    expect_broken();
}

/* 直接描述符的 chain 超过 Queue Size 就一定成环，所以“超长但不成环”只能用
 * indirect table 构造：比 Queue Size 多一项 */
static void bad_too_long(void)
{
    volatile struct desc *t = (volatile struct desc *)(uintptr_t)TABLE_GPA;
    unsigned i;

    dev_start(FEAT_INDIRECT);
    for (i = 0; i <= QSIZE; i++)
        t[i] = (struct desc){ BUF_GPA + 16 * i, 16,
                              (uint16_t)(F_WRITE | (i < QSIZE ? F_NEXT : 0)),
                              (uint16_t)(i + 1) };
    put_desc(0, TABLE_GPA, (QSIZE + 1) * sizeof(struct desc), F_INDIRECT, 0);
    make_avail(0);
    kick();
    expect_broken();
}

/* 没有协商 INDIRECT_DESC 却用它 */
static void bad_indirect(void)
{
    dev_start(0);
    put_desc(0, TABLE_GPA, 16, F_INDIRECT, 0);
    make_avail(0);
    kick();
    expect_broken();
}

static void bad_direction(void)
{
    dev_start(0);
    put_desc(0, BUF_GPA, 64, 0, 0);     /* 设备只读：熵设备没有东西可读 */
    make_avail(0);
    kick();
    expect_broken();
}

static void bad_direction_order(void)
{
    dev_start(0);
    put_desc(0, BUF_GPA, 64, F_WRITE | F_NEXT, 1);
    put_desc(1, BUF_GPA + 64, 64, 0, 0);
    make_avail(0);
    kick();
    expect_broken();
}

static void bad_avail_jump(void)
{
    dev_start(0);
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    AVAIL->idx = QSIZE + 1;
    kick();
    expect_broken();
}

static void bad_head(void)
{
    dev_start(0);
    make_avail(QSIZE);
    kick();
    expect_broken();
}

/* 坏掉之后继续 kick，设备不再取请求 */
static void bad_kick_when_broken(void)
{
    bad_head();
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    AVAIL->ring[0] = 0;
    kick();
    quiet_polls(2000);
    EXPECT(USED->idx == 0);
    EXPECT(status() == BROKEN);
}

/* ------------------------------------------------------------------ */
/* 坏的初始化次序和寄存器写                                            */
/* ------------------------------------------------------------------ */

static void bad_early_kick(void)
{
    dev_setup(0);
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    quiet_polls(2000);
    EXPECT(USED->idx == 0);
    EXPECT(status() == (S_INIT | VIRTIO_CONFIG_S_FEATURES_OK));
    set_status(RUNNING);
    kick();
    EXPECT(POLL_UNTIL(USED->idx == 1));
}

/* features 里有设备没提供的位：FEATURES_OK 读回是 0，硬写 DRIVER_OK 也不生效 */
static void refuse_features(uint64_t f)
{
    dev_reset();
    set_status(S_INIT);
    write_features(f);
    set_status(S_INIT | VIRTIO_CONFIG_S_FEATURES_OK);
    EXPECT(status() == S_INIT);
    set_status(S_INIT | VIRTIO_CONFIG_S_DRIVER_OK);
    EXPECT(status() == S_INIT);
}

static void bad_features(void)
{
    refuse_features(FEAT_VERSION_1 | 1);                /* 设备类型的位 */
    refuse_features(FEAT_VERSION_1 | 1ull << 34);       /* RING_PACKED */
    refuse_features(FEAT_INDIRECT);                     /* 缺 VERSION_1 */

    /* 64 位以上 */
    dev_reset();
    set_status(S_INIT);
    write_features(FEAT_VERSION_1);
    CW4(VIRTIO_PCI_COMMON_GFSELECT, 2);
    CW4(VIRTIO_PCI_COMMON_GF, 1);
    set_status(S_INIT | VIRTIO_CONFIG_S_FEATURES_OK);
    EXPECT(status() == S_INIT);
}

static void bad_features_late(void)
{
    dev_setup(0);
    write_features(FEAT_VERSION_1 | FEAT_EVENT_IDX);
    CW4(VIRTIO_PCI_COMMON_GFSELECT, 0);
    EXPECT(CR4(VIRTIO_PCI_COMMON_GF) == 0);
}

static void bad_resize(void)
{
    dev_start(0);
    CW2(VIRTIO_PCI_COMMON_Q_SIZE, QSIZE / 2);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == QSIZE);
    CW4(VIRTIO_PCI_COMMON_Q_DESCLO, 0);
    EXPECT(CR4(VIRTIO_PCI_COMMON_Q_DESCLO) == DESC_GPA);
    CW2(VIRTIO_PCI_COMMON_Q_ENABLE, 0);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_ENABLE) == 1);
    /* 队列照旧可用 */
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    EXPECT(POLL_UNTIL(USED->idx == 1));
}

static void bad_queue_size(void)
{
    dev_reset();
    CW2(VIRTIO_PCI_COMMON_Q_SIZE, 48);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == QSIZE);
    CW2(VIRTIO_PCI_COMMON_Q_SIZE, QSIZE * 2);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == QSIZE);
    CW2(VIRTIO_PCI_COMMON_Q_SIZE, 0);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_SIZE) == QSIZE);
}

/* 环不在 RAM 里：启用失败。那时还没有 DRIVER_OK，通知推迟到 DRIVER_OK */
static void bad_ring_gpa(void)
{
    dev_reset();
    set_status(S_INIT);
    write_features(FEAT_VERSION_1);
    set_status(S_INIT | VIRTIO_CONFIG_S_FEATURES_OK);
    queue_addrs(DESC_GPA, AVAIL_GPA, ram_end - 16);
    CW2(VIRTIO_PCI_COMMON_Q_ENABLE, 1);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_ENABLE) == 0);
    EXPECT(status() == (S_INIT | VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_NEEDS_RESET));
    EXPECT(mmio_read(V.isr, 1) == 0);
    set_status(RUNNING);
    EXPECT(status() == BROKEN);
    EXPECT(mmio_read(V.isr, 1) == VIRTIO_PCI_ISR_CONFIG);
}

static void bad_vector(void)
{
    dev_reset();
    CW2(VIRTIO_PCI_COMMON_MSIX, 2);         /* 表只有 0 和 1 */
    EXPECT(CR2(VIRTIO_PCI_COMMON_MSIX) == VIRTIO_MSI_NO_VECTOR);
    CW2(VIRTIO_PCI_COMMON_Q_MSIX, 1);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_MSIX) == 1);
    CW2(VIRTIO_PCI_COMMON_Q_MSIX, 0x800);
    EXPECT(CR2(VIRTIO_PCI_COMMON_Q_MSIX) == VIRTIO_MSI_NO_VECTOR);
}

static void bad_width(void)
{
    dev_reset();
    EXPECT(mmio_read(V.common + VIRTIO_PCI_COMMON_STATUS, 4) == ~0u);
    mmio_write(V.common + VIRTIO_PCI_COMMON_STATUS, 4, 1);
    EXPECT(status() == 0);
    /* 跨过 BAR0 的结尾 */
    EXPECT(mmio_read(V.bar0 + 0x3FFE, 4) == ~0u);
    mmio_write(V.bar0 + 0x3FFE, 4, 0);
}

/* 队列启用后关掉 Bus Master：设备不得再访问内存 */
static void bad_bus_master(void)
{
    dev_start(0);
    /* 请求在关掉之后才放：设备启动时会自己看一遍队列 */
    cfg_write(PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
    put_desc(0, BUF_GPA, 64, F_WRITE, 0);
    make_avail(0);
    kick();
    quiet_polls(2000);
    EXPECT(USED->idx == 0);
    cfg_write(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    kick();
    EXPECT(POLL_UNTIL(USED->idx == 1));
}

/* ------------------------------------------------------------------ */
/* 处理到一半时复位                                                    */
/* ------------------------------------------------------------------ */

#define RESET_ROUNDS  300u
#define BUF_LEN       4096u

static bool all_bytes(uintptr_t a, size_t n, uint8_t v)
{
    const uint64_t *p = (const uint64_t *)a;
    uint64_t want = 0x0101010101010101ull * v;

    for (; n; n -= 8)
        if (*p++ != want)
            return false;
    return true;
}

/* 填满队列、kick，等设备还回 round % 24 个之后立刻写 0。读回 0 之后内存归
 * 驱动：全部涂成 0xAA，设备再写一个字节都看得见。多数轮次复位时应当还有
 * 请求没处理，最后核对这一点，否则这个用例什么都没测到 */
static void reset_midway(void)
{
    unsigned r, i, midway = 0;

    for (r = 0; r < RESET_ROUNDS && g_ok; r++) {
        uint16_t want = (uint16_t)(r % 24);

        dev_start(0);
        for (i = 0; i < QSIZE; i++) {
            put_desc(i, BUF_GPA + BUF_LEN * i, BUF_LEN, F_WRITE, 0);
            make_avail((uint16_t)i);
        }
        kick();
        while (USED->idx < want)
            __asm__ __volatile__("pause");
        dev_reset();
        midway += USED->idx < QSIZE;
        memset((void *)(uintptr_t)BUF_GPA, 0xAA, QSIZE * BUF_LEN);
        memset((void *)(uintptr_t)USED_GPA, 0xAA, 0x1000);
        quiet_polls(50);
        EXPECT(all_bytes(BUF_GPA, QSIZE * BUF_LEN, 0xAA));
        EXPECT(all_bytes(USED_GPA, 0x1000, 0xAA));
        EXPECT(mmio_read(V.isr, 1) == 0);
    }
    say("  reset_midway: %u of %u resets hit a half-processed queue\n",
        (uint64_t)midway, (uint64_t)r);
    /* 设备分批处理，每批之间必须把锁让给等着写 status 的 vCPU，所以多数复位
     * 应当打在半途。让出失效时只剩零星几次 */
    EXPECT(midway > r / 2);
}

/* ------------------------------------------------------------------ */

static const struct {
    const char *name;
    void      (*fn)(void);
} cases[] = {
#define C(f) { #f, f }
    C(good_layout), C(good_isr), C(good_cfg_window), C(good_indirect),
    C(bad_gpa), C(bad_gpa_wrap), C(bad_loop), C(bad_too_long), C(bad_indirect),
    C(bad_direction), C(bad_direction_order), C(bad_avail_jump), C(bad_head),
    C(bad_kick_when_broken),
    C(bad_early_kick), C(bad_features), C(bad_features_late), C(bad_resize),
    C(bad_queue_size), C(bad_ring_gpa), C(bad_vector), C(bad_width),
    C(bad_bus_master), C(reset_midway),
#undef C
};

void payload_main(const char *cmdline)
{
    unsigned i;

    (void)cmdline;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        g_case = cases[i].name;
        g_ok = true;
        say("== %s\n", g_case);
        cases[i].fn();
        EXPECT(roundtrip());
        say("%s %s\n", g_ok ? "ok" : "FAIL", g_case);
        g_cases++;
        g_fails += !g_ok;
    }
    say("bad_driver: %u cases, %u failed\n", (uint64_t)g_cases, (uint64_t)g_fails);
    payload_exit((uint8_t)g_fails);
}
