/* tests/unit/virtio_mmio_test.c — virtio MMIO transport
 *
 * 链接真实的 io_bus.c 和 virtio/ 下的设备层、两种 transport、熵设备，访问从
 * io_bus_dispatch_mmio 进去，也就是 vCPU 陷出后的路径。中断线的电平变化和
 * KVM_IOEVENTFD 的注册换成记录；事件循环只记下登记的 fd 和回调，由 io_run()
 * 在用例想要的时刻调用。
 *
 * 挂四个设备，正好用满 BOOT_VIRTIO_MMIO_MAX：一个有两个队列、带
 * device-specific configuration 的玩具设备（ACPI 描述），真实的
 * virtio-rng-mmio（命令行描述、ioeventfd=off），再加两个只用来占位的。
 *
 * 判据取自 OASIS VirtIO 1.3 第 4.2.2 节（寄存器布局和访问宽度）、第 4.2.3 节
 * （初始化、通知、中断）；寄存器偏移取自 linux/virtio_mmio.h。驱动在中断里
 * 读 InterruptStatus、写回 InterruptACK 的次序取自 Linux
 * drivers/virtio/virtio_mmio.c vm_interrupt。
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>

#include "vmm.h"
#include "memory.h"
#include "opts.h"
#include "lock.h"
#include "io/event_loop.h"
#include "boot/boot_devices.h"
#include "devices/device.h"
#include "devices/platform/irqchip.h"
#include "virtio/mmio_transport.h"
#include "virtio/rng.h"
#include "harness.h"

/* ------------------------------------------------------------------ */
/* 桩                                                                  */
/* ------------------------------------------------------------------ */

int vmm_log_level = -1;
static char g_last_log[512];
static unsigned g_nr_logs;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    g_nr_logs++;
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

/* 中断线的电平变化，依次记成 "gsi:level" */
static char g_irq_log[256];

static void logf_(char *log, size_t cap, const char *fmt, ...)
{
    size_t n = strlen(log);
    va_list ap;

    if (n)
        n += (size_t)snprintf(log + n, cap - n, " ");
    va_start(ap, fmt);
    vsnprintf(log + n, cap - n, fmt, ap);
    va_end(ap);
}

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    (void)vm;
    logf_(g_irq_log, sizeof(g_irq_log), "%d:%d", gsi, level);
    return VMM_OK;
}

/* 下面这些属于 PCI transport，只因为 bind.c 和它链在一起；MMIO 设备不用 */
int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data, const char **why)
{
    (void)vm; (void)addr; (void)data; (void)why;
    abort();
}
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
int kvm_ioeventfd(int vm_fd, uint64_t addr, uint32_t len, int fd, int assign)
{
    (void)vm_fd; (void)addr; (void)len; (void)fd; (void)assign;
    abort();
}

/* KVM_IOEVENTFD 的记录："+地址/长度=值/fd" */
static char g_ioev_log[512];

int kvm_ioeventfd_match(int vm_fd, uint64_t addr, uint32_t len, uint64_t data, int fd,
                        int assign)
{
    (void)vm_fd;
    logf_(g_ioev_log, sizeof(g_ioev_log), "%c%llx/%u=%llu/%d", assign ? '+' : '-',
          (unsigned long long)addr, len, (unsigned long long)data, fd);
    return VMM_OK;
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

static struct vmm_vm       g_vm;
static struct vmm_vcpu     g_vcpu;
static struct boot_devices g_boot;
static struct virtio_mmio  g_mio, g_fill_mio[3];
static struct virtio_dev   g_toy, g_fill[3];
static struct vmm_device   g_rng;

#define TOY_BASE  VMM_BOARD_MMIO_START
#define RNG_BASE  (VMM_BOARD_MMIO_START + VIRTIO_MMIO_WINDOW)
static uint64_t g_base;                 /* 下面的函数操作哪个设备 */

static void w(uint32_t off, uint32_t size, uint32_t v)
{
    io_bus_dispatch_mmio(&g_vcpu, g_base + off, true, size, (uint8_t *)&v);
}

static uint32_t r(uint32_t off, uint32_t size)
{
    uint32_t v = 0;

    io_bus_dispatch_mmio(&g_vcpu, g_base + off, false, size, (uint8_t *)&v);
    return v;
}

/* 访问之后有没有记诊断 */
static bool warned(void (*access)(void))
{
    unsigned before = g_nr_logs;

    access();
    return g_nr_logs != before;
}

#define STATUS  VIRTIO_MMIO_STATUS
#define S_OK    0x0Fu                   /* ACKNOWLEDGE|DRIVER|DRIVER_OK|FEATURES_OK */

/* 每个队列的环：desc、avail、used 各占一页 */
#define RING(qi, part)  (0x1000u + 0x4000u * (qi) + 0x1000u * (part))
#define BUF             0x20000u

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }

