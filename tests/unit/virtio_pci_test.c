/* tests/unit/virtio_pci_test.c — virtio 设备层、PCI transport 和熵设备
 *
 * 链接真实的 pci.c、io_bus.c、virtio/ 下除别的设备之外的全部代码，访问从
 * io_bus_dispatch_pio/mmio 进去，也就是 vCPU 陷出后的路径。中断注入换成记录，
 * 事件循环只记下登记的 fd 和回调，由 io_run() 在用例想要的时刻调用，模拟 I/O
 * 线程开始执行，于是“kick 之后、处理之前”发生的事都能确定地摆出来。
 *
 * 挂两个设备：真实的 virtio-rng-pci，和一个有两个队列、带 device-specific
 * configuration 的玩具设备，用来看每队列一个向量、通知地址和配置窗口。
 *
 * 判据取自 OASIS VirtIO 1.3：第 2.1 节（status）、第 2.2 节（feature）、
 * 第 2.7 节（通知抑制）、第 3.1 节（初始化次序）、第 4.1.4 节（PCI 各结构）、
 * 第 4.1.5.1.2 节（MSI-X 向量）、第 5.4 节（熵设备）。驱动犯错的用例由裸 payload
 * tools/payload/virtio/bad_driver.c 在真实 vCPU 上测，这里只放 payload 看不见
 * 或摆不出来的：中断具体发了哪一条、kick 与复位的确定次序。
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/pci_regs.h>
#include <linux/virtio_config.h>
#include <linux/virtio_pci.h>

#include "vmm.h"
#include "memory.h"
#include "opts.h"
#include "io_lock.h"
#include "io/event_loop.h"
#include "devices/irqchip.h"
#include "pci/pci.h"
#include "virtio/pci_transport.h"
#include "virtio/rng.h"
#include "harness.h"

/* ------------------------------------------------------------------ */
/* 桩                                                                  */
/* ------------------------------------------------------------------ */

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

/* INTx 的电平变化和每条 MSI 消息的 data，依次记成一串 */
static char g_irq_log[256], g_msi_log[256];

static void append(char *log, size_t cap, const char *fmt, int a, int b)
{
    size_t n = strlen(log);

    if (n)
        n += (size_t)snprintf(log + n, cap - n, " ");
    snprintf(log + n, cap - n, fmt, a, b);
}

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    (void)vm; (void)gsi;
    append(g_irq_log, sizeof(g_irq_log), "%d", level, 0);
    return VMM_OK;
}

int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data, const char **why)
{
    (void)vm; (void)addr; (void)why;
    append(g_msi_log, sizeof(g_msi_log), "%x", (int)data, 0);
    return VMM_OK;
}

/* 这里的 VM 没有内核 irqchip（vm->gsi 为空），PCI 核心不会走到 irqfd；
 * irqfd 本身由 pci_bus_test 覆盖 */
int gsi_route_msi_alloc(struct vmm_vm *vm) { (void)vm; abort(); }
int gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data)
{
    (void)vm; (void)gsi; (void)addr; (void)data;
    abort();
}
int gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign)
{
    (void)vm; (void)gsi; (void)fd; (void)assign;
    abort();
}

/* KVM_IOEVENTFD 的记录："+地址/长度/fd" 和 "-地址/长度/fd"。g_ioeventfd_fail
 * 是让注册失败的地址 */
static char     g_ioev_log[512];
static uint64_t g_ioeventfd_fail;

int kvm_ioeventfd(int vm_fd, uint64_t addr, uint32_t len, int fd, int assign)
{
    size_t n = strlen(g_ioev_log);

    (void)vm_fd;
    if (assign && addr == g_ioeventfd_fail)
        return VMM_ERR_SYS;
    snprintf(g_ioev_log + n, sizeof(g_ioev_log) - n, "%s%c%llx/%u/%d", n ? " " : "",
             assign ? '+' : '-', (unsigned long long)addr, len, fd);
    return VMM_OK;
}

/* virtio-rng 的胶水经 bind.c 也链进了 MMIO transport，这里只挂 PCI 设备 */
int kvm_ioeventfd_match(int vm_fd, uint64_t addr, uint32_t len, uint64_t data, int fd,
                        int assign)
{
    (void)vm_fd; (void)addr; (void)len; (void)data; (void)fd; (void)assign;
    abort();
}

#define RAM_SIZE 0x80000u
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{
    (void)vm;
    if (len == 0)
        return GPA_ERR_ZERO_LEN;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return GPA_ERR_PAST_END;
    *hva = g_ram + gpa;
    return GPA_OK;
}

