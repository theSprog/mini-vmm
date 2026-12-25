/* tests/unit/pci_bus_test.c — PCI 总线：conf1 端口、配置空间语义、BAR decode
 *
 * 所有访问都从 io_bus_dispatch_pio/mmio 进去，也就是 vCPU 陷出后走的同一条
 * 路径：conf1 端口、BAR 表项都是真实注册在 src/io_bus.c 的地址表里的，BAR 搬家
 * 之后查找结果是否跟着变，测的是 vmm_io_move 和查找的真实组合。
 *
 * 判据来源：
 *   - CONFIG_ADDRESS/CONFIG_DATA 的位定义和“只认 dword 访问”：PCI 3.0
 *     第 3.2.2.3.2 节，Linux arch/x86/pci/direct.c 的 pci_check_type1()
 *   - BAR 探测：Linux drivers/pci/probe.c __pci_read_base() 的访问顺序，
 *     用同一个 pci_size() 算法从读回值推出大小（见 linux_bar_size）
 *   - command 只读位、interrupt line 0xFF：PCI 3.0 第 6.2.2、6.2.4 节
 *   - INTx：Interrupt Disable 与 Interrupt Status 的关系是 PCI 3.0 第 6.2.2、
 *     6.2.3 节；同一根线上多个设备取“或”是 INTx# 开漏线与的电气语义
 *     （第 2.2.6 节），用例里的 KVM_IRQ_LINE 序列就是 IOAPIC 引脚上应当
 *     看到的电平变化
 *   - Bus Master：第 6.2.2 节，位为 0 时设备不得发起总线访问
 *   - MSI：capability 链表是 PCI 3.0 第 6.7 节，MSI capability 的布局和
 *     读写属性是第 6.8.1 节（链表按 Linux pci_find_capability 的方式走），
 *     MSI Enable 打开时不得使用 INTx 是第 6.8.3.3 节，消息内容是第
 *     6.8.3.4 节；哪些消息不合法见 include/devices/platform/irqchip.h（Intel SDM
 *     第 13.11 节），这里记录送进 KVM_SIGNAL_MSI 的每一条消息
 *   - MSI-X：capability 和 table/PBA 的布局与读写属性是 PCI 3.0 第 6.8.2 节，
 *     访问宽度和 8 字节写的拆分是同节的实现注记，Enable 与 INTx 互斥是
 *     第 6.8.3.3 节，屏蔽、pending 置位、解除屏蔽补发、原因消失时清
 *     pending 是第 6.8.3.5 节；表项的复位值是第 6.8.2.6 至 6.8.2.10 节
 *
 * 不碰 /dev/kvm：pci.c 用到的中断注入接口全部是桩。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/pci_regs.h>

#include "vmm.h"
#include "memory.h"
#include "kvm_wrappers.h"
#include "arch/arch.h"
#include "devices/platform/irqchip.h"
#include "devices/platform/gsi_route.h"
#include "devices/pci/pci_test.h"
#include "pci/pci.h"
#include "harness.h"

/* ------------------------------------------------------------------ */
/* 桩：pci.c、pci_test.c 和 io_bus.c 引用到的外部符号                   */
/* ------------------------------------------------------------------ */

int vmm_log_level = -1;

/* 最近一条日志，和“没送达的 MSI”日志的条数：诊断输出本身也是被测行为 */
static char     g_last_log[512];
static unsigned g_drop_logs;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (strstr(g_last_log, "not delivered"))
        g_drop_logs++;
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

/* KVM_IRQ_LINE 的记录：每次调用追加一条 "gsi=level"，用例比对整串序列，
 * 多发、漏发、发错线都会体现在字符串里 */
static char g_irq_log[512];

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    size_t n = strlen(g_irq_log);

    (void)vm;
    snprintf(g_irq_log + n, sizeof(g_irq_log) - n, "%s%d=%d",
             n ? " " : "", gsi, level);
    return VMM_OK;
}

/* KVM_SIGNAL_MSI 的记录：每条消息追加 "地址:数据"。g_msi_ret 模拟 KVM
 * 没有 vCPU 收下的情形 */
static char        g_msi_log[512];
static int         g_msi_ret = VMM_OK;
static const char *g_msi_why;

int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data,
                       const char **why)
{
    size_t n = strlen(g_msi_log);

    (void)vm;
    snprintf(g_msi_log + n, sizeof(g_msi_log) - n, "%s%llx:%x",
             n ? " " : "", (unsigned long long)addr, data);
    if (g_msi_ret != VMM_OK)
        *why = g_msi_why;
    return g_msi_ret;
}

/* GSI 路由和 irqfd 的记录：路由内容真的变了时追加 "rGSI=地址:数据"（真实
 * 的 gsi_route_msi_set 同样只在变化时提交），挂上追加 "+GSI"，摘下追加
 * "-GSI"。GSI 从 24 起按分配次序编号。g_irqfd_ret 模拟 KVM_IRQFD 失败 */
static char     g_route_log[512];
static int      g_next_gsi = 24;
static uint64_t g_route_addr[64];
static uint32_t g_route_data[64];
static int      g_irqfd_ret = VMM_OK;

static void route_log(const char *fmt, int gsi, uint64_t addr, uint32_t data)
{
    size_t n = strlen(g_route_log);

    if (n)
        n += (size_t)snprintf(g_route_log + n, sizeof(g_route_log) - n, " ");
    snprintf(g_route_log + n, sizeof(g_route_log) - n, fmt, gsi,
             (unsigned long long)addr, data);
}

int gsi_route_msi_alloc(struct vmm_vm *vm)
{
    int gsi = g_next_gsi++;

    (void)vm;
    g_route_addr[gsi - 24] = 0;
    g_route_data[gsi - 24] = 0;
    return gsi;
}

int gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data)
{
    (void)vm;
    if (g_route_addr[gsi - 24] != addr || g_route_data[gsi - 24] != data) {
        g_route_addr[gsi - 24] = addr;
        g_route_data[gsi - 24] = data;
        route_log("r%d=%llx:%x", gsi, addr, data);
    }
    return VMM_OK;
}

int gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign)
{
    (void)vm;
    if (fd < 0)
        route_log("bad-fd%d", gsi, 0, 0);
    if (assign && g_irqfd_ret != VMM_OK)
        return g_irqfd_ret;
    route_log(assign ? "+%d" : "-%d", gsi, 0, 0);
    return VMM_OK;
}

/* guest RAM 只要能区分“读写发生了”和“被拦下了”：[0, sizeof(g_ram)) */
static uint8_t g_ram[0x4000];

int mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len)
{
    (void)vm;
    if (gpa > sizeof(g_ram) || len > sizeof(g_ram) - gpa)
        return VMM_ERR_GUEST;
    memcpy(dst, g_ram + gpa, len);
    return VMM_OK;
}

int mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len)
{
    (void)vm;
    if (gpa > sizeof(g_ram) || len > sizeof(g_ram) - gpa)
        return VMM_ERR_GUEST;
    memcpy(g_ram + gpa, src, len);
    return VMM_OK;
}

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{
    (void)vm;
    if (len == 0)
        return GPA_ERR_ZERO_LEN;
    if (gpa > sizeof(g_ram) || len > sizeof(g_ram) - gpa)
        return GPA_ERR_PAST_END;
    *hva = g_ram + gpa;
    return GPA_OK;
}

const char *gpa_status_str(enum gpa_status st)
{
    return st == GPA_OK ? "ok" : "rejected";
}

/* ------------------------------------------------------------------ */
/* guest 视角的访问：outb/outl/inl 和 MMIO load/store                    */
/* ------------------------------------------------------------------ */

static struct vmm_vm    g_vm;
static struct vmm_vcpu  g_vcpu;
static struct pci_bus   g_bus;
static struct pci_test  g_dev;

static void test_vm_init(void)
{
    memset(&g_vm, 0, sizeof(g_vm));
    g_vm.kvm_fd = g_vm.vm_fd = -1;
    memset(&g_vcpu, 0, sizeof(g_vcpu));
    g_vcpu.vm = &g_vm;
    g_vcpu.fd = -1;
}

static void out(uint16_t port, uint32_t size, uint32_t v)
{
    io_bus_dispatch_pio(&g_vcpu, port, true, size, 1, (uint8_t *)&v);
}

static uint32_t in(uint16_t port, uint32_t size)
{
    uint32_t v = 0;

    io_bus_dispatch_pio(&g_vcpu, port, false, size, 1, (uint8_t *)&v);
    return v;
}

static void mmio_w(uint64_t a, uint32_t size, uint32_t v)
{
    io_bus_dispatch_mmio(&g_vcpu, a, true, size, (uint8_t *)&v);
}

static uint32_t mmio_r(uint64_t a, uint32_t size)
{
    uint32_t v = 0;

    io_bus_dispatch_mmio(&g_vcpu, a, false, size, (uint8_t *)&v);
    return v;
}

/* Linux pci_conf1_read/write 的做法：先写地址，再访问 0xCFC + (reg & 3) */
#define CONF1_ADDR(slot, reg)  (0x80000000u | (uint32_t)(slot) << 11 | ((reg) & 0xFC))

static uint32_t cfg_r(int slot, int reg, uint32_t size)
{
    out(0xCF8, 4, CONF1_ADDR(slot, reg));
    return in((uint16_t)(0xCFC + (reg & 3)), size);
}

static void cfg_w(int slot, int reg, uint32_t size, uint32_t v)
{
    out(0xCF8, 4, CONF1_ADDR(slot, reg));
    out((uint16_t)(0xCFC + (reg & 3)), size, v);
}

/* Linux __pci_read_base 的探测序列 + pci_size()：返回推出的 BAR 大小，
 * 0 表示 Linux 会认为这个 BAR 没实现。 */