static void queue_setup(unsigned qi)
{
    static const uint32_t lo[3] = {
        VIRTIO_MMIO_QUEUE_DESC_LOW, VIRTIO_MMIO_QUEUE_AVAIL_LOW, VIRTIO_MMIO_QUEUE_USED_LOW,
    };
    unsigned p;

    w(VIRTIO_MMIO_QUEUE_SEL, 4, qi);
    w(VIRTIO_MMIO_QUEUE_NUM, 4, 64);
    for (p = 0; p < 3; p++) {
        w(lo[p], 4, RING(qi, p));
        w(lo[p] + 4, 4, 0);
    }
    w(VIRTIO_MMIO_QUEUE_READY, 4, 1);
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 1, "queue %u ready", qi);
}

static void driver_start(unsigned queues)
{
    unsigned i;

    w(STATUS, 4, 0);
    memset(g_ram, 0, sizeof(g_ram));
    w(STATUS, 4, 1);
    w(STATUS, 4, 3);
    w(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 4, 1);
    w(VIRTIO_MMIO_DRIVER_FEATURES, 4, 1);      /* VERSION_1 */
    w(STATUS, 4, 0xB);
    CHECK_U64(r(STATUS, 4), 0xB, "features accepted");
    for (i = 0; i < queues; i++)
        queue_setup(i);
    w(STATUS, 4, S_OK);
    CHECK_U64(r(STATUS, 4), S_OK, "DRIVER_OK");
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

static void fresh(uint64_t base)
{
    g_base = base;
    w(STATUS, 4, 0);
    while (io_run())
        ;
    g_irq_log[0] = 0;
}

static int attach_fill(unsigned i, bool cmdline)
{
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .boot = &g_boot };

    g_fill[i].name = "fill";
    g_fill[i].device_id = 2;
    g_fill[i].ops = &toy_ops;
    g_fill[i].nr_queues = 1;
    g_fill[i].queue_size = 8;
    g_fill_mio[i].cmdline = cmdline;
    return virtio_mmio_attach(&g_fill_mio[i], &g_fill[i], &ctx);
}

static void world_init(void)
{
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .boot = &g_boot };
    struct opts o;

    g_vm.kvm_fd = g_vm.vm_fd = -1;
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    g_vcpu.vm = &g_vm;
    g_vcpu.fd = -1;

    g_toy.name = "toy";
    g_toy.device_id = 2;
    g_toy.dev_features = 1u << 5;
    g_toy.ops = &toy_ops;
    g_toy.nr_queues = 2;
    g_toy.queue_size = 64;
    g_toy.config = toy_config;
    g_toy.config_len = sizeof(toy_config);
    g_mio.ioeventfd = true;
    CHECK_U64(virtio_mmio_attach(&g_mio, &g_toy, &ctx), VMM_OK, "attach toy");

    CHECK_U64(opts_parse(&o, "--device", "virtio-rng-mmio,ioeventfd=off,discovery=cmdline",
                         "driver"), VMM_OK, "parse rng options");
    CHECK_U64(virtio_rng_mmio_device_type.create(&o, &g_rng.dev), VMM_OK, "create rng");
    opts_free(&o);
    CHECK_U64(virtio_rng_mmio_device_type.attach(&g_rng, &ctx), VMM_OK, "attach rng");
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

/* 地址按挂载顺序排在板上 MMIO 区里；中断线按发现方式各取各的一组；DSDT
 * 和内核命令行用的就是 boot 里登记的这些 */