const char *gpa_status_str(enum gpa_status st) { return st == GPA_OK ? "ok" : "rejected"; }

/* 这些设备只用映射，不用拷贝式 DMA */
int mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len)
{
    (void)vm; (void)gpa; (void)dst; (void)len;
    abort();
}

int mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len)
{
    (void)vm; (void)gpa; (void)src; (void)len;
    abort();
}

static struct { int fd; evl_handler_fn fn; void *opaque; } g_evl[16];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop; (void)events;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

/* 没有队列交给进程外处理，不该有人来改 kick 的事件 */
int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    abort();
}

/* 跑一轮事件循环：每个可读的 fd 调一次回调。返回调了几次 */
static unsigned io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++) {
        struct pollfd p = { .fd = g_evl[i].fd, .events = POLLIN };

        if (poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, POLLIN);
            n++;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* 玩具设备：两个队列，收到请求就原样还回，写入长度 0                  */
/* ------------------------------------------------------------------ */

static const uint8_t toy_config[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };

static bool toy_handle(struct virtio_dev *vd, unsigned qi)
{
    struct vq_seg seg[8];
    struct vq_elem e = { .seg = seg, .cap = 8 };
    struct vq *q = &vd->queues[qi].vq;

    do {
        vq_kick_disable(q);
        while (vq_pop(q, &e) == VQ_GOT)
            vq_push(q, &e, 0);
        vq_flush(q);
        virtio_queue_notify(vd, qi);
    } while (vq_kick_enable(q));
    return false;
}

static const struct virtio_dev_ops toy_ops = { .handle_queue = toy_handle };

/* ------------------------------------------------------------------ */
/* guest 视角                                                          */
/* ------------------------------------------------------------------ */

static struct vmm_vm     g_vm;
static struct vmm_vcpu   g_vcpu;
static struct pci_bus    g_bus;
static struct virtio_pci g_vp;          /* 玩具设备 */
static struct virtio_dev g_toy;
static struct vmm_device g_rng;

#define TOY_SLOT  1
#define RNG_SLOT  2
static int g_slot;                      /* 下面的函数操作哪个设备 */

static uint32_t cfg_r(int reg, uint32_t size)
{
    uint32_t a = 0x80000000u | (uint32_t)g_slot << 11 | ((uint32_t)reg & 0xFC), v = 0;

    io_bus_dispatch_pio(&g_vcpu, 0xCF8, true, 4, 1, (uint8_t *)&a);
    io_bus_dispatch_pio(&g_vcpu, (uint16_t)(0xCFC + (reg & 3)), false, size, 1, (uint8_t *)&v);
    return v;
}

static void cfg_w(int reg, uint32_t size, uint32_t v)
{
    uint32_t a = 0x80000000u | (uint32_t)g_slot << 11 | ((uint32_t)reg & 0xFC);

    io_bus_dispatch_pio(&g_vcpu, 0xCF8, true, 4, 1, (uint8_t *)&a);
    io_bus_dispatch_pio(&g_vcpu, (uint16_t)(0xCFC + (reg & 3)), true, size, 1, (uint8_t *)&v);
}

static uint64_t bar(int n)
{
    return cfg_r(PCI_BASE_ADDRESS_0 + 4 * n, 4) & ~0xFu;
}

static void w(uint32_t off, uint32_t size, uint32_t v)
{
    io_bus_dispatch_mmio(&g_vcpu, bar(0) + off, true, size, (uint8_t *)&v);
}

static uint32_t r(uint32_t off, uint32_t size)
{
    uint32_t v = 0;

    io_bus_dispatch_mmio(&g_vcpu, bar(0) + off, false, size, (uint8_t *)&v);
    return v;
}

static void bar1_w(uint32_t off, uint32_t v)
{
    io_bus_dispatch_mmio(&g_vcpu, bar(1) + off, true, 4, (uint8_t *)&v);
}

static int find_cap(int id, int nth)
{
    int at;

    for (at = (int)cfg_r(PCI_CAPABILITY_LIST, 1); at; at = (int)cfg_r(at + 1, 1))
        if ((int)cfg_r(at, 1) == id && nth-- == 0)
            return at;
    return 0;
}

#define STATUS  VIRTIO_PCI_COMMON_STATUS
#define ISR     VIRTIO_PCI_ISR_OFF
#define S_OK    0x0Fu                   /* ACKNOWLEDGE|DRIVER|DRIVER_OK|FEATURES_OK */
#define F_EVENT_IDX  (1u << 29)

/* 每个队列的环：desc、avail、used 各占一页 */
#define RING(qi, part)  (0x1000u + 0x4000u * (qi) + 0x1000u * (part))
#define BUF             0x20000u

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }
static uint32_t *used_ring(unsigned qi) { return (uint32_t *)(g_ram + RING(qi, 2) + 4); }