static uint64_t linux_bar_size(int slot, int bar)
{
    int pos = PCI_BASE_ADDRESS_0 + 4 * bar;
    uint32_t cmd = cfg_r(slot, PCI_COMMAND, 2);
    uint32_t l, sz;
    uint64_t base, maxbase, mask, size;

    cfg_w(slot, PCI_COMMAND, 2, cmd & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY));
    l = cfg_r(slot, pos, 4);
    cfg_w(slot, pos, 4, ~0u);
    sz = cfg_r(slot, pos, 4);
    cfg_w(slot, pos, 4, l);
    cfg_w(slot, PCI_COMMAND, 2, cmd);

    if (sz == 0xFFFFFFFFu)
        sz = 0;
    if (!sz)
        return 0;
    if (l & PCI_BASE_ADDRESS_SPACE_IO) {
        base    = l & PCI_BASE_ADDRESS_IO_MASK;
        maxbase = sz & PCI_BASE_ADDRESS_IO_MASK;
        mask    = PCI_BASE_ADDRESS_IO_MASK & 0xFFFF;     /* IO_SPACE_LIMIT */
    } else {
        base    = l & PCI_BASE_ADDRESS_MEM_MASK;
        maxbase = sz & PCI_BASE_ADDRESS_MEM_MASK;
        mask    = (uint32_t)PCI_BASE_ADDRESS_MEM_MASK;
    }
    size = mask & maxbase;
    if (!size)
        return 0;
    size &= ~(size - 1);
    if (base == maxbase && ((base | (size - 1)) & mask) != mask)
        return 0;
    return size;
}

static void setup(void)
{
    test_vm_init();
    g_irq_log[0] = 0;
    CHECK_U64(pci_bus_init(&g_bus, &g_vm), VMM_OK, "pci_bus_init");
    CHECK_U64(pci_test_attach(&g_dev, &g_bus), VMM_OK, "pci_test_attach");
}

#define TEST_SLOT  1
#define MMIO_BASE  0xC0000000u
#define IO_BASE    0x1000u

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_conf1_address(void)
{
    T_CASE("CONFIG_ADDRESS：只认 0xCF8 的 dword 访问，bit 1:0 只读为 0");
    setup();

    /* pci_check_type1() 的原样序列 */
    out(0xCFB, 1, 0x01);
    out(0xCF8, 4, 0x80000000u);
    CHECK_U64(in(0xCF8, 4), 0x80000000u, "dword write must read back");

    out(0xCF8, 4, 0x80000803u);
    CHECK_U64(in(0xCF8, 4), 0x80000800u, "bit 1:0 are read-only zero");

    out(0xCFB, 1, 0x12);
    out(0xCF9, 1, 0x34);
    out(0xCFA, 2, 0x5678);
    CHECK_U64(in(0xCF8, 4), 0x80000800u,
              "byte/word writes to 0xCF8-0xCFB are not CONFIG_ADDRESS");
    CHECK_U64(in(0xCF9, 1), 0xFF, "byte read of 0xCF9 is plain I/O (nothing there)");
    CHECK_U64(in(0xCF8, 2), 0xFFFF, "word read of 0xCF8 is plain I/O");
}

static void case_conf1_data(void)
{
    T_CASE("CONFIG_DATA：字节/字选中 dword 的对应部分，未选中或越界读全 1");
    setup();

    CHECK_U64(cfg_r(0, PCI_VENDOR_ID, 4),
              (uint32_t)PCI_DEVICE_ID_HOST_BRIDGE << 16 | PCI_VENDOR_ID_MINIVMM,
              "host bridge vendor/device at 00:00.0");
    /* pci_sanity_check() 读 PCI_CLASS_DEVICE（0x0A）2 字节 */
    CHECK_U64(cfg_r(0, PCI_CLASS_DEVICE, 2), 0x0600, "host bridge class");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_DEVICE_ID, 2), PCI_DEVICE_ID_TEST, "test device id");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_CLASS_PROG + 2, 1), 0xFF, "test device base class");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_INTERRUPT_PIN, 1), 1, "INTA");

    CHECK_U64(cfg_r(2, PCI_VENDOR_ID, 4), 0xFFFFFFFFu, "empty slot: master abort");
    out(0xCF8, 4, 0x80000000u | 1u << 16);
    CHECK_U64(in(0xCFC, 4), 0xFFFFFFFFu, "bus 1 does not exist");
    out(0xCF8, 4, 0x80000000u | 1u << 8);
    CHECK_U64(in(0xCFC, 4), 0xFFFFFFFFu, "function 1 does not exist");
    out(0xCF8, 4, 0x00000000u);
    CHECK_U64(in(0xCFC, 4), 0xFFFFFFFFu, "enable bit clear: not a config cycle");

    out(0xCF8, 4, 0x80000000u);
    CHECK_U64(in(0xCFE, 4), 0xFFFFFFFFu, "dword at 0xCFE crosses CONFIG_DATA");
}

static void case_ecs_bits(void)
{
    T_CASE("CONFIG_ADDRESS 保留位（AMD ECS 的 bit 27:24）非 0 时不访问低 256 字节");
    setup();

    out(0xCF8, 4, 0x81000000u | (uint32_t)TEST_SLOT << 11 | PCI_COMMAND);
    CHECK_U64(in(0xCFC, 2), 0xFFFF, "extended register reads all ones");
    out(0xCFC, 2, 0);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_COMMAND, 2) & PCI_COMMAND_MEMORY,
              PCI_COMMAND_MEMORY,
              "a write to extended register 0x104 must not alias onto COMMAND");
}

static void case_readonly(void)
{
    T_CASE("只读字段：ID、class、header type、status、pin 写不进去");
    setup();

    cfg_w(TEST_SLOT, PCI_VENDOR_ID, 4, 0xDEADBEEFu);
    cfg_w(TEST_SLOT, PCI_CLASS_REVISION, 4, 0x12345678u);
    cfg_w(TEST_SLOT, PCI_HEADER_TYPE, 1, 0x80);
    cfg_w(TEST_SLOT, PCI_STATUS, 2, 0xFFFF);
    cfg_w(TEST_SLOT, PCI_INTERRUPT_PIN, 1, 4);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_VENDOR_ID, 4),
              (uint32_t)PCI_DEVICE_ID_TEST << 16 | PCI_VENDOR_ID_MINIVMM, "ids");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_CLASS_REVISION, 4), 0xFF000000u, "class/rev");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_HEADER_TYPE, 1), 0, "header type");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_STATUS, 2), 0, "status");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_INTERRUPT_PIN, 1), 1, "interrupt pin");

    CHECK_U64(cfg_r(TEST_SLOT, PCI_INTERRUPT_LINE, 1), 0xFF,
              "interrupt line starts as 0xFF (not wired to the 8259)");
    cfg_w(TEST_SLOT, PCI_INTERRUPT_LINE, 1, 11);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_INTERRUPT_LINE, 1), 11, "interrupt line is RW");
    cfg_w(TEST_SLOT, PCI_CACHE_LINE_SIZE, 1, 16);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_CACHE_LINE_SIZE, 1), 16, "cache line size is RW");
}

static void case_command(void)
{
    T_CASE("command：只有设备具备的功能位可写");
    setup();

    CHECK_U64(cfg_r(TEST_SLOT, PCI_COMMAND, 2),
              PCI_COMMAND_IO | PCI_COMMAND_MEMORY,
              "firmware enabled IO and memory decode");
    cfg_w(TEST_SLOT, PCI_COMMAND, 2, 0xFFFF);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_COMMAND, 2),
              PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE,
              "no bus master (no DMA), no SERR/parity");
    cfg_w(0, PCI_COMMAND, 2, 0xFFFF);
    CHECK_U64(cfg_r(0, PCI_COMMAND, 2), 0, "host bridge has no BARs: all RO 0");
}

static void case_bar_sizing(void)
{
    T_CASE("BAR 探测：按 Linux __pci_read_base 的序列推出的大小与类型");
    setup();

    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_0, 4), MMIO_BASE,
              "BAR0 pre-assigned at the bottom of the MMIO window");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_1, 4), IO_BASE | 1,
              "BAR1 pre-assigned at 0x1000, IO space bit set");

    CHECK_U64(linux_bar_size(TEST_SLOT, 0), PCI_TEST_MMIO_SIZE, "BAR0 size");
    CHECK_U64(linux_bar_size(TEST_SLOT, 1), PCI_TEST_IO_SIZE, "BAR1 size");
    CHECK_U64(linux_bar_size(TEST_SLOT, 2), 0, "BAR2 unimplemented");
    CHECK_U64(linux_bar_size(0, 0), 0, "host bridge has no BAR0");

    /* 写全 1 时读回的原始值：地址位只剩 size 以上的，类型位保留 */
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_0, 4, ~0u);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_0, 4), 0xFFFFF000u, "BAR0 all ones");
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_1, 4, ~0u);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_1, 4), 0x0000FFF1u,
              "BAR1 all ones: upper 16 bits RO 0 (64K port space), bit 0 = IO");
    cfg_w(TEST_SLOT, PCI_ROM_ADDRESS, 4, ~0u);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_ROM_ADDRESS, 4), 0, "no expansion ROM");

    /* 探测序列结束后 BAR 恢复原值、decode 恢复 */
    setup();
    linux_bar_size(TEST_SLOT, 0);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_0, 4), MMIO_BASE, "BAR0 restored");
    CHECK_U64(mmio_r(MMIO_BASE, 4), PCI_TEST_MAGIC, "BAR0 decodes again after sizing");
}

static void case_routing(void)
{
    T_CASE("BAR 路由：两个 BAR 落到同一组寄存器，各自报告 BAR 编号");
    setup();

    CHECK_U64(mmio_r(MMIO_BASE + PCI_TEST_REG_MAGIC, 4), PCI_TEST_MAGIC, "magic via MMIO");
    CHECK_U64(in(IO_BASE + PCI_TEST_REG_MAGIC, 4), PCI_TEST_MAGIC, "magic via IO");
    CHECK_U64(mmio_r(MMIO_BASE + PCI_TEST_REG_BAR, 4), 0, "MMIO access went through BAR0");
    CHECK_U64(in(IO_BASE + PCI_TEST_REG_BAR, 4), 1, "IO access went through BAR1");

    out(IO_BASE + PCI_TEST_REG_SCRATCH, 4, 0x12345678u);
    CHECK_U64(mmio_r(MMIO_BASE + PCI_TEST_REG_SCRATCH, 4), 0x12345678u,
              "scratch written via IO is visible via MMIO");
    mmio_w(MMIO_BASE + PCI_TEST_REG_SCRATCH + 1, 1, 0xAB);
    CHECK_U64(in(IO_BASE + PCI_TEST_REG_SCRATCH, 4), 0x1234AB78u,
              "byte write at offset 5 changes only that byte");
    mmio_w(MMIO_BASE + PCI_TEST_REG_MAGIC, 4, 0);
    CHECK_U64(mmio_r(MMIO_BASE, 1), 't', "magic is read-only; byte 0 is 't'");
    CHECK_U64(mmio_r(MMIO_BASE + 0x800, 4), 0, "unused offsets read 0");
    CHECK_U64(mmio_r(MMIO_BASE + PCI_TEST_MMIO_SIZE, 4), 0xFFFFFFFFu,
              "one past BAR0 is unhandled");
}