static void case_layout(void)
{
    static const struct boot_virtio_mmio want[BOOT_VIRTIO_MMIO_MAX] = {
        { TOY_BASE, VIRTIO_MMIO_WINDOW, 20, false },
        { RNG_BASE, VIRTIO_MMIO_WINDOW, 6, true },
        { VMM_BOARD_MMIO_START + 2 * VIRTIO_MMIO_WINDOW, VIRTIO_MMIO_WINDOW, 22, false },
        { VMM_BOARD_MMIO_START + 3 * VIRTIO_MMIO_WINDOW, VIRTIO_MMIO_WINDOW, 11, true },
    };
    struct virtio_mmio extra = { 0 };
    struct virtio_dev xd = g_fill[0];
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .boot = &g_boot };
    unsigned i;

    T_CASE("layout");
    CHECK_U64(attach_fill(0, false), VMM_OK, "third device");
    CHECK_U64(attach_fill(1, true), VMM_OK, "fourth device");
    CHECK_U64(g_boot.nr_virtio_mmio, 4, "four devices registered");
    for (i = 0; i < BOOT_VIRTIO_MMIO_MAX; i++) {
        const struct boot_virtio_mmio *m = &g_boot.virtio_mmio[i];

        CHECK_U64(m->base, want[i].base, "device %u base", i);
        CHECK_U64(m->size, want[i].size, "device %u size", i);
        CHECK_U64(m->gsi, want[i].gsi, "device %u interrupt line", i);
        CHECK_U64(m->cmdline, want[i].cmdline, "device %u discovery", i);
    }
    CHECK(VMM_BOARD_MMIO_START + BOOT_VIRTIO_MMIO_MAX * VIRTIO_MMIO_WINDOW <= VMM_BOARD_MMIO_END,
          "all windows fit the board MMIO area");
    CHECK_U64(virtio_mmio_attach(&extra, &xd, &ctx), VMM_ERR_INVAL, "fifth device refused");
    CHECK(strstr(g_last_log, "at most 4 virtio-mmio devices") != NULL, "says why: %s", g_last_log);
    CHECK_U64(g_boot.nr_virtio_mmio, 4, "refused device not registered");

    /* 配置空间从 0x100 起，放不下就整个设备不挂 */
    {
        struct boot_devices empty = { 0 };
        struct vmm_attach_ctx c2 = { .vm = &g_vm, .boot = &empty };

        xd.name = "big";
        xd.ops = &toy_ops;
        xd.nr_queues = 1;
        xd.queue_size = 8;
        xd.config = toy_config;
        xd.config_len = VIRTIO_MMIO_WINDOW - VIRTIO_MMIO_CONFIG_OFF + 1;
        CHECK_U64(virtio_mmio_attach(&extra, &xd, &c2), VMM_ERR_INVAL, "oversized config refused");
        CHECK(strstr(g_last_log, "do not fit") != NULL, "says why: %s", g_last_log);
        CHECK_U64(empty.nr_virtio_mmio, 0, "oversized device not registered");
    }
}

/* 每个队列一个 datamatch 项，值是队列号，地址都是 QueueNotify；
 * ioeventfd=off 的 rng 一项都没有 */
static void case_ioeventfd(void)
{
    char want[256];

    T_CASE("ioeventfd");
    snprintf(want, sizeof(want), "+%llx/4=0/%d +%llx/4=1/%d",
             (unsigned long long)(TOY_BASE + VIRTIO_MMIO_QUEUE_NOTIFY), g_toy.queues[0].kick_fd,
             (unsigned long long)(TOY_BASE + VIRTIO_MMIO_QUEUE_NOTIFY), g_toy.queues[1].kick_fd);
    CHECK(!strncmp(g_ioev_log, want, strlen(want)), "toy queues registered: '%s'", g_ioev_log);
    CHECK(!strstr(g_ioev_log, "feb01"), "rng registered nothing: '%s'", g_ioev_log);
}

static void case_identity(void)
{
    T_CASE("identity");
    g_base = TOY_BASE;
    CHECK_U64(r(VIRTIO_MMIO_MAGIC_VALUE, 4), 0x74726976, "magic 'virt'");
    CHECK_U64(r(VIRTIO_MMIO_VERSION, 4), 2, "version 2 (modern)");
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_ID, 4), 2, "toy device ID");
    CHECK_U64(r(VIRTIO_MMIO_VENDOR_ID, 4), 0x1234, "vendor ID");
    g_base = RNG_BASE;
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_ID, 4), 4, "rng device ID");
}