static void queue_setup(unsigned qi)
{
    unsigned p;

    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
    for (p = 0; p < 3; p++) {
        w(VIRTIO_PCI_COMMON_Q_DESCLO + 8 * p, 4, RING(qi, p));
        w(VIRTIO_PCI_COMMON_Q_DESCHI + 8 * p, 4, 0);
    }
    w(VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_ENABLE, 2), 1, "queue enabled");
}

static void negotiate_hi(uint32_t lo, uint32_t hi)
{
    w(STATUS, 1, 0);
    memset(g_ram, 0, sizeof(g_ram));
    w(STATUS, 1, 1);
    w(STATUS, 1, 3);
    w(VIRTIO_PCI_COMMON_GFSELECT, 4, 0);
    w(VIRTIO_PCI_COMMON_GF, 4, lo);
    w(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
    w(VIRTIO_PCI_COMMON_GF, 4, hi);
    w(STATUS, 1, 0xB);
    CHECK_U64(r(STATUS, 1), 0xB, "features accepted");
}

static void negotiate(uint32_t lo)
{
    negotiate_hi(lo, 1);
}

static void driver_start(uint32_t lo, unsigned queues)
{
    unsigned i;

    negotiate(lo);
    for (i = 0; i < queues; i++)
        queue_setup(i);
    w(STATUS, 1, S_OK);
    CHECK_U64(r(STATUS, 1), S_OK, "DRIVER_OK");
}

/* 放一个设备可写的 buffer，用第 i 个描述符 */
static void post(unsigned qi, unsigned i, uint32_t len)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d =
        { BUF + 0x1000 * i, len, 2, 0 };
    uint16_t *a = avail(qi);

    memcpy(g_ram + RING(qi, 0) + 16 * i, &d, 16);
    a[2 + a[1] % 64] = (uint16_t)i;
    a[1]++;
}

static void kick(unsigned qi)
{
    w(VIRTIO_PCI_NOTIFY_OFF + 4 * qi, 2, qi);
}

/* 打开 MSI-X：表项 n 的 data 是 0x40 + n，全部解除屏蔽 */
static void msix_on(unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        bar1_w(16 * i, 0xFEE00000u);
        bar1_w(16 * i + 4, 0);
        bar1_w(16 * i + 8, 0x40 + i);
        bar1_w(16 * i + 12, 0);
    }
    cfg_w(find_cap(PCI_CAP_ID_MSIX, 0) + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
}

static void queue_vector(unsigned qi, uint16_t v)
{
    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
    w(VIRTIO_PCI_COMMON_Q_MSIX, 2, v);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_MSIX, 2), v, "vector mapped");
}

static void fresh(int slot)
{
    g_slot = slot;
    w(STATUS, 1, 0);
    cfg_w(find_cap(PCI_CAP_ID_MSIX, 0) + PCI_MSIX_FLAGS, 2, 0);
    while (io_run())
        ;
    g_irq_log[0] = g_msi_log[0] = 0;
}