static void case_bar_move(void)
{
    T_CASE("BAR 搬家：guest 写 BAR 后旧地址不再响应、新地址响应");
    setup();

    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_0, 4, 0xC0100000u);
    CHECK_U64(mmio_r(0xC0100000u, 4), PCI_TEST_MAGIC, "new MMIO address decodes");
    CHECK_U64(mmio_r(MMIO_BASE, 4), 0xFFFFFFFFu, "old MMIO address is free");

    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_1, 4, 0x2000);
    CHECK_U64(in(0x2000, 4), PCI_TEST_MAGIC, "new IO address decodes");
    CHECK_U64(in(IO_BASE, 4), 0xFFFFFFFFu, "old IO address is free");

    /* 低位不可写：写一个没对齐的地址，BAR 自动对齐到 size */
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_0, 4, 0xC0200123u);
    CHECK_U64(cfg_r(TEST_SLOT, PCI_BASE_ADDRESS_0, 4), 0xC0200000u,
              "address bits below the BAR size are RO 0");
    CHECK_U64(mmio_r(0xC0200000u, 4), PCI_TEST_MAGIC, "aligned address decodes");

    /* 按字节写 BAR（setpci 之类的工具会这样做）：每一步都按当时的值重算 */
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_0 + 2, 1, 0x30);
    CHECK_U64(mmio_r(0xC0300000u, 4), PCI_TEST_MAGIC, "byte-wide BAR write moves too");

    /* exit 统计记在 BAR 的名字下，不随搬家丢失 */
    {
        int i, found = 0;

        for (i = 0; i < g_vm.nr_mmio_devs; i++)
            if (!strcmp(g_vm.mmio_devs[i].name, "pci-test.bar0")) {
                found = 1;
                CHECK_U64(g_vm.mmio_stats[i].reads, 3,
                          "three MMIO reads hit BAR0 at three addresses");
            }
        CHECK(found, "pci-test.bar0 is in the MMIO device table");
    }
}

static void case_decode(void)
{
    T_CASE("command decode 位：关掉后对应空间的 BAR 不响应，打开后恢复");
    setup();

    cfg_w(TEST_SLOT, PCI_COMMAND, 2, PCI_COMMAND_IO);
    CHECK_U64(mmio_r(MMIO_BASE, 4), 0xFFFFFFFFu, "MEM off: BAR0 silent");
    CHECK_U64(in(IO_BASE, 4), PCI_TEST_MAGIC, "IO still on");

    cfg_w(TEST_SLOT, PCI_COMMAND, 2, 0);
    CHECK_U64(in(IO_BASE, 4), 0xFFFFFFFFu, "IO off: BAR1 silent");

    /* decode 关着时改 BAR，打开时才在新地址出现 */
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_0, 4, 0xC0400000u);
    CHECK_U64(mmio_r(0xC0400000u, 4), 0xFFFFFFFFu, "still off after BAR write");
    cfg_w(TEST_SLOT, PCI_COMMAND, 2, PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
    CHECK_U64(mmio_r(0xC0400000u, 4), PCI_TEST_MAGIC, "on at the new address");
    CHECK_U64(in(IO_BASE, 4), PCI_TEST_MAGIC, "IO back");
}

static void case_static_wins(void)
{
    T_CASE("BAR 编到已注册设备的地址上：先注册的设备优先，guest 不能劫持它");
    setup();

    /* 把 IO BAR 编到 conf1 自己的端口上 */
    cfg_w(TEST_SLOT, PCI_BASE_ADDRESS_1, 4, 0xCF0);
    CHECK_U64(in(0xCF0, 4), PCI_TEST_MAGIC, "non-overlapping part decodes");
    out(0xCF8, 4, 0x80000000u);
    CHECK_U64(in(0xCF8, 4), 0x80000000u, "0xCF8 still belongs to conf1");
    CHECK_U64(in(0xCFC, 2), PCI_VENDOR_ID_MINIVMM, "0xCFC still belongs to conf1");
}

static int dummy_rw(void *o, uint64_t off, uint32_t size, void *data)
{
    (void)o; (void)off;
    memset(data, 0, size);
    return VMM_OK;
}

static void case_register_errors(void)
{
    static struct pci_device devs[PCI_MAX_SLOTS + 1];
    int i, r;

    T_CASE("注册：非法 BAR 大小、窗口耗尽、slot 耗尽都要报错");
    test_vm_init();
    CHECK_U64(pci_bus_init(&g_bus, &g_vm), VMM_OK, "pci_bus_init");

    memset(devs, 0, sizeof(devs));
    devs[0].name = "bad-io";
    devs[0].bars[0].type = PCI_BAR_IO;
    devs[0].bars[0].size = 512;
    devs[0].bars[0].read = dummy_rw;
    CHECK_U64(pci_register_device(&g_bus, &devs[0]), VMM_ERR_INVAL,
              "IO BAR larger than 256 bytes");
    devs[0].bars[0].size = 24;
    CHECK_U64(pci_register_device(&g_bus, &devs[0]), VMM_ERR_INVAL,
              "size not a power of two");
    CHECK(g_bus.devs[1] == NULL, "rejected device must not occupy a slot");

    /* 256 MiB 的 BAR：窗口 [0xC0000000, 0xFEC00000) 放得下 3 个 */
    test_vm_init();
    pci_bus_init(&g_bus, &g_vm);
    for (i = 0; i < 4; i++) {
        devs[i].name = "big";
        devs[i].bars[0].type = PCI_BAR_MEM32;
        devs[i].bars[0].size = 256u << 20;
        devs[i].bars[0].read = dummy_rw;
        r = pci_register_device(&g_bus, &devs[i]);
        CHECK_U64(r, i < 3 ? VMM_OK : VMM_ERR_NOMEM,
                  "256 MiB BAR #%d (window ends at 0xFEC00000)", i);
    }

    test_vm_init();
    pci_bus_init(&g_bus, &g_vm);
    memset(devs, 0, sizeof(devs));
    for (i = 1; i <= PCI_MAX_SLOTS; i++) {
        devs[i].name = "nobar";
        r = pci_register_device(&g_bus, &devs[i]);
        CHECK_U64(r, i < PCI_MAX_SLOTS ? VMM_OK : VMM_ERR_NOMEM,
                  "device #%d (slot 0 is the host bridge)", i);
    }
}

/* 共线的两个设备：slot 1 的 INTA（pci-test）和 slot 2 的 INTD 都接 GSI 17
 * （16 + ((slot + pin - 1) & 3)）；slot 3 的 INTA 接 GSI 19，用来确认
 * 别的线不受影响。 */
static struct pci_device g_peer, g_other;

static void setup_shared(void)
{
    setup();
    memset(&g_peer, 0, sizeof(g_peer));
    g_peer.name     = "peer";
    g_peer.intx_pin = 4;
    CHECK_U64(pci_register_device(&g_bus, &g_peer), VMM_OK, "register peer");
    memset(&g_other, 0, sizeof(g_other));
    g_other.name     = "other";
    g_other.intx_pin = 1;
    CHECK_U64(pci_register_device(&g_bus, &g_other), VMM_OK, "register other");
    CHECK_U64(pci_intx_gsi(g_dev.pci.slot, 1), 17, "pci-test INTA -> GSI 17");
    CHECK_U64(pci_intx_gsi(g_peer.slot, 4), 17, "peer INTD -> GSI 17");
    CHECK_U64(pci_intx_gsi(g_other.slot, 1), 19, "other INTA -> GSI 19");
}

#define IRQ_LOG(want, msg)  CHECK(!strcmp(g_irq_log, (want)), \
                                  "%s: KVM_IRQ_LINE log \"%s\", want \"%s\"", \
                                  (msg), g_irq_log, (want))

static uint32_t status_int(int slot)
{
    return cfg_r(slot, PCI_STATUS, 2) & PCI_STATUS_INTERRUPT;
}

static void case_intx_level(void)
{
    T_CASE("INTx 电平：拉高、撤销各发一次 KVM_IRQ_LINE，重复设置不重发");
    setup_shared();

    pci_set_irq(&g_dev.pci, true);
    IRQ_LOG("17=1", "assert");
    CHECK_U64(status_int(TEST_SLOT), PCI_STATUS_INTERRUPT, "status.INT set");
    pci_set_irq(&g_dev.pci, true);
    IRQ_LOG("17=1", "asserting again changes nothing");
    pci_set_irq(&g_dev.pci, false);
    IRQ_LOG("17=1 17=0", "deassert lowers the level-triggered pin");
    CHECK_U64(status_int(TEST_SLOT), 0, "status.INT clear");
    pci_set_irq(&g_dev.pci, false);
    IRQ_LOG("17=1 17=0", "deasserting again changes nothing");
}

static void case_intx_shared(void)
{
    T_CASE("INTx 共线：线电平是所有设备输出的或，一个撤销不能吞掉另一个");
    setup_shared();

    pci_set_irq(&g_dev.pci, true);
    pci_set_irq(&g_peer, true);
    IRQ_LOG("17=1", "second device on a high line: no new edge");
    pci_set_irq(&g_dev.pci, false);
    IRQ_LOG("17=1", "peer still requests: line stays high");
    CHECK_U64(status_int(TEST_SLOT), 0, "pci-test status.INT clear");
    CHECK_U64(status_int(g_peer.slot), PCI_STATUS_INTERRUPT, "peer status.INT set");
    pci_set_irq(&g_other, true);
    IRQ_LOG("17=1 19=1", "other line is independent");
    pci_set_irq(&g_peer, false);
    IRQ_LOG("17=1 19=1 17=0", "last requester gone: line low");
}