static void rd_status16(void) { CHECK_U64(r(STATUS, 2), 0xFFFF, "16-bit status read"); }
static void rd_unaligned(void) { CHECK_U64(r(STATUS + 1, 4), 0xFFFFFFFF, "unaligned read"); }
static void rd_queue_sel(void) { CHECK_U64(r(VIRTIO_MMIO_QUEUE_SEL, 4), 0xFFFFFFFF, "QueueSel read"); }
static void rd_pfn(void) { CHECK_U64(r(VIRTIO_MMIO_QUEUE_PFN, 4), 0xFFFFFFFF, "legacy QueuePFN read"); }
static void wr_page_size(void) { w(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4, 4096); }
static void wr_magic(void) { w(VIRTIO_MMIO_MAGIC_VALUE, 4, 0); }
static void wr_status8(void) { w(STATUS, 1, 1); }
static void rd_magic(void) { CHECK_U64(r(VIRTIO_MMIO_MAGIC_VALUE, 4), 0x74726976, "magic"); }

/* 控制寄存器只接受对齐的 32 位访问；只写的寄存器读回全 1，只读的寄存器写
 * 被丢弃；legacy 寄存器不存在。都记诊断，状态不变 */
static void case_access(void)
{
    T_CASE("access width and direction");
    fresh(TOY_BASE);
    CHECK(warned(rd_status16), "16-bit read of a control register is diagnosed");
    CHECK(warned(rd_unaligned), "unaligned read is diagnosed");
    CHECK(warned(rd_queue_sel), "read of a write-only register is diagnosed");
    CHECK(warned(rd_pfn), "legacy register read is diagnosed");
    CHECK(warned(wr_page_size), "legacy register write is diagnosed");
    CHECK(warned(wr_magic), "write to a read-only register is diagnosed");
    CHECK(warned(wr_status8), "8-bit status write is diagnosed");
    CHECK_U64(r(STATUS, 4), 0, "status unchanged by the 8-bit write");
    CHECK(!warned(rd_magic), "a proper read is not diagnosed");
}

static void case_features(void)
{
    T_CASE("features");
    fresh(TOY_BASE);
    w(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 4, 0);
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_FEATURES, 4) & 0x20, 0x20, "device feature bit 5 in word 0");
    w(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 4, 1);
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_FEATURES, 4) & 1, 1, "VERSION_1 in word 1");
    w(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 4, 2);
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_FEATURES, 4), 0, "nothing beyond word 1");

    w(STATUS, 4, 3);
    w(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 4, 0);
    w(VIRTIO_MMIO_DRIVER_FEATURES, 4, 0x20);
    w(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 4, 1);
    w(VIRTIO_MMIO_DRIVER_FEATURES, 4, 1);
    w(STATUS, 4, 0xB);
    CHECK_U64(r(STATUS, 4), 0xB, "FEATURES_OK kept");
    CHECK_U64(g_toy.driver_features, 0x100000020ull, "driver features landed in the device layer");
}

static void wr_ready0(void) { w(VIRTIO_MMIO_QUEUE_READY, 4, 0); }
static void wr_missing_queue(void) { w(VIRTIO_MMIO_QUEUE_NUM, 4, 8); }

static void case_queues(void)
{
    T_CASE("queue registers");
    fresh(TOY_BASE);
    w(VIRTIO_MMIO_QUEUE_SEL, 4, 1);
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_NUM_MAX, 4), 64, "queue 1 exists");
    w(VIRTIO_MMIO_QUEUE_SEL, 4, 2);
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_NUM_MAX, 4), 0, "queue 2 does not");
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 0, "missing queue reads not ready");
    CHECK(warned(wr_missing_queue), "writing a missing queue is diagnosed");

    /* Linux 设置队列出错时、复位之后释放队列时都写 0，那时队列没启用 */
    w(VIRTIO_MMIO_QUEUE_SEL, 4, 0);
    CHECK(!warned(wr_ready0), "QueueReady 0 on an idle queue is silent");
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 0, "still not ready");

    /* 设置队列中途出错的驱动停下已经启用的，之后换一组参数还能再启用 */
    w(STATUS, 4, 3);
    w(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 4, 1);
    w(VIRTIO_MMIO_DRIVER_FEATURES, 4, 1);
    w(STATUS, 4, 0xB);
    queue_setup(0);
    CHECK(!warned(wr_ready0), "QueueReady 0 before DRIVER_OK is what a failing probe does");
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 0, "the queue stopped");
    queue_setup(0);
    w(STATUS, 4, 0);

    driver_start(2);
    CHECK_U64(g_toy.queues[1].addr[VIRTIO_RING_DEVICE], RING(1, 2), "used ring address of queue 1");
    CHECK_U64(g_toy.queues[0].addr[VIRTIO_RING_DRIVER], RING(0, 1), "avail ring address of queue 0");
    w(VIRTIO_MMIO_QUEUE_SEL, 4, 0);
    CHECK(warned(wr_ready0), "QueueReady 0 on a live queue is diagnosed");
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 1, "queue stays ready, the device may hold requests of it");
}