static void world_init(void)
{
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .pci = &g_bus };
    struct opts o;
    int s;

    g_vm.kvm_fd = g_vm.vm_fd = -1;
    io_lock_init(&g_vm);
    g_vcpu.vm = &g_vm;
    g_vcpu.fd = -1;
    CHECK_U64(pci_bus_init(&g_bus, &g_vm), VMM_OK, "pci_bus_init");

    g_toy.name = "toy";
    g_toy.device_id = 2;
    g_toy.dev_features = 1u << 5;
    g_toy.ops = &toy_ops;
    g_toy.nr_queues = 2;
    g_toy.queue_size = 64;
    g_toy.config = toy_config;
    g_toy.config_len = sizeof(toy_config);
    /* 没有 KVM，注册只进记录；MMIO 上的通知照样从 io_bus 进来 */
    g_vp.ioeventfd = true;
    CHECK_U64(virtio_pci_attach(&g_vp, &g_toy, &ctx), VMM_OK, "attach toy");

    CHECK_U64(opts_parse(&o, "--device", "virtio-rng-pci,ioeventfd=off", "driver"), VMM_OK,
              "parse rng options");
    CHECK_U64(virtio_rng_pci_device_type.create(&o, &g_rng.dev), VMM_OK, "create rng");
    opts_free(&o);
    CHECK_U64(virtio_rng_pci_device_type.attach(&g_rng, &ctx), VMM_OK, "attach rng");
    for (s = TOY_SLOT; s <= RNG_SLOT; s++) {
        g_slot = s;
        cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    }
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_identity(void)
{
    static const struct { uint8_t type; uint32_t off, len; } want[] = {
        { VIRTIO_PCI_CAP_COMMON_CFG, 0x0000, 56 }, { VIRTIO_PCI_CAP_ISR_CFG, 0x1000, 4 },
        { VIRTIO_PCI_CAP_DEVICE_CFG, 0x2000, 8 }, { VIRTIO_PCI_CAP_NOTIFY_CFG, 0x3000, 8 },
        { VIRTIO_PCI_CAP_PCI_CFG, 0, 0 },
    };
    unsigned i;
    int at;

    T_CASE("PCI identity and the five capabilities");
    fresh(TOY_SLOT);
    CHECK_U64(cfg_r(PCI_VENDOR_ID, 4), 0x10421AF4, "modern ID is 0x1040 + device ID");
    CHECK(cfg_r(PCI_REVISION_ID, 1) >= 1, "non-transitional revision is at least 1");
    CHECK(cfg_r(PCI_SUBSYSTEM_ID, 2) >= 0x40, "non-transitional subsystem ID");
    for (i = 0; i < 5; i++) {
        at = find_cap(PCI_CAP_ID_VNDR, (int)i);
        CHECK(at != 0, "capability %u exists", i);
        CHECK_U64(cfg_r(at + 3, 1), want[i].type, "capability %u cfg_type", i);
        CHECK_U64(cfg_r(at + 4, 1), 0, "capability %u is in BAR0", i);
        CHECK_U64(cfg_r(at + 8, 4), want[i].off, "capability %u offset", i);
        CHECK_U64(cfg_r(at + 12, 4), want[i].len, "capability %u length", i);
        CHECK_U64(cfg_r(at + 2, 1), i < 3 ? 16 : 20, "capability %u cap_len", i);
    }
    CHECK_U64(cfg_r(find_cap(PCI_CAP_ID_VNDR, 3) + 16, 4), 4, "notify_off_multiplier");
    at = find_cap(PCI_CAP_ID_VNDR, 0);
    cfg_w(at + 8, 4, 0xFFFFFFFF);
    CHECK_U64(cfg_r(at + 8, 4), 0, "capability fields are read-only");
}

static void case_device_config(void)
{
    T_CASE("device-specific configuration: any width, padding reads 0, beyond reads ones");
    fresh(TOY_SLOT);
    CHECK_U64(r(0x2000, 4), 0x44332211, "dword");
    CHECK_U64(r(0x2003, 2), 0x5544, "unaligned word");
    CHECK_U64(r(0x2004, 4), 0x00006655, "padding after the last byte");
    CHECK_U64(r(0x2008, 4), 0xFFFFFFFF, "past the capability length");
    w(0x2000, 4, 0);
    CHECK_U64(r(0x2000, 4), 0x44332211, "writes are ignored");
}

static void case_features(void)
{
    T_CASE("offered features and status bits the driver may change");
    fresh(TOY_SLOT);
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 0);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), 1u << 5 | 1u << 28 | 1u << 29,
              "device bit, INDIRECT_DESC, EVENT_IDX");
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 1);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), 1, "VERSION_1 only");
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 2);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), 0, "nothing above 63");
    w(STATUS, 1, 3);
    w(STATUS, 1, 1);
    CHECK_U64(r(STATUS, 1), 3, "a write cannot clear bits");
    w(STATUS, 1, 3 | VIRTIO_CONFIG_S_NEEDS_RESET | 0x10);
    CHECK_U64(r(STATUS, 1), 3, "NEEDS_RESET and reserved bits belong to the device");
    w(STATUS, 1, 0);
    CHECK_U64(r(STATUS, 1), 0, "writing 0 resets");
}

#define IOEV_LOG(want, msg)  CHECK(!strcmp(g_ioev_log, (want)), \
                                   "%s: KVM_IOEVENTFD log \"%s\", want \"%s\"", \
                                   (msg), g_ioev_log, (want))

/* 判据：spec 4.1.4.4 节，队列 i 的通知地址是 notification 结构的起点加
 * queue_notify_off * multiplier，这里 queue_notify_off 就是 i、multiplier 4；
 * 通知是 16 位写。注册要跟着 BAR0 的 decode 和基址走（PCI 3.0 第 6.2.2、
 * 6.2.5 节），否则 guest 写到新地址的通知 KVM 不认，写到旧地址的反倒被吞。 */