static void case_intx_disable(void)
{
    T_CASE("Interrupt Disable：屏蔽设备输出，status.INT 照样反映设备电平");
    setup_shared();

    pci_set_irq(&g_dev.pci, true);
    cfg_w(TEST_SLOT, PCI_COMMAND, 2,
          PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE);
    IRQ_LOG("17=1 17=0", "setting INTx Disable drops a pending interrupt");
    CHECK_U64(status_int(TEST_SLOT), PCI_STATUS_INTERRUPT,
              "status.INT still reflects the device while masked");
    cfg_w(TEST_SLOT, PCI_COMMAND, 2, PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
    IRQ_LOG("17=1 17=0 17=1", "clearing INTx Disable re-asserts the line");

    cfg_w(TEST_SLOT, PCI_COMMAND, 2,
          PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE);
    pci_set_irq(&g_dev.pci, false);
    pci_set_irq(&g_dev.pci, true);
    IRQ_LOG("17=1 17=0 17=1 17=0", "requests while masked stay off the line");

    /* 被屏蔽的设备不能把共线设备的中断压下去 */
    pci_set_irq(&g_peer, true);
    IRQ_LOG("17=1 17=0 17=1 17=0 17=1", "unmasked peer still drives the line");

    /* 字节写 command 的高字节（bit 10 在第二个字节）也要生效 */
    pci_set_irq(&g_peer, false);
    g_irq_log[0] = 0;
    cfg_w(TEST_SLOT, PCI_COMMAND + 1, 1, 0);
    IRQ_LOG("17=1", "byte write to COMMAND[15:8] clears INTx Disable");
}

static void case_bus_master(void)
{
    static const uint8_t pattern[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    struct pci_device dma;
    uint8_t buf[4];
    void *hva;
    size_t run;
    int slot;

    T_CASE("Bus Master：有 DMA 能力的设备该位可写、默认关闭，关闭时 DMA 被拒");
    setup();
    memset(&dma, 0, sizeof(dma));
    dma.name       = "dma";
    dma.bus_master = true;
    CHECK_U64(pci_register_device(&g_bus, &dma), VMM_OK, "register dma device");
    slot = dma.slot;

    CHECK_U64(cfg_r(slot, PCI_COMMAND, 2) & PCI_COMMAND_MASTER, 0,
              "bus master off until the driver calls pci_set_master");
    memset(g_ram, 0, sizeof(g_ram));
    CHECK_U64(pci_dma_write(&dma, 0x100, pattern, 4), VMM_ERR_GUEST,
              "DMA write refused with bus master off");
    CHECK_U64(g_ram[0x100], 0, "refused write left guest memory untouched");
    memset(buf, 0x55, sizeof(buf));
    CHECK_U64(pci_dma_read(&dma, 0x100, buf, 4), VMM_ERR_GUEST,
              "DMA read refused with bus master off");
    CHECK_U64(buf[0], 0x55, "refused read left the buffer untouched");

    cfg_w(slot, PCI_COMMAND, 2, PCI_COMMAND_MASTER);
    CHECK_U64(cfg_r(slot, PCI_COMMAND, 2), PCI_COMMAND_MASTER, "bus master is RW");
    CHECK_U64(pci_dma_write(&dma, 0x100, pattern, 4), VMM_OK, "DMA write allowed");
    CHECK_U64(pci_dma_read(&dma, 0x100, buf, 4), VMM_OK, "DMA read allowed");
    CHECK(!memcmp(buf, pattern, 4), "DMA round trip");
    CHECK_U64(pci_dma_read(&dma, sizeof(g_ram) - 2, buf, 4), VMM_ERR_GUEST,
              "out-of-range DMA still fails in the memory layer");
    hva = NULL;
    CHECK_U64(pci_dma_map(&dma, 0x100, 4, true, &hva, &run), VMM_OK, "DMA map allowed");
    CHECK_U64(run, 4, "all of it");
    CHECK(hva == (void *)(g_ram + 0x100), "map points at the guest page");
    hva = &dma;
    CHECK_U64(pci_dma_map(&dma, sizeof(g_ram) - 2, 4, true, &hva, &run), VMM_ERR_GUEST,
              "out-of-range map fails in the memory layer");
    CHECK(hva == (void *)&dma, "failed map leaves *hva untouched");

    cfg_w(slot, PCI_COMMAND, 2, 0);
    CHECK_U64(pci_dma_read(&dma, 0x100, buf, 4), VMM_ERR_GUEST,
              "turning bus master off stops DMA again");
    CHECK_U64(pci_dma_map(&dma, 0x100, 4, true, &hva, &run), VMM_ERR_GUEST,
              "map refused with bus master off");
    CHECK(hva == (void *)&dma, "refused map leaves *hva untouched");
}

/* ---- IOMMU ---- */

/* 每页映射到 g_ram 里的另一页，页的次序是反的；第 3 页只读，第 4 页映射到 RAM 之外，再往后没有映
 * 射。calls 记下每次被问到什么 */
static char g_iommu_calls[512];

static bool fake_translate(struct pci_iommu *m, uint16_t bdf, uint64_t addr, uint64_t len,
                           bool write, uint64_t *gpa, uint64_t *run)
{
    uint64_t page = addr >> 12, off = addr & 0xFFF;
    size_t n = strlen(g_iommu_calls);

    (void)m;
    snprintf(g_iommu_calls + n, sizeof(g_iommu_calls) - n, "%x:%c%llx+%llx ", bdf,
             write ? 'w' : 'r', (unsigned long long)addr, (unsigned long long)len);
    if (page > 4 || (page == 3 && write))
        return false;
    *gpa = page == 4 ? sizeof(g_ram) + off : ((3 - page) << 12) + off;
    *run = len < 0x1000 - off ? len : 0x1000 - off;
    return true;
}

#define CALLS(want) do {                                                              \
        CHECK(!strcmp(g_iommu_calls, want), "translations: %s", g_iommu_calls);       \
        g_iommu_calls[0] = 0;                                                         \
    } while (0)

static void case_iommu(void)
{
    static uint8_t data[0x2000], back[0x2000];
    struct pci_iommu iommu = { fake_translate }, other = { fake_translate };
    struct pci_device dma;
    char want[80];
    unsigned i, id;
    size_t run = 77;
    void *hva;

    T_CASE("IOMMU：DMA 的每一段先翻译，设备号是 BDF");
    setup();
    memset(&dma, 0, sizeof(dma));
    dma.name       = "dma";
    dma.bus_master = true;
    CHECK_U64(pci_register_device(&g_bus, &dma), VMM_OK, "register");
    CHECK_U64(pci_set_iommu(&g_bus, &iommu), VMM_OK, "set the IOMMU");
    CHECK(pci_set_iommu(&g_bus, &other) != VMM_OK, "a second IOMMU is accepted");
    CHECK(g_bus.iommu == &iommu, "the first one stays");
    id = (unsigned)dma.slot << 3;
    CHECK_U64(pci_bdf(&dma), id, "BDF");
    CHECK(pci_find_device(&g_bus, (uint16_t)id) == &dma, "found by its BDF");
    CHECK(!pci_find_device(&g_bus, (uint16_t)(id + 1)), "function 1");
    CHECK(!pci_find_device(&g_bus, (uint16_t)(id + 0x100)), "bus 1");
    CHECK_U64(pci_dma_write(&dma, 0x100, data, 4), VMM_ERR_GUEST, "bus master is off");
    CALLS("");

    cfg_w(dma.slot, PCI_COMMAND, 2, PCI_COMMAND_MASTER);
    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + (i >> 8));
    memset(g_ram, 0, 0x4000);
    CHECK_U64(pci_dma_write(&dma, 0x800, data, 0x2000), VMM_OK, "write over three pages");
    snprintf(want, sizeof(want), "%x:w800+2000 %x:w1000+1800 %x:w2000+800 ", id, id, id);
    CALLS(want);
    CHECK(!memcmp(g_ram + 0x3800, data, 0x800), "first part");
    CHECK(!memcmp(g_ram + 0x2000, data + 0x800, 0x1000), "second part");
    CHECK(!memcmp(g_ram + 0x1000, data + 0x1800, 0x800), "third part");
    CHECK_U64(pci_dma_read(&dma, 0x800, back, 0x2000), VMM_OK, "read it back");
    CHECK(!memcmp(back, data, sizeof(back)), "the same bytes");
    g_iommu_calls[0] = 0;

    T_CASE("IOMMU 拒绝或者翻译到 RAM 之外：DMA 失败");
    CHECK_U64(pci_dma_read(&dma, 0x3000, back, 4), VMM_OK, "a read only page can be read");
    CHECK_U64(pci_dma_write(&dma, 0x3000, data, 4), VMM_ERR_GUEST, "but not written");
    CHECK_U64(pci_dma_write(&dma, 0x2FF0, data, 0x20), VMM_ERR_GUEST, "nor the end of a write");
    CHECK_U64(pci_dma_read(&dma, 0x4000, back, 4), VMM_ERR_GUEST, "mapped to no RAM");
    CHECK_U64(pci_dma_write(&dma, 0x4000, data, 4), VMM_ERR_GUEST, "write to no RAM");
    CHECK_U64(pci_dma_read(&dma, 0x5000, back, 4), VMM_ERR_GUEST, "not mapped");

    T_CASE("映射成指针：只到 GPA 连续的地方为止");
    CHECK_U64(pci_dma_map(&dma, 0xF00, 0x800, true, &hva, &run), VMM_OK, "map");
    CHECK(hva == (void *)(g_ram + 0x3F00), "pointer");
    CHECK_U64(run, 0x100, "up to the end of the page");
    hva = &dma;
    CHECK_U64(pci_dma_map(&dma, 0x3000, 4, true, &hva, &run), VMM_ERR_GUEST, "read only");
    CHECK_U64(pci_dma_map(&dma, 0x4000, 4, false, &hva, &run), VMM_ERR_GUEST, "no RAM");
    CHECK(hva == (void *)&dma && run == 0x100, "a failed map changes nothing");
    CHECK_U64(pci_dma_map(&dma, 0x3000, 4, false, &hva, &run), VMM_OK, "to read from it");
}

/* ---- MSI ---- */