static void wr_notify_bad(void) { w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 2); }

/* 写 QueueNotify 等于 kick 那个队列；完成之后 InterruptStatus 置 bit 0、线
 * 拉高，ACK 之后拉低 */
static void case_notify(void)
{
    T_CASE("notify and interrupt");
    fresh(TOY_BASE);
    driver_start(2);
    CHECK_U64(io_run(), 2, "every queue is looked at once when the device starts");
    post(1, 0, 16);
    w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 1);
    CHECK_U64(io_run(), 1, "queue 1 kicked");
    CHECK_U64(used(1)[1], 1, "request completed on queue 1");
    CHECK_U64(used(0)[1], 0, "queue 0 untouched");
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), VIRTIO_MMIO_INT_VRING, "used buffer bit");
    CHECK(!strcmp(g_irq_log, "20:1"), "line 20 raised: '%s'", g_irq_log);
    w(VIRTIO_MMIO_INTERRUPT_ACK, 4, VIRTIO_MMIO_INT_VRING);
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 0, "acknowledged");
    CHECK(!strcmp(g_irq_log, "20:1 20:0"), "line lowered: '%s'", g_irq_log);
    CHECK(warned(wr_notify_bad) && strstr(g_last_log, "queue 2, which does not exist"),
          "notifying a missing queue is diagnosed: %s", g_last_log);
    CHECK_U64(io_run(), 0, "and kicks nothing");
}

/* 驱动读到 bit 0 之后、写 ACK 之前来了配置变更：ACK 只清 bit 0，bit 1 还在，
 * 线要先落再起，边沿触发的中断控制器才会再报一次 */
static void case_ack_pulse(void)
{
    T_CASE("ack with a bit left re-asserts");
    fresh(TOY_BASE);
    driver_start(2);
    post(0, 0, 16);
    w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 0);
    io_run();
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 1, "driver reads bit 0");
    virtio_config_changed(&g_toy);
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 3, "config change arrives");
    CHECK(!strcmp(g_irq_log, "20:1"), "no new edge while the line is up: '%s'", g_irq_log);
    w(VIRTIO_MMIO_INTERRUPT_ACK, 4, 1);
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 2, "bit 1 left");
    CHECK(!strcmp(g_irq_log, "20:1 20:0 20:1"), "fresh edge: '%s'", g_irq_log);
    w(VIRTIO_MMIO_INTERRUPT_ACK, 4, 2);
    CHECK(!strcmp(g_irq_log, "20:1 20:0 20:1 20:0"), "then down: '%s'", g_irq_log);
    CHECK_U64(r(VIRTIO_MMIO_CONFIG_GENERATION, 4), g_toy.config_generation,
              "generation register follows the device");
}

static void rd_past_config(void) { CHECK_U64(r(VIRTIO_MMIO_CONFIG + 8, 1), 0xFF, "past window"); }
static void rd_straddle(void) { CHECK_U64(r(VIRTIO_MMIO_CONFIG + 6, 4), 0xFFFFFFFF, "straddle"); }
static void wr_config(void) { w(VIRTIO_MMIO_CONFIG, 1, 0); }

/* 0x100 起是 device-specific configuration，任意宽度按字节拷贝，窗口补齐到
 * 4 字节；玩具设备没有可写字段 */
static void case_config(void)
{
    T_CASE("device configuration");
    fresh(TOY_BASE);
    CHECK_U64(r(VIRTIO_MMIO_CONFIG, 1), 0x11, "byte 0");
    CHECK_U64(r(VIRTIO_MMIO_CONFIG + 1, 2), 0x3322, "16-bit at 1");
    CHECK_U64(r(VIRTIO_MMIO_CONFIG + 4, 4), 0x6655, "padding reads 0");
    CHECK(warned(rd_past_config), "read past the padded window is diagnosed");
    CHECK(warned(rd_straddle), "read running past the end of the window is diagnosed");
    CHECK(warned(wr_config), "write to a device without writable fields is diagnosed");
}