static void case_ioeventfd(void)
{
    char want[256];
    uint64_t b0, nb;
    int fd0 = g_toy.queues[0].kick_fd, fd1 = g_toy.queues[1].kick_fd;

    T_CASE("ioeventfd: one 2-byte registration per queue, following BAR0 decode and base");
    g_slot = TOY_SLOT;
    b0 = bar(0);
    snprintf(want, sizeof(want), "+%llx/2/%d +%llx/2/%d",
             (unsigned long long)b0 + 0x3000, fd0, (unsigned long long)b0 + 0x3004, fd1);
    IOEV_LOG(want, "registered when the device came up with decode on, fd = kick eventfd");

    g_ioev_log[0] = 0;
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MASTER);
    snprintf(want, sizeof(want), "-%llx/2/%d -%llx/2/%d",
             (unsigned long long)b0 + 0x3000, fd0, (unsigned long long)b0 + 0x3004, fd1);
    IOEV_LOG(want, "memory decode off: both unregistered (Linux does this while sizing BARs)");

    g_ioev_log[0] = 0;
    nb = b0 + 0x100000;
    cfg_w(PCI_BASE_ADDRESS_0, 4, (uint32_t)nb);
    IOEV_LOG("", "moving the BAR with decode off registers nothing");
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    snprintf(want, sizeof(want), "+%llx/2/%d +%llx/2/%d",
             (unsigned long long)nb + 0x3000, fd0, (unsigned long long)nb + 0x3004, fd1);
    IOEV_LOG(want, "decode on: registered at the new base");

    g_ioev_log[0] = 0;
    g_ioeventfd_fail = b0 + 0x3000;
    cfg_w(PCI_BASE_ADDRESS_0, 4, (uint32_t)b0);
    g_ioeventfd_fail = 0;
    snprintf(want, sizeof(want), "-%llx/2/%d -%llx/2/%d +%llx/2/%d",
             (unsigned long long)nb + 0x3000, fd0, (unsigned long long)nb + 0x3004, fd1,
             (unsigned long long)b0 + 0x3004, fd1);
    IOEV_LOG(want, "moved with decode on: old pair removed, new ones added, queue 0's failed");
    g_ioev_log[0] = 0;
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MASTER);
    snprintf(want, sizeof(want), "-%llx/2/%d", (unsigned long long)b0 + 0x3004, fd1);
    IOEV_LOG(want, "a queue whose registration failed is not unregistered later");
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    {
        struct opts o;
        void *dev = NULL;

        opts_parse(&o, "--device", "virtio-rng-pci,irqfd=maybe", "driver");
        CHECK_U64(virtio_rng_pci_device_type.create(&o, &dev), VMM_ERR_INVAL,
                  "irqfd=maybe is refused");
        opts_free(&o);
        CHECK(dev == NULL, "and no device is created");
    }

    g_ioev_log[0] = 0;
    g_slot = RNG_SLOT;
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MASTER);
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    IOEV_LOG("", "ioeventfd=off: no registration at all");
}

static void case_vectors(void)
{
    T_CASE("MSI-X: each queue and the config change use their own vector");
    fresh(TOY_SLOT);
    driver_start(0, 2);
    msix_on(3);
    w(VIRTIO_PCI_COMMON_MSIX, 2, 0);
    queue_vector(0, 1);
    queue_vector(1, 2);

    post(1, 0, 16);
    kick(1);
    io_run();
    CHECK(!strcmp(g_msi_log, "42"), "queue 1 -> entry 2, got \"%s\"", g_msi_log);
    CHECK_U64(used(1)[1], 1, "queue 1 done");
    CHECK_U64(used(0)[1], 0, "queue 0 untouched");
    post(0, 0, 16);
    kick(0);
    io_run();
    CHECK(!strcmp(g_msi_log, "42 41"), "queue 0 -> entry 1, got \"%s\"", g_msi_log);
    CHECK_U64(r(ISR, 1), 0, "no queue bit in ISR while MSI-X is on");

    avail(0)[1] += 65;
    kick(0);
    io_run();
    CHECK(!strcmp(g_msi_log, "42 41 40"), "config change -> entry 0, got \"%s\"", g_msi_log);
    CHECK_U64(r(ISR, 1), 2, "ISR config bit is set with MSI-X too");
    CHECK(!strchr(g_irq_log, '1'), "INTx never raised, got \"%s\"", g_irq_log);
}