static struct pci_device g_msi;

#define CAP     0x40    /* 只有 MSI 的设备，MSI 是第一项 */
#define MSI_LOG(want, msg)  CHECK(!strcmp(g_msi_log, (want)), \
                                  "%s: KVM_SIGNAL_MSI log \"%s\", want \"%s\"", \
                                  (msg), g_msi_log, (want))

/* 一个带 MSI 和 INTA 的设备，放在 pci-test 后面的 slot 2（INTA -> GSI 18） */
static void setup_msi(void)
{
    setup();
    memset(&g_msi, 0, sizeof(g_msi));
    g_msi.name     = "msi";
    g_msi.intx_pin = 1;
    g_msi.msi      = true;
    CHECK_U64(pci_register_device(&g_bus, &g_msi), VMM_OK, "register msi device");
    CHECK_U64(g_msi.slot, 2, "msi device in slot 2");
    g_msi_log[0] = 0;
    g_msi_ret = VMM_OK;
    g_drop_logs = 0;
}

/* Linux 的 pci_find_capability：从 0x34 出发沿 next 指针找 ID，低两位屏蔽 */
static int find_cap(int slot, int id)
{
    int pos, ttl = 48;

    if (!(cfg_r(slot, PCI_STATUS, 2) & PCI_STATUS_CAP_LIST))
        return 0;
    pos = cfg_r(slot, PCI_CAPABILITY_LIST, 1);
    while (ttl-- && pos >= 0x40) {
        pos &= ~3;
        if (cfg_r(slot, pos + PCI_CAP_LIST_ID, 1) == (uint32_t)id)
            return pos;
        pos = cfg_r(slot, pos + PCI_CAP_LIST_NEXT, 1);
    }
    return 0;
}

/* 驱动的做法：写地址、高地址、数据，打开 Bus Master，最后置 MSI Enable */
static void msi_program(uint32_t lo, uint32_t hi, uint32_t data)
{
    cfg_w(2, CAP + PCI_MSI_ADDRESS_LO, 4, lo);
    cfg_w(2, CAP + PCI_MSI_ADDRESS_HI, 4, hi);
    cfg_w(2, CAP + PCI_MSI_DATA_64, 2, data);
    cfg_w(2, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
}

static void case_msi_cap(void)
{
    T_CASE("MSI capability：链表、布局、只读位和可写位（PCI 3.0 第 6.7、6.8.1 节）");
    setup_msi();

    CHECK_U64(find_cap(TEST_SLOT, PCI_CAP_ID_MSI), 0, "device without msi has no capability list");
    CHECK_U64(cfg_r(TEST_SLOT, PCI_CAPABILITY_LIST, 1), 0, "and a zero capability pointer");
    CHECK_U64(find_cap(2, PCI_CAP_ID_MSI), CAP, "Linux walk finds MSI at 0x40");
    CHECK_U64(cfg_r(2, CAP + PCI_CAP_LIST_NEXT, 1), 0, "MSI is the last capability");
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_FLAGS, 2), PCI_MSI_FLAGS_64BIT,
              "control after reset: 64-bit, one vector, no masking, disabled");
    CHECK(!pci_msi_enabled(&g_msi), "MSI disabled after reset");

    cfg_w(2, PCI_CAPABILITY_LIST, 1, 0x80);
    cfg_w(2, CAP, 2, 0xFFFF);
    CHECK_U64(cfg_r(2, PCI_CAPABILITY_LIST, 1), CAP, "capability pointer is read-only");
    CHECK_U64(cfg_r(2, CAP, 2), PCI_CAP_ID_MSI, "ID and next pointer are read-only");

    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, 0xFFFF);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_FLAGS, 2),
              PCI_MSI_FLAGS_64BIT | PCI_MSI_FLAGS_QSIZE | PCI_MSI_FLAGS_ENABLE,
              "only MSI Enable and Multiple Message Enable are writable");
    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, 0);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_FLAGS, 2), PCI_MSI_FLAGS_64BIT, "and they clear again");

    cfg_w(2, CAP + PCI_MSI_ADDRESS_LO, 4, 0xFFFFFFFFu);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_ADDRESS_LO, 4), 0xFFFFFFFCu, "address bits 1:0 read as 0");
    cfg_w(2, CAP + PCI_MSI_ADDRESS_HI, 4, 0xFFFFFFFFu);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_ADDRESS_HI, 4), 0xFFFFFFFFu, "upper address is RW");
    cfg_w(2, CAP + PCI_MSI_DATA_64, 4, 0xFFFFFFFFu);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_DATA_64, 4), 0xFFFF,
              "data is 16 bits at +0xC, the next two bytes are reserved");
    cfg_w(2, CAP + PCI_MSI_DATA_64 + 4, 4, 0xFFFFFFFFu);
    CHECK_U64(cfg_r(2, CAP + PCI_MSI_DATA_64 + 4, 4), 0,
              "no mask/pending registers after the data (no per-vector masking)");

    cfg_w(2, PCI_COMMAND, 2, 0xFFFF);
    CHECK_U64(cfg_r(2, PCI_COMMAND, 2) & PCI_COMMAND_MASTER, PCI_COMMAND_MASTER,
              "sending MSI makes Bus Master writable even without DMA");
}

static void case_msi_intx(void)
{
    T_CASE("MSI Enable 与 INTx 互斥：打开时撤下线上的请求，关掉时挂着的请求回到线上");
    setup_msi();

    pci_set_irq(&g_msi, true);
    IRQ_LOG("18=1", "INTx before MSI");
    msi_program(0xFEE01004u, 0, 0x21);
    CHECK(pci_msi_enabled(&g_msi), "MSI enabled");
    IRQ_LOG("18=1 18=0", "enabling MSI takes the request off the INTx line");
    CHECK_U64(status_int(2), PCI_STATUS_INTERRUPT, "status.INT still follows the device");
    pci_set_irq(&g_msi, false);
    pci_set_irq(&g_msi, true);
    IRQ_LOG("18=1 18=0", "level changes while MSI is on stay off the line");
    MSI_LOG("", "pci_set_irq alone never sends a message");

    cfg_w(2, CAP + PCI_MSI_FLAGS, 1, 0);
    CHECK(!pci_msi_enabled(&g_msi), "byte write clears MSI Enable");
    IRQ_LOG("18=1 18=0 18=1", "disabling MSI puts the pending request back on INTx");
    pci_set_irq(&g_msi, false);
    IRQ_LOG("18=1 18=0 18=1 18=0", "and INTx works as before");

    /* MSI 打开时撤下的是这个设备的输出，共线的别的设备照样能拉线 */
    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
    pci_set_irq(&g_msi, true);
    g_irq_log[0] = 0;
    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, 0);
    IRQ_LOG("18=1", "16-bit write clearing MSI Enable");
}