static void case_shm(void)
{
    T_CASE("no shared memory regions");
    fresh(TOY_BASE);
    w(VIRTIO_MMIO_SHM_SEL, 4, 0);
    CHECK_U64(r(VIRTIO_MMIO_SHM_LEN_LOW, 4), 0xFFFFFFFF, "length low all ones");
    CHECK_U64(r(VIRTIO_MMIO_SHM_LEN_HIGH, 4), 0xFFFFFFFF, "length high all ones");
}

/* 写 0 复位：中断撤销、选择寄存器归零、队列停用 */
static void case_reset(void)
{
    T_CASE("reset");
    fresh(TOY_BASE);
    driver_start(2);
    post(0, 0, 16);
    w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 0);
    io_run();
    w(VIRTIO_MMIO_QUEUE_SEL, 4, 1);
    w(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 4, 1);
    g_irq_log[0] = 0;
    w(STATUS, 4, 0);
    CHECK_U64(r(STATUS, 4), 0, "status 0");
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 0, "interrupt status cleared");
    CHECK(!strcmp(g_irq_log, "20:0"), "line lowered: '%s'", g_irq_log);
    CHECK_U64(r(VIRTIO_MMIO_QUEUE_READY, 4), 0, "QueueSel back to 0, queue 0 stopped");
    CHECK_U64(r(VIRTIO_MMIO_DEVICE_FEATURES, 4) & 0x20, 0x20, "feature select back to word 0");
    CHECK_U64(g_toy.queues[1].enabled, 0, "queue 1 stopped");
}

/* 真实的熵设备挂在命令行描述的 IRQ 6 上，ioeventfd=off：通知走 MMIO 分发 */
static void case_rng(void)
{
    uint8_t zero[32] = { 0 };

    T_CASE("virtio-rng-mmio");
    fresh(RNG_BASE);
    driver_start(1);
    post(0, 0, 32);
    w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 0);
    CHECK_U64(io_run(), 1, "rng kicked");
    CHECK_U64(used(0)[1], 1, "request completed");
    CHECK(memcmp(g_ram + BUF, zero, 32) != 0, "buffer filled");
    CHECK(!strcmp(g_irq_log, "6:1"), "IRQ 6 raised: '%s'", g_irq_log);
    w(VIRTIO_MMIO_INTERRUPT_ACK, 4, 1);
}

/* 整机复位走设备类型的 reset，和驱动写 0 的效果一样 */
static void case_system_reset(void)
{
    T_CASE("system reset");
    fresh(RNG_BASE);
    driver_start(1);
    post(0, 0, 8);
    w(VIRTIO_MMIO_QUEUE_NOTIFY, 4, 0);
    io_run();
    virtio_rng_mmio_device_type.reset(g_rng.dev);
    CHECK_U64(r(STATUS, 4), 0, "status 0");
    CHECK_U64(r(VIRTIO_MMIO_INTERRUPT_STATUS, 4), 0, "interrupt status cleared");
    CHECK(!strcmp(g_irq_log, "6:1 6:0"), "line lowered: '%s'", g_irq_log);
}

static void case_opts(void)
{
    static const char *const bad[] = {
        "virtio-rng-mmio,discovery=dsdt", "virtio-rng-mmio,discovery=", "virtio-rng-mmio,ioeventfd=2",
    };
    struct opts o;
    void *dev;
    unsigned i;

    T_CASE("properties");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64(opts_parse(&o, "--device", bad[i], "driver"), VMM_OK, "parse %s", bad[i]);
        CHECK_U64(virtio_rng_mmio_device_type.create(&o, &dev), VMM_ERR_INVAL, "%s", bad[i]);
        opts_free(&o);
    }
    CHECK(strstr(g_last_log, "expected acpi or cmdline") || strstr(g_last_log, "ioeventfd"),
          "says why: %s", g_last_log);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;

    T_CASE("attach");
    world_init();
    case_layout();
    case_ioeventfd();
    case_identity();
    case_access();
    case_features();
    case_queues();
    case_notify();
    case_ack_pulse();
    case_config();
    case_shm();
    case_reset();
    case_rng();
    case_system_reset();
    case_opts();
    free(g_rng.dev);
    return T_SUMMARY();
}