static void case_no_vector(void)
{
    T_CASE("MSI-X: an event mapped to NO_VECTOR sends nothing");
    fresh(TOY_SLOT);
    driver_start(0, 1);
    msix_on(3);
    post(0, 0, 16);
    kick(0);
    io_run();
    CHECK_U64(used(0)[1], 1, "request done");
    CHECK(!g_msi_log[0] && !strchr(g_irq_log, '1'), "no interrupt, got \"%s\" \"%s\"",
          g_msi_log, g_irq_log);
}

static void case_intx(void)
{
    T_CASE("INTx: level follows ISR, reading ISR lowers it");
    fresh(TOY_SLOT);
    driver_start(0, 2);
    post(0, 0, 16);
    kick(0);
    post(1, 0, 16);
    kick(1);
    io_run();
    CHECK(!strcmp(g_irq_log, "1"), "one rising edge for two queues, got \"%s\"", g_irq_log);
    CHECK_U64(r(ISR, 1), 1, "queue bit");
    CHECK(!strcmp(g_irq_log, "1 0"), "lowered by the read, got \"%s\"", g_irq_log);
    CHECK_U64(r(ISR, 1), 0, "cleared by the read");
    CHECK(!g_msi_log[0], "no MSI");
}

static void case_suppression(void)
{
    T_CASE("used buffer notifications follow NO_INTERRUPT and used_event");
    fresh(TOY_SLOT);
    driver_start(0, 1);
    avail(0)[0] = 1;                    /* VRING_AVAIL_F_NO_INTERRUPT */
    post(0, 0, 16);
    kick(0);
    io_run();
    CHECK_U64(used(0)[1], 1, "request done");
    CHECK(!g_irq_log[0], "NO_INTERRUPT suppresses, got \"%s\"", g_irq_log);

    fresh(TOY_SLOT);
    driver_start(F_EVENT_IDX, 1);
    avail(0)[2 + 64] = 2;               /* used_event：第 3 个条目才通知 */
    post(0, 0, 16);
    post(0, 1, 16);
    kick(0);
    io_run();
    CHECK(!g_irq_log[0], "used_event not reached, got \"%s\"", g_irq_log);
    post(0, 2, 16);
    kick(0);
    io_run();
    CHECK(!strcmp(g_irq_log, "1"), "used_event reached, got \"%s\"", g_irq_log);
}

/* 判据：spec 2.8 节。设备打开 ring_packed 才提供 VIRTIO_F_RING_PACKED（第 34
 * 位）；协商了它，Queue Size 可以不是 2 的幂（2.8.10.1），环按 packed 布局读写：
 * 设备把描述符改写成 used，flags 的 AVAIL 和 USED 都等于设备的 wrap 计数（初值 1），
 * id 原样写回。没协商时非 2 的幂的大小被忽略，保持原值。 */
static void case_packed(void)
{
    struct { uint64_t addr; uint32_t len; uint16_t id, flags; } d =
        { BUF, 16, 7, 1u << 7 | 2 };     /* AVAIL、WRITE */

    T_CASE("packed ring: offered on request, non-power-of-2 size, used in place");
    fresh(TOY_SLOT);
    negotiate(0);
    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
    w(VIRTIO_PCI_COMMON_Q_SIZE, 2, 3);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_SIZE, 2), 64, "split ignores a size that is not a power of 2");

    g_toy.ring_packed = true;
    fresh(TOY_SLOT);
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 1);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), 1 | 1u << 2, "VERSION_1 and RING_PACKED");
    negotiate_hi(0, 1 | 1u << 2);
    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
    w(VIRTIO_PCI_COMMON_Q_SIZE, 2, 3);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_SIZE, 2), 3, "packed takes any size");
    queue_setup(0);
    w(STATUS, 1, S_OK);
    CHECK_U64(r(STATUS, 1), S_OK, "DRIVER_OK");
    memcpy(g_ram + RING(0, 0), &d, sizeof(d));
    kick(0);
    io_run();
    memcpy(&d, g_ram + RING(0, 0), sizeof(d));
    CHECK_U64(d.flags, 1u << 7 | 1u << 15, "AVAIL and USED set: used with wrap 1");
    CHECK_U64(d.id, 7, "buffer id written back");
    CHECK_U64(d.len, 0, "written length");
    CHECK(!strcmp(g_irq_log, "1"), "used buffer notification, got \"%s\"", g_irq_log);
    g_toy.ring_packed = false;
}