static void case_msi_send(void)
{
    T_CASE("发消息：64 位地址拼接、数据只取 16 位、Bus Master 关着不发");
    setup_msi();

    msi_program(0xFEE01004u, 0, 0x21);
    cfg_w(2, CAP + PCI_MSI_DATA_64, 4, 0xABCD0021u);
    pci_msi_notify(&g_msi);
    MSI_LOG("fee01004:21", "one message with the programmed address and 16-bit data");
    CHECK_U64(g_msi.msi_sent, 1, "counted as sent");
    pci_msi_notify(&g_msi);
    MSI_LOG("fee01004:21 fee01004:21", "each notify is one message");

    /* KVM 不看高地址；高地址非 0 的消息在真实机器上是一次普通内存写 */
    cfg_w(2, CAP + PCI_MSI_ADDRESS_HI, 4, 1);
    pci_msi_notify(&g_msi);
    MSI_LOG("fee01004:21 fee01004:21", "upper address set: not sent");
    CHECK(strstr(g_last_log, "pci 00:02.0 msi: MSI address 0x1fee01004 data 0x0021 not delivered: "
                 "address is outside the interrupt window") != NULL,
          "diagnostic shows the 64-bit address: %s", g_last_log);
    cfg_w(2, CAP + PCI_MSI_ADDRESS_HI, 4, 0);

    cfg_w(2, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
    pci_msi_notify(&g_msi);
    MSI_LOG("fee01004:21 fee01004:21", "bus master off: not sent");
    CHECK(strstr(g_last_log, "not delivered: bus master disabled") != NULL,
          "diagnostic names bus master: %s", g_last_log);
    CHECK_U64(g_msi.msi_dropped, 2, "two dropped");

    cfg_w(2, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    cfg_w(2, CAP + PCI_MSI_FLAGS, 2, 0);
    pci_msi_notify(&g_msi);
    MSI_LOG("fee01004:21 fee01004:21", "MSI disabled: notify is a device-model bug, not sent");
    CHECK(strstr(g_last_log, "pci_msi_notify with MSI disabled") != NULL,
          "bug is logged: %s", g_last_log);
}

/* 改写数据后发一条，返回是否交给了 KVM */
static bool send_with(uint32_t lo, uint32_t data)
{
    size_t n = strlen(g_msi_log);

    cfg_w(2, CAP + PCI_MSI_ADDRESS_LO, 4, lo);
    cfg_w(2, CAP + PCI_MSI_DATA_64, 2, data);
    pci_msi_notify(&g_msi);
    return strlen(g_msi_log) != n;
}

static void case_msi_invalid(void)
{
    unsigned i;

    T_CASE("非法消息：不在中断窗口、保留投递模式、异常向量，报原因不投递");
    setup_msi();
    msi_program(0xFEE01004u, 0, 0x21);

    CHECK(!send_with(0xFED01004u, 0x21), "address 0xfed01004 is not an interrupt");
    CHECK(strstr(g_last_log, "outside the interrupt window") != NULL, "%s", g_last_log);
    CHECK(!send_with(0xFEE01004u, 0x0321), "delivery mode 011 is reserved");
    CHECK(strstr(g_last_log, "reserved delivery mode") != NULL, "%s", g_last_log);
    CHECK(!send_with(0xFEE01004u, 0x0621), "delivery mode 110 is reserved");
    CHECK(!send_with(0xFEE01004u, 0x000F), "fixed vector 0x0f is an exception vector");
    CHECK(strstr(g_last_log, "vector outside 0x10-0xfe") != NULL, "%s", g_last_log);
    CHECK(!send_with(0xFEE01004u, 0x01FF), "lowest-priority vector 0xff is out of range");
    CHECK_U64(g_drop_logs, 5, "every new bad message is logged at once");

    CHECK(send_with(0xFEE01004u, 0x0010), "vector 0x10 is the lowest legal one");
    CHECK(send_with(0xFEE01004u, 0x00FE), "vector 0xfe is the highest legal one");
    CHECK(send_with(0xFEE01004u, 0x0405), "NMI ignores the vector field");
    CHECK(send_with(0xFEEFFFFCu, 0x8021), "reserved address bits, RH/DM and level trigger pass to KVM");

    /* KVM 没有 vCPU 收下：原因来自 irqchip 层 */
    g_msi_ret = VMM_ERR_GUEST;
    g_msi_why = "no LAPIC matches the destination";
    g_drop_logs = 0;
    for (i = 0; i < 5; i++)
        send_with(0xFEE00004u, 0x21);
    CHECK(strstr(g_last_log, "MSI address 0xfee00004 data 0x0021 not delivered: "
                 "no LAPIC matches the destination (4 with this address/data") != NULL,
          "KVM reason with the run count: %s", g_last_log);
    CHECK_U64(g_drop_logs, 3, "same message repeated: logged at the 1st, 2nd and 4th drop");
    send_with(0xFEE00004u, 0x22);
    CHECK_U64(g_drop_logs, 4, "a different bad message is logged at once");
    CHECK(strstr(g_last_log, "(1 with this address/data, 11 in total)") != NULL,
          "run restarts, the total also counts the 5 format errors above: %s", g_last_log);
    g_msi_ret = VMM_OK;
    CHECK(send_with(0xFEE01004u, 0x21), "delivered again once the guest fixes it");
    g_msi_ret = VMM_ERR_GUEST;
    g_drop_logs = 0;
    send_with(0xFEE00004u, 0x22);
    CHECK_U64(g_drop_logs, 1, "a success in between restarts the run");
    g_msi_ret = VMM_OK;
}

/* ---- MSI-X ---- */

static struct pci_device g_mx;

#define MX_SLOT    2
#define MX_BAR     2
#define MX_N       4

/* 一个带 MSI、MSI-X（4 项，放在 BAR2）和 INTA 的设备，slot 2（INTA -> GSI 18）。
 * BAR0 是一个普通的 MMIO BAR，证明核心只拿走声明的那一个。 */
/* irqfd 为真时设备声明 msix_irqfd，并假装 VM 有内核 irqchip（vm->gsi 非空） */
static void setup_msix_dev(bool irqfd)
{
    static struct gsi_router fake_router;   /* 只当“有 irqchip”的标记，桩不读它 */

    setup();
    memset(&g_mx, 0, sizeof(g_mx));
    if (irqfd)
        g_vm.gsi = &fake_router;
    g_mx.msix_irqfd   = irqfd;
    g_route_log[0] = 0;
    g_next_gsi = 24;
    g_irqfd_ret = VMM_OK;
    g_mx.name         = "mx";
    g_mx.intx_pin     = 1;
    g_mx.msi          = true;
    g_mx.msix_vectors = MX_N;
    g_mx.msix_bar     = MX_BAR;
    g_mx.bars[0].type = PCI_BAR_MEM32;
    g_mx.bars[0].size = 0x1000;
    CHECK_U64(pci_register_device(&g_bus, &g_mx), VMM_OK, "register msix device");
    CHECK_U64(g_mx.slot, MX_SLOT, "msix device in slot 2");
    g_msi_log[0] = 0;
    g_msi_ret = VMM_OK;
    g_drop_logs = 0;
    g_last_log[0] = 0;
}

static void setup_msix(void)
{
    setup_msix_dev(false);
}

static uint64_t mx_bar(void)
{
    return cfg_r(MX_SLOT, PCI_BASE_ADDRESS_0 + 4 * MX_BAR, 4) & PCI_BASE_ADDRESS_MEM_MASK;
}

static uint32_t tbl_r(unsigned n, unsigned field)
{
    return mmio_r(mx_bar() + PCI_MSIX_BAR_TABLE + n * PCI_MSIX_ENTRY_SIZE + field, 4);
}

static void tbl_w(unsigned n, unsigned field, uint32_t v)
{
    mmio_w(mx_bar() + PCI_MSIX_BAR_TABLE + n * PCI_MSIX_ENTRY_SIZE + field, 4, v);
}

static uint64_t mmio_r64(uint64_t a)
{
    uint64_t v = 0;

    io_bus_dispatch_mmio(&g_vcpu, a, false, 8, (uint8_t *)&v);
    return v;
}

static void mmio_w64(uint64_t a, uint64_t v)
{
    io_bus_dispatch_mmio(&g_vcpu, a, true, 8, (uint8_t *)&v);
}

static uint64_t pba(void)
{
    return mmio_r64(mx_bar() + PCI_MSIX_BAR_PBA);
}

static void mx_ctrl(uint16_t v)
{
    cfg_w(MX_SLOT, g_mx.msix_cap + PCI_MSIX_FLAGS, 2, (uint32_t)(MX_N - 1) | v);
}

/* Linux msix_capability_init 的次序：先带 Function Mask 打开 Enable，
 * 填表项（每项地址 0xFEE0100n、数据 0x40 + n），打开 Bus Master，最后清
 * Function Mask。表项各自的 Mask 位还是复位值 1。 */
static void msix_program(void)
{
    unsigned n;

    mx_ctrl(PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    for (n = 0; n < MX_N; n++) {
        tbl_w(n, PCI_MSIX_ENTRY_LOWER_ADDR, 0xFEE01000u + 4 * n);
        tbl_w(n, PCI_MSIX_ENTRY_UPPER_ADDR, 0);
        tbl_w(n, PCI_MSIX_ENTRY_DATA, 0x40 + n);
    }
    cfg_w(MX_SLOT, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
}

static void unmask(unsigned n)
{
    tbl_w(n, PCI_MSIX_ENTRY_VECTOR_CTRL, 0);
}

static void mask(unsigned n)
{
    tbl_w(n, PCI_MSIX_ENTRY_VECTOR_CTRL, PCI_MSIX_ENTRY_CTRL_MASKBIT);
}

static void case_msix_cap(void)
{
    struct pci_device bad;
    uint32_t t, p;

    T_CASE("MSI-X capability：链表、Table Size、BIR 与偏移、只读位（PCI 3.0 第 6.8.2.1 至 6.8.2.5 节）");
    setup_msix();

    CHECK_U64(find_cap(MX_SLOT, PCI_CAP_ID_MSI), 0x40, "MSI first, at 0x40");
    CHECK_U64(find_cap(MX_SLOT, PCI_CAP_ID_MSIX), 0x50, "MSI-X after the 0x0E-byte MSI, DWORD aligned");
    CHECK_U64(g_mx.msix_cap, 0x50, "core records the offset");
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_CAP_LIST_NEXT, 1), 0, "MSI-X is the last capability");
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_MSIX_FLAGS, 2), MX_N - 1,
              "control after reset: table size N-1, disabled, not function-masked");
    CHECK(!pci_msix_enabled(&g_mx), "MSI-X disabled after reset");

    t = cfg_r(MX_SLOT, 0x50 + PCI_MSIX_TABLE, 4);
    p = cfg_r(MX_SLOT, 0x50 + PCI_MSIX_PBA, 4);
    CHECK_U64(t & PCI_MSIX_TABLE_BIR, MX_BAR, "table BIR");
    CHECK_U64(t & PCI_MSIX_TABLE_OFFSET, PCI_MSIX_BAR_TABLE, "table offset");
    CHECK_U64(p & PCI_MSIX_PBA_BIR, MX_BAR, "PBA BIR");
    CHECK_U64(p & PCI_MSIX_PBA_OFFSET, PCI_MSIX_BAR_PBA, "PBA offset");
    cfg_w(MX_SLOT, 0x50 + PCI_MSIX_TABLE, 4, 0xFFFFFFFFu);
    cfg_w(MX_SLOT, 0x50 + PCI_MSIX_PBA, 4, 0);
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_MSIX_TABLE, 4), t, "table offset/BIR is read-only");
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_MSIX_PBA, 4), p, "PBA offset/BIR is read-only");

    cfg_w(MX_SLOT, 0x50 + PCI_MSIX_FLAGS, 2, 0xFFFF);
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_MSIX_FLAGS, 2),
              PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL | (MX_N - 1),
              "only Enable and Function Mask are writable, bits 13:11 reserved");
    cfg_w(MX_SLOT, 0x50 + PCI_MSIX_FLAGS, 2, 0);
    CHECK_U64(cfg_r(MX_SLOT, 0x50 + PCI_MSIX_FLAGS, 2), MX_N - 1, "and they clear again");

    CHECK_U64(linux_bar_size(MX_SLOT, MX_BAR), PCI_MSIX_BAR_SIZE, "MSI-X BAR sized by the core");
    CHECK_U64(linux_bar_size(MX_SLOT, 0), 0x1000, "the device's own BAR0 untouched");
    cfg_w(MX_SLOT, PCI_COMMAND, 2, 0xFFFF);
    CHECK_U64(cfg_r(MX_SLOT, PCI_COMMAND, 2) & PCI_COMMAND_MASTER, PCI_COMMAND_MASTER,
              "MSI-X makes Bus Master writable");

    /* 设备的声明有错时注册失败，不悄悄改别的 BAR */
    setup();
    memset(&bad, 0, sizeof(bad));
    bad.name = "bad";
    bad.msix_vectors = 1;
    bad.msix_bar = 0;
    bad.bars[0].type = PCI_BAR_MEM32;
    bad.bars[0].size = 0x1000;
    CHECK_U64(pci_register_device(&g_bus, &bad), VMM_ERR_INVAL, "MSI-X BAR already used by the device");
    CHECK(strstr(g_last_log, "BAR0 is in use") != NULL, "%s", g_last_log);
    memset(&bad, 0, sizeof(bad));
    bad.name = "bad";
    bad.msix_vectors = PCI_MSIX_MAX_VECTORS + 1;
    CHECK_U64(pci_register_device(&g_bus, &bad), VMM_ERR_INVAL, "more entries than the core supports");
}