static void case_reset(void)
{
    T_CASE("reset: INTx, ISR, vectors, queues, features and selectors return to initial");
    fresh(TOY_SLOT);
    driver_start(0, 1);
    w(VIRTIO_PCI_COMMON_MSIX, 2, 1);
    queue_vector(0, 2);
    post(0, 0, 16);
    kick(0);
    io_run();
    CHECK(!strcmp(g_irq_log, "1"), "INTx raised");
    w(STATUS, 1, 0);
    CHECK(!strcmp(g_irq_log, "1 0"), "INTx lowered by the reset, got \"%s\"", g_irq_log);
    CHECK_U64(r(ISR, 1), 0, "ISR");
    CHECK_U64(r(VIRTIO_PCI_COMMON_MSIX, 2), 0xFFFF, "config vector");
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_MSIX, 2), 0xFFFF, "queue vector");
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_ENABLE, 2), 0, "queue_enable");
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_DESCLO, 4), 0, "ring address");
    CHECK_U64(r(VIRTIO_PCI_COMMON_GF, 4), 0, "driver features");
    CHECK_U64(r(VIRTIO_PCI_COMMON_GFSELECT, 4), 0, "driver_feature_select");
    w(VIRTIO_PCI_COMMON_Q_SIZE, 2, 8);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_SIZE, 2), 8, "queue_size can be reduced");
    w(STATUS, 1, 0);
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_SIZE, 2), 64, "queue_size");
}

static void case_reset_pending(void)
{
    T_CASE("reset drops an interrupt that was pending behind a masked vector");
    fresh(TOY_SLOT);
    driver_start(0, 1);
    msix_on(3);
    queue_vector(0, 1);
    bar1_w(16 + 12, 1);                 /* 屏蔽表项 1 */
    post(0, 0, 16);
    kick(0);
    io_run();
    CHECK(!g_msi_log[0], "masked");
    w(STATUS, 1, 0);
    bar1_w(16 + 12, 0);
    CHECK(!g_msi_log[0], "nothing sent on unmask after reset, got \"%s\"", g_msi_log);
}

/* kick 已经写了 eventfd、I/O 线程还没跑：此时复位，旧请求不得再被处理 */
static void case_reset_before_io(void)
{
    T_CASE("reset between the kick and the I/O thread");
    fresh(TOY_SLOT);
    driver_start(0, 1);
    post(0, 0, 16);
    kick(0);
    w(STATUS, 1, 0);
    CHECK_U64(io_run(), 1, "the stale kick wakes the I/O thread");
    CHECK_U64(used(0)[1], 0, "but nothing is consumed");
    CHECK(!strchr(g_irq_log, '1'), "and nothing is raised");

    /* 同一个过期的 kick 落到重新初始化、还没有 DRIVER_OK 的设备上 */
    driver_start(0, 1);
    post(0, 0, 16);
    kick(0);
    negotiate(0);
    queue_setup(0);
    post(0, 0, 16);
    CHECK_U64(io_run(), 1, "stale kick");
    CHECK_U64(used(0)[1], 0, "no buffer is consumed before DRIVER_OK");

    /* 这个请求的 kick 已经被吃掉，驱动不会再发 */
    w(STATUS, 1, S_OK);
    io_run();
    CHECK_U64(used(0)[1], 1, "DRIVER_OK handles what the driver put there before");
}

static void case_window(void)
{
    int at;

    T_CASE("PCI configuration access window: no target, no side effect");
    fresh(TOY_SLOT);
    at = find_cap(PCI_CAP_ID_VNDR, 4);
    driver_start(0, 1);
    post(0, 0, 16);
    kick(0);
    io_run();
    cfg_w(at + 8, 4, 0x1000);           /* ISR，读它有副作用 */
    cfg_w(at + 12, 4, 0);
    cfg_r(at + 16, 4);
    cfg_w(at + 12, 4, 3);
    cfg_r(at + 16, 4);
    CHECK(!strcmp(g_irq_log, "1"), "length 0 and 3 access nothing, got \"%s\"", g_irq_log);
    cfg_w(at + 12, 4, 1);
    cfg_r(at + 12, 4);
    CHECK(!strcmp(g_irq_log, "1"), "reading length is not an access");
    CHECK_U64(cfg_r(at + 16, 1), 1, "length 1 reads ISR");
    CHECK(!strcmp(g_irq_log, "1 0"), "with its side effect");
}