static void case_msix_table(void)
{
    uint64_t base;
    unsigned n;

    T_CASE("MSI-X table 与 PBA：复位值、读写属性、访问宽度（第 6.8.2 节及实现注记）");
    setup_msix();
    base = mx_bar();

    for (n = 0; n < MX_N; n++) {
        CHECK_U64(tbl_r(n, PCI_MSIX_ENTRY_LOWER_ADDR), 0, "entry %u address resets to 0", n);
        CHECK_U64(tbl_r(n, PCI_MSIX_ENTRY_DATA), 0, "entry %u data resets to 0", n);
        CHECK_U64(tbl_r(n, PCI_MSIX_ENTRY_VECTOR_CTRL), PCI_MSIX_ENTRY_CTRL_MASKBIT,
                  "entry %u is masked after reset", n);
    }
    CHECK_U64(pba(), 0, "no pending bits after reset");

    tbl_w(1, PCI_MSIX_ENTRY_LOWER_ADDR, 0xFFFFFFFFu);
    CHECK_U64(tbl_r(1, PCI_MSIX_ENTRY_LOWER_ADDR), 0xFFFFFFFCu, "address bits 1:0 read as 0");
    tbl_w(1, PCI_MSIX_ENTRY_UPPER_ADDR, 0x89ABCDEFu);
    CHECK_U64(tbl_r(1, PCI_MSIX_ENTRY_UPPER_ADDR), 0x89ABCDEFu, "upper address is RW");
    tbl_w(1, PCI_MSIX_ENTRY_DATA, 0xDEADBEEFu);
    CHECK_U64(tbl_r(1, PCI_MSIX_ENTRY_DATA), 0xDEADBEEFu, "data is a full 32 bits");
    tbl_w(1, PCI_MSIX_ENTRY_VECTOR_CTRL, 0xFFFFFFFEu);
    CHECK_U64(tbl_r(1, PCI_MSIX_ENTRY_VECTOR_CTRL), 0, "only the Mask bit is writable");
    CHECK_U64(tbl_r(0, PCI_MSIX_ENTRY_DATA), 0, "neighbour entry untouched");

    mmio_w64(base + 2 * PCI_MSIX_ENTRY_SIZE, 0x00000001FEE02008ULL);
    CHECK_U64(tbl_r(2, PCI_MSIX_ENTRY_LOWER_ADDR), 0xFEE02008u, "QWORD write: address");
    CHECK_U64(tbl_r(2, PCI_MSIX_ENTRY_UPPER_ADDR), 1, "QWORD write: upper address");
    mmio_w64(base + 2 * PCI_MSIX_ENTRY_SIZE + PCI_MSIX_ENTRY_DATA, 0x0000000100000055ULL);
    CHECK_U64(tbl_r(2, PCI_MSIX_ENTRY_DATA), 0x55, "QWORD write: data");
    CHECK_U64(tbl_r(2, PCI_MSIX_ENTRY_VECTOR_CTRL), 1, "QWORD write: vector control");
    CHECK_U64(mmio_r64(base + 2 * PCI_MSIX_ENTRY_SIZE), 0x00000001FEE02008ULL, "QWORD read");

    g_last_log[0] = 0;
    CHECK_U64(mmio_r(base + 2 * PCI_MSIX_ENTRY_SIZE, 2), 0xFFFF, "2-byte read returns all ones");
    CHECK(strstr(g_last_log, "2-byte MSI-X read at BAR2+0x020 returns all ones") != NULL,
          "bad access is logged: %s", g_last_log);
    g_last_log[0] = 0;
    mmio_w(base + 2 * PCI_MSIX_ENTRY_SIZE + 1, 4, 0);
    CHECK_U64(tbl_r(2, PCI_MSIX_ENTRY_LOWER_ADDR), 0xFEE02008u, "unaligned write dropped");
    CHECK_U64(g_last_log[0], 0, "logged only once");
    CHECK_U64(mmio_r64(base + 4), ~0ULL, "QWORD read not QWORD-aligned returns all ones");

    mmio_w64(base + PCI_MSIX_BAR_PBA, ~0ULL);
    CHECK_U64(pba(), 0, "PBA is read-only");
    CHECK_U64(mmio_r(base + PCI_MSIX_BAR_TABLE + MX_N * PCI_MSIX_ENTRY_SIZE, 4), 0,
              "past the last entry reads 0");
    mmio_w(base + PCI_MSIX_BAR_TABLE + MX_N * PCI_MSIX_ENTRY_SIZE + 0xC, 4, 0);
    CHECK_U64(mmio_r(base + PCI_MSIX_BAR_SIZE - 4, 4), 0, "end of the BAR reads 0");
}

static void case_msix_send(void)
{
    T_CASE("MSI-X 发消息：每项用自己的地址和完整 32 位数据，屏蔽时置 pending");
    setup_msix();
    msix_program();
    CHECK(pci_msix_enabled(&g_mx), "MSI-X enabled");

    pci_msix_notify(&g_mx, 1);
    MSI_LOG("", "entry 1 still masked: nothing sent");
    CHECK_U64(pba(), 1u << 1, "its pending bit is set");
    unmask(1);
    MSI_LOG("fee01004:41", "unmasking sends the pending message with entry 1's address/data");
    CHECK_U64(pba(), 0, "and clears the pending bit");

    unmask(0);
    unmask(2);
    pci_msix_notify(&g_mx, 2);
    pci_msix_notify(&g_mx, 0);
    MSI_LOG("fee01004:41 fee01008:42 fee01000:40", "unmasked entries send at once, each its own message");
    pci_msix_notify(&g_mx, 2);
    MSI_LOG("fee01004:41 fee01008:42 fee01000:40 fee01008:42", "each notify is one message");
    CHECK_U64(g_mx.msi_sent, 4, "counted as sent");

    g_msi_log[0] = 0;
    tbl_w(2, PCI_MSIX_ENTRY_DATA, 0x12340042u);
    pci_msix_notify(&g_mx, 2);
    MSI_LOG("fee01008:12340042", "the 32-bit data is sent unmodified (6.8.2.8)");

    g_msi_log[0] = 0;
    pci_msix_notify(&g_mx, MX_N);
    MSI_LOG("", "entry out of range: not sent");
    CHECK(strstr(g_last_log, "pci_msix_notify(4) with 4 entries") != NULL, "bug is logged: %s", g_last_log);
    mx_ctrl(0);
    pci_msix_notify(&g_mx, 0);
    MSI_LOG("", "MSI-X disabled: not sent");
    CHECK(strstr(g_last_log, "MSI-X disabled") != NULL, "bug is logged: %s", g_last_log);
    CHECK_U64(pba(), 0, "and nothing becomes pending");

    /* 发不出去的原因和 MSI 一样记日志 */
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    cfg_w(MX_SLOT, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
    pci_msix_notify(&g_mx, 0);
    MSI_LOG("", "bus master off: not sent");
    CHECK(strstr(g_last_log, "MSI-X entry 0 address 0xfee01000 data 0x0040 not delivered: "
                 "bus master disabled") != NULL, "diagnostic names the entry: %s", g_last_log);
}

static void case_msix_mask(void)
{
    T_CASE("MSI-X 屏蔽：单项 Mask、Function Mask、补发、清 pending（第 6.8.3.5 节）");
    setup_msix();
    msix_program();
    unmask(0);
    unmask(1);
    unmask(2);

    /* Function Mask 屏蔽全部项，不改各项自己的 Mask 位 */
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    pci_msix_notify(&g_mx, 0);
    pci_msix_notify(&g_mx, 2);
    pci_msix_notify(&g_mx, 3);
    MSI_LOG("", "function mask: nothing sent");
    CHECK_U64(pba(), 0xD, "entries 0, 2, 3 pending");
    CHECK_U64(tbl_r(0, PCI_MSIX_ENTRY_VECTOR_CTRL), 0, "function mask leaves entry 0's Mask bit");
    CHECK_U64(tbl_r(3, PCI_MSIX_ENTRY_VECTOR_CTRL), 1, "and entry 3's");
    pci_msix_notify(&g_mx, 2);
    CHECK_U64(pba(), 0xD, "a second event on a pending entry stays one pending bit");
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    MSI_LOG("fee01000:40 fee01008:42", "clearing function mask sends the pending, unmasked entries once each");
    CHECK_U64(pba(), 1u << 3, "entry 3 is still masked by its own bit and stays pending");
    unmask(3);
    MSI_LOG("fee01000:40 fee01008:42 fee0100c:43", "then unmasking entry 3 sends it");
    CHECK_U64(pba(), 0, "nothing pending");

    /* 原因在屏蔽期间被软件处理掉：清 pending，解除屏蔽时不补发 */
    g_msi_log[0] = 0;
    mask(1);
    pci_msix_notify(&g_mx, 1);
    CHECK_U64(pba(), 1u << 1, "masked entry 1 pending");
    pci_msix_clear_pending(&g_mx, 1);
    CHECK_U64(pba(), 0, "device clears it once the cause is gone");
    unmask(1);
    MSI_LOG("", "no spurious message after unmask");
    pci_msix_clear_pending(&g_mx, 1);
    CHECK_U64(pba(), 0, "clearing a bit that is not pending is harmless");

    /* 屏蔽期间改了地址和数据：补发用解除屏蔽时 table 里的值 */
    mask(0);
    pci_msix_notify(&g_mx, 0);
    tbl_w(0, PCI_MSIX_ENTRY_LOWER_ADDR, 0xFEE03000u);
    tbl_w(0, PCI_MSIX_ENTRY_DATA, 0x77);
    unmask(0);
    MSI_LOG("fee03000:77", "replay uses the address and data current at unmask");

    /* MSI-X 关着时 pending 留着，打开时补发 */
    g_msi_log[0] = 0;
    mask(0);
    pci_msix_notify(&g_mx, 0);
    mx_ctrl(0);
    unmask(0);
    MSI_LOG("", "MSI-X disabled: unmasking sends nothing");
    CHECK_U64(pba(), 1, "still pending");
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    MSI_LOG("fee03000:77", "enabling MSI-X sends it");

    /* QWORD 写 Data + Vector Control 解除屏蔽：数据先生效（第 6.8.2 节实现注记） */
    g_msi_log[0] = 0;
    mask(2);
    pci_msix_notify(&g_mx, 2);
    mmio_w64(mx_bar() + 2 * PCI_MSIX_ENTRY_SIZE + PCI_MSIX_ENTRY_DATA, 0x99);
    MSI_LOG("fee01008:99", "QWORD write data+unmask: the replay already carries the new data");
}

static void case_msix_intx(void)
{
    T_CASE("MSI-X Enable 与 INTx 互斥（第 6.8.3.3 节），复位回到初始状态");
    setup_msix();

    pci_set_irq(&g_mx, true);
    IRQ_LOG("18=1", "INTx before MSI-X");
    msix_program();
    IRQ_LOG("18=1 18=0", "enabling MSI-X takes the request off the INTx line");
    pci_set_irq(&g_mx, false);
    pci_set_irq(&g_mx, true);
    IRQ_LOG("18=1 18=0", "level changes while MSI-X is on stay off the line");
    mx_ctrl(0);
    IRQ_LOG("18=1 18=0 18=1", "disabling MSI-X puts the pending request back on INTx");

    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    unmask(1);
    mask(2);
    pci_msix_notify(&g_mx, 2);
    pci_bus_reset(&g_bus);
    CHECK(!pci_msix_enabled(&g_mx), "reset disables MSI-X");
    CHECK_U64(cfg_r(MX_SLOT, g_mx.msix_cap + PCI_MSIX_FLAGS, 2), MX_N - 1, "control back to its reset value");
    CHECK_U64(tbl_r(1, PCI_MSIX_ENTRY_VECTOR_CTRL), 1, "reset masks every entry");
    CHECK_U64(tbl_r(0, PCI_MSIX_ENTRY_LOWER_ADDR), 0, "and clears addresses");
    CHECK_U64(pba(), 0, "and pending bits");
}

/* ---- MSI-X 经 irqfd ----
 *
 * 判据来自 include/pci/pci.h 文件头的规则：一项“该挂上”是 MSI-X 打开、
 * 这一项没被屏蔽、消息合法；挂上之前路由先改成这一项此刻的地址和数据；
 * 屏蔽期间一定摘下。投递是否真的走了 irqfd，看两处：KVM_SIGNAL_MSI 的记录
 * 里没有这条消息，这一项的 eventfd 计数器多了 1。 */

#define ROUTE_LOG(want, msg)  CHECK(!strcmp(g_route_log, (want)), \
                                    "%s: route/irqfd log \"%s\", want \"%s\"", \
                                    (msg), g_route_log, (want))

/* 读空第 n 项的 eventfd，返回写入的次数；还没建 eventfd 时返回 0 */
static uint64_t irqfd_count(unsigned n)
{
    uint64_t v = 0;

    if (g_mx.msix_irqfds[n].fd < 0 ||
        read(g_mx.msix_irqfds[n].fd, &v, sizeof(v)) != sizeof(v))
        return 0;
    return v;
}

static void case_msix_irqfd_mask(void)
{
    T_CASE("MSI-X 经 irqfd：解除屏蔽时设路由再挂上，屏蔽时摘下，pending 补发走 irqfd");
    setup_msix_dev(true);
    msix_program();
    ROUTE_LOG("", "every entry still masked: no GSI, no irqfd");
    CHECK_U64(g_mx.msix_irqfds[1].fd, (uint64_t)-1, "eventfd not created before first use");

    unmask(1);
    ROUTE_LOG("r24=fee01004:41 +24", "unmask: route = entry 1's message, then attach");
    pci_msix_notify(&g_mx, 1);
    MSI_LOG("", "not sent through KVM_SIGNAL_MSI");
    CHECK_U64(irqfd_count(1), 1, "one write to entry 1's eventfd");
    CHECK_U64(g_mx.msi_sent, 1, "counted as sent");
    CHECK_U64(g_mx.msi_irqfd_sent, 1, "and as sent through irqfd");

    g_route_log[0] = 0;
    mask(1);
    ROUTE_LOG("-24", "mask detaches");
    pci_msix_notify(&g_mx, 1);
    CHECK_U64(irqfd_count(1), 0, "masked: eventfd not written");
    CHECK_U64(pba(), 1u << 1, "pending bit set instead");
    unmask(1);
    ROUTE_LOG("-24 +24", "unmask with an unchanged message re-attaches without a route commit");
    CHECK_U64(irqfd_count(1), 1, "the pending message goes out through irqfd");
    CHECK_U64(pba(), 0, "pending cleared");
    MSI_LOG("", "still nothing through KVM_SIGNAL_MSI");

    unmask(3);
    ROUTE_LOG("-24 +24 r25=fee0100c:43 +25", "each entry gets its own GSI on first use");
}

static void case_msix_irqfd_reroute(void)
{
    T_CASE("MSI-X 经 irqfd：改地址数据时路由跟着改（Linux 改 affinity 的 mask-写-unmask）");
    setup_msix_dev(true);
    msix_program();
    unmask(0);
    g_route_log[0] = 0;

    /* Linux __pci_write_msi_msg：没屏蔽的项先屏蔽，写新消息，再解除屏蔽 */
    mask(0);
    tbl_w(0, PCI_MSIX_ENTRY_LOWER_ADDR, 0xFEE02000u);
    tbl_w(0, PCI_MSIX_ENTRY_DATA, 0x51);
    unmask(0);
    ROUTE_LOG("-24 r24=fee02000:51 +24", "masked writes change nothing, unmask commits the new route");

    g_route_log[0] = 0;
    tbl_w(0, PCI_MSIX_ENTRY_DATA, 0x52);
    ROUTE_LOG("r24=fee02000:52", "write while unmasked: route follows at once, irqfd stays");

    g_route_log[0] = 0;
    tbl_w(0, PCI_MSIX_ENTRY_LOWER_ADDR, 0x12345000u);
    ROUTE_LOG("-24", "an address outside the interrupt window detaches");
    pci_msix_notify(&g_mx, 0);
    CHECK_U64(irqfd_count(0), 0, "invalid message: eventfd not written");
    CHECK(strstr(g_last_log, "outside the interrupt window") != NULL,
          "the drop is logged by the KVM_SIGNAL_MSI path: %s", g_last_log);
    tbl_w(0, PCI_MSIX_ENTRY_LOWER_ADDR, 0xFEE02000u);
    ROUTE_LOG("-24 +24", "a valid message re-attaches; the route never held the bad address");
}

static void case_msix_irqfd_control(void)
{
    T_CASE("MSI-X 经 irqfd：Function Mask、Enable、Bus Master、复位");
    setup_msix_dev(true);
    msix_program();
    unmask(0);
    unmask(2);
    g_route_log[0] = 0;

    mx_ctrl(PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    ROUTE_LOG("-24 -25", "function mask detaches every entry");
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    ROUTE_LOG("-24 -25 +24 +25", "clearing it re-attaches the unmasked ones");

    g_route_log[0] = 0;
    mx_ctrl(0);
    ROUTE_LOG("-24 -25", "disabling MSI-X detaches");
    mx_ctrl(PCI_MSIX_FLAGS_ENABLE);
    ROUTE_LOG("-24 -25 +24 +25", "enabling re-attaches");

    cfg_w(MX_SLOT, PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
    pci_msix_notify(&g_mx, 0);
    CHECK_U64(irqfd_count(0), 0, "bus master off: eventfd not written");
    CHECK(strstr(g_last_log, "bus master disabled") != NULL, "drop logged: %s", g_last_log);
    cfg_w(MX_SLOT, PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    g_route_log[0] = 0;
    pci_bus_reset(&g_bus);
    ROUTE_LOG("-24 -25", "reset detaches every attached entry");
}

static void case_msix_irqfd_fallback(void)
{
    T_CASE("MSI-X 经 irqfd：挂不上或没有内核 irqchip 时回到 KVM_SIGNAL_MSI");
    setup_msix_dev(true);
    msix_program();
    g_irqfd_ret = VMM_ERR_SYS;
    unmask(1);
    CHECK(!g_mx.msix_irqfds[1].attached, "KVM_IRQFD failed: entry not attached");
    pci_msix_notify(&g_mx, 1);
    MSI_LOG("fee01004:41", "the message still goes out, through KVM_SIGNAL_MSI");
    CHECK_U64(irqfd_count(1), 0, "eventfd not written");

    setup();                        /* 新的 VM，没有 irqchip：vm->gsi 为空 */
    memset(&g_mx, 0, sizeof(g_mx));
    g_mx.name = "mx";
    g_mx.msix_vectors = MX_N;
    g_mx.msix_bar = MX_BAR;
    g_mx.msix_irqfd = true;
    CHECK_U64(pci_register_device(&g_bus, &g_mx), VMM_OK, "register without an irqchip");
    CHECK(!g_mx.msix_irqfd, "no in-kernel irqchip: irqfd turned off at registration");
    CHECK(strstr(g_last_log, "KVM_SIGNAL_MSI") != NULL, "and logged: %s", g_last_log);
    g_msi_log[0] = 0;
    g_route_log[0] = 0;
    msix_program();
    unmask(1);
    pci_msix_notify(&g_mx, 1);
    ROUTE_LOG("", "no GSI, no irqfd");
    MSI_LOG("fee01004:41", "sent through KVM_SIGNAL_MSI");
}

int main(int argc, char **argv)
{
    int i;

    T_MAIN_BEGIN();
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            vmm_log_level = 3;

    case_conf1_address();
    case_conf1_data();
    case_ecs_bits();
    case_readonly();
    case_command();
    case_bar_sizing();
    case_routing();
    case_bar_move();
    case_decode();
    case_static_wins();
    case_register_errors();
    case_intx_level();
    case_intx_shared();
    case_intx_disable();
    case_bus_master();
    case_iommu();
    case_msi_cap();
    case_msi_intx();
    case_msi_send();
    case_msi_invalid();
    case_msix_cap();
    case_msix_table();
    case_msix_send();
    case_msix_mask();
    case_msix_intx();
    case_msix_irqfd_mask();
    case_msix_irqfd_reroute();
    case_msix_irqfd_control();
    case_msix_irqfd_fallback();
    return T_SUMMARY();
}