static void case_rng(void)
{
    unsigned i, n, zero = 0;

    T_CASE("rng: fills device-writable buffers, at most the per-request limit");
    fresh(RNG_SLOT);
    CHECK_U64(cfg_r(PCI_VENDOR_ID, 4), 0x10441AF4, "entropy device ID");
    driver_start(0, 1);
    post(0, 0, 64);
    post(0, 8, VIRTIO_RNG_MAX_FILL + 100);
    kick(0);
    io_run();
    CHECK_U64(used(0)[1], 2, "both done");
    CHECK_U64(used_ring(0)[0], 0, "id of the first");
    CHECK_U64(used_ring(0)[1], 64, "written length of the first");
    CHECK_U64(used_ring(0)[2], 8, "id of the second");
    CHECK_U64(used_ring(0)[3], VIRTIO_RNG_MAX_FILL, "written length is capped");
    for (i = 0; i < 64; i++)
        zero += g_ram[BUF + i] == 0;
    CHECK(zero < 32, "buffer looks random, %u zero bytes", zero);
    CHECK_U64(g_ram[BUF + 64], 0, "nothing past the buffer");
    for (i = n = 0; i < 100; i++)
        n += g_ram[BUF + 0x8000 + VIRTIO_RNG_MAX_FILL + i] != 0;
    CHECK_U64(n, 0, "nothing past the reported length");

    T_CASE("rng: a full queue takes several callbacks, without further kicks");
    fresh(RNG_SLOT);
    driver_start(0, 1);
    for (i = 0; i < 64; i++)
        post(0, i, 16);
    kick(0);
    for (n = 1; io_run(); n++)
        CHECK_U64(used(0)[1], n * VIRTIO_RNG_BATCH < 64 ? n * VIRTIO_RNG_BATCH : 64,
                  "progress after callback %u", n);
    CHECK_U64(used(0)[1], 64, "all done");
    CHECK(n > 64 / VIRTIO_RNG_BATCH, "several callbacks, got %u", n - 1);
}

static void case_system_reset(void)
{
    T_CASE("machine reset resets the virtio device");
    fresh(RNG_SLOT);
    driver_start(0, 1);
    virtio_rng_pci_device_type.reset(g_rng.dev);
    CHECK_U64(r(STATUS, 1), 0, "status");
    CHECK_U64(r(VIRTIO_PCI_COMMON_Q_ENABLE, 2), 0, "queue_enable");
}

static void case_bad_vcap(void)
{
    static struct pci_vcap cap[12];
    static struct pci_device d = { .name = "bad", .vendor_id = 1, .vcaps = cap };
    unsigned i;

    T_CASE("PCI core: vendor capabilities that do not fit are refused");
    d.nr_vcaps = 1;
    cap[0].len = 25;
    CHECK(pci_register_device(&g_bus, &d) != VMM_OK, "too long for its buffer");
    cap[0].len = 2;
    CHECK(pci_register_device(&g_bus, &d) != VMM_OK, "no room for the length byte");
    d.nr_vcaps = 12;
    for (i = 0; i < 12; i++)
        cap[i].len = 24;
    CHECK(pci_register_device(&g_bus, &d) != VMM_OK, "past the end of config space");
}

/* ------------------------------------------------------------------ */
/* io_lock 的让出                                                      */
/* ------------------------------------------------------------------ */

static bool g_got_lock;

static void *vcpu_thread(void *arg)
{
    (void)arg;
    io_lock_vcpu(&g_vm);
    g_got_lock = true;
    io_unlock_vcpu(&g_vm);
    return NULL;
}

static void case_yield(void)
{
    pthread_t t;

    T_CASE("io_lock_yield hands the lock to a waiting vCPU");
    pthread_mutex_lock(&g_vm.io_lock);
    io_lock_yield(&g_vm);               /* 没有人等：立刻返回 */
    g_got_lock = false;
    pthread_create(&t, NULL, vcpu_thread, NULL);
    /* 等它登记。登记之后它只会去拿锁，锁在本线程手里 */
    while (atomic_load(&g_vm.io_waiting) == 0)
        sched_yield();
    CHECK(!g_got_lock, "the lock is still held here");
    io_lock_yield(&g_vm);
    CHECK(g_got_lock, "the vCPU used the lock during the yield");
    pthread_mutex_unlock(&g_vm.io_lock);
    pthread_join(t, NULL);
    CHECK_U64(atomic_load(&g_vm.io_waiting), 0, "no waiter left");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;

    T_CASE("attach");
    world_init();
    case_ioeventfd();
    case_identity();
    case_device_config();
    case_features();
    case_vectors();
    case_no_vector();
    case_intx();
    case_suppression();
    case_packed();
    case_reset();
    case_reset_pending();
    case_reset_before_io();
    case_window();
    case_rng();
    case_system_reset();
    case_bad_vcap();
    case_yield();
    free(g_rng.dev);
    return T_SUMMARY();
}
