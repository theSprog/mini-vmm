/* tests/unit/virtio_threads_test.c — virtio 设备在几个线程上同时工作
 *
 * 用 ThreadSanitizer 编译。链接真实的事件循环、锁、PCI 总线、virtio 核心和 PCI
 * transport，换掉的只有 guest 内存和 KVM 的 ioctl。主线程扮演 vCPU：访问寄存器时持
 * io_lock，走 io_bus_dispatch_*，和陷出后的路径一样。
 *
 * 玩具设备有四个队列：0 号和 1 号各是一组，在各自的 I/O 线程上处理；2 号也在第二组；
 * 3 号没有分组，用 io_lock 和主循环。它对每个请求先调用例给的 g_hook，再把 buffer 填满
 * FILL，中间经过几个没有锁也不是原子的变量，所以少一把锁 ThreadSanitizer 就会报告。
 *
 * 先后关系不靠延迟：要“某个线程正在等这把锁”，就看锁上登记的等待者（ranked_lock 的
 * waiting）；要“请求正处理到一半”，就让 g_hook 停在信号量上。
 *
 * 判据取自 OASIS VirtIO 1.3 第 2.1 节（status 写 0 读回 0 之后设备不再碰队列；
 * DEVICE_NEEDS_RESET）和 PCI 3.0 第 6.2.2 节（Bus Master 关着时不发起访问）。
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <linux/pci_regs.h>
#include <linux/virtio_config.h>
#include <linux/virtio_pci.h>

#include "vmm.h"
#include "lock.h"
#include "io/event_loop.h"
#include "devices/platform/irqchip.h"
#include "pci/pci.h"
#include "virtio/pci_transport.h"
#include "harness.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    if (level > vmm_log_level)
        return;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ThreadSanitizer 每报告一次就调用它，算当前用例失败。它在出问题的线程上运行，可能正打断
 * 一次 printf */
void __tsan_on_report(void *report);
void __tsan_on_report(void *report)
{
    (void)report;
    t_put("  FAIL ");
    t_put(t_case_name);
    t_put("\n       virtio_threads_test.c:0: ThreadSanitizer reported a problem\n");
    __atomic_add_fetch(&t_fails, 1, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* 桩                                                                  */
/* ------------------------------------------------------------------ */

static atomic_uint g_msi[4];        /* 按消息的 data 计数，data 就是向量号 */
static atomic_uint g_intx;

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    (void)vm; (void)gsi;
    g_intx += level != 0;
    return VMM_OK;
}

int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data, const char **why)
{
    (void)vm; (void)addr; (void)why;
    g_msi[data % 4]++;
    return VMM_OK;
}

/* 没有内核 irqchip（vm->gsi 为空），走不到 irqfd */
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
    return VMM_ERR_SYS;
}

#define RAM_SIZE 0x40000u
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{
    (void)vm;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return GPA_ERR_PAST_END;
    *hva = g_ram + gpa;
    return GPA_OK;
}
const char *gpa_status_str(enum gpa_status st) { (void)st; return "rejected"; }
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

/* ------------------------------------------------------------------ */
/* 玩具设备                                                            */
/* ------------------------------------------------------------------ */

#define NQ    4u
#define FILL  0x5A

static struct vmm_vm     g_vm;
static struct vmm_vcpu   g_vcpu;
static struct pci_bus    g_bus;
static struct virtio_pci g_vp;
static struct virtio_dev g_toy;
static struct event_loop g_main_loop, g_io[2];

static void (*_Atomic g_hook)(unsigned qi);
static atomic_uint g_served[NQ];
static bool g_busy[NQ];             /* 正在处理一个请求，由队列的锁保护 */
static bool g_started;              /* 设备类型自己的状态，driver_ok 置上，reset 清掉 */
static atomic_uint g_served_stopped;

static bool toy_handle(struct virtio_dev *vd, unsigned qi)
{
    struct vq_seg seg[2];
    struct vq_elem e = { .seg = seg, .cap = 2 };
    struct vq *q = &vd->queues[qi].vq;
    void (*hook)(unsigned);

    vq_kick_disable(q);
    if (vq_pop(q, &e) == VQ_GOT) {
        g_busy[qi] = true;
        hook = g_hook;              /* 用例先设它再投递请求 */
        if (hook)
            hook(qi);
        g_served_stopped += !g_started;
        memset(seg[0].hva, FILL, seg[0].len);
        g_busy[qi] = false;
        g_served[qi]++;
        vq_push(q, &e, seg[0].len);
        vq_flush(q);
        virtio_queue_notify(vd, qi);
        return true;                /* 一批只有一个请求 */
    }
    return !vq_broken(q) && vq_kick_enable(q);
}

static void toy_driver_ok(struct virtio_dev *vd) { (void)vd; g_started = true; }
static void toy_reset(struct virtio_dev *vd) { (void)vd; g_started = false; }

static const struct virtio_dev_ops toy_ops = {
    .handle_queue = toy_handle, .driver_ok = toy_driver_ok, .reset = toy_reset,
};

/* ------------------------------------------------------------------ */
/* guest                                                               */
/* ------------------------------------------------------------------ */

#define QSZ          16u
#define RING(qi, p)  (0x1000u * (3 * (qi) + (p)))
#define BUF_LEN      512u
#define BUF(qi, i)   (0x10000u + 0x4000u * (qi) + BUF_LEN * (i))
#define STATUS       VIRTIO_PCI_COMMON_STATUS
#define SLOT         1u

static uint64_t g_bar0, g_bar1;

static void bar_w(uint64_t gpa, uint32_t size, uint32_t v)
{
    lock_take(&g_vm.io_lock);
    io_bus_dispatch_mmio(&g_vcpu, gpa, true, size, (uint8_t *)&v);
    lock_release(&g_vm.io_lock);
}

static uint32_t bar_r(uint64_t gpa, uint32_t size)
{
    uint32_t v = 0;

    lock_take(&g_vm.io_lock);
    io_bus_dispatch_mmio(&g_vcpu, gpa, false, size, (uint8_t *)&v);
    lock_release(&g_vm.io_lock);
    return v;
}

static void w(uint32_t off, uint32_t size, uint32_t v) { bar_w(g_bar0 + off, size, v); }
static uint32_t r(uint32_t off, uint32_t size) { return bar_r(g_bar0 + off, size); }

static uint32_t cfg_r(uint16_t reg, uint32_t size)
{
    uint32_t v;

    lock_take(&g_vm.io_lock);
    v = pci_cfg_read(&g_bus, 0, SLOT << 3, reg, size);
    lock_release(&g_vm.io_lock);
    return v;
}

static void cfg_w(uint16_t reg, uint32_t size, uint32_t v)
{
    lock_take(&g_vm.io_lock);
    pci_cfg_write(&g_bus, 0, SLOT << 3, reg, size, v);
    lock_release(&g_vm.io_lock);
}

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t used(unsigned qi)
{
    return __atomic_load_n((uint16_t *)(g_ram + RING(qi, 2)) + 1, __ATOMIC_ACQUIRE);
}

/* 队列 qi 的第 i 个请求，buffer 是 len 字节 */
static void post(unsigned qi, unsigned i, uint32_t len)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d = {
        .addr = BUF(qi, i), .len = len, .flags = 2,
    };

    memcpy(g_ram + RING(qi, 0) + 16 * i, &d, 16);
    __atomic_store_n(&avail(qi)[2 + i], (uint16_t)i, __ATOMIC_RELAXED);
    __atomic_store_n(&avail(qi)[1], (uint16_t)(i + 1), __ATOMIC_RELEASE);
}

static void kick(unsigned qi) { w(VIRTIO_PCI_NOTIFY_OFF + qi * VIRTIO_PCI_NOTIFY_MULT, 2, qi); }

static void queue_setup(unsigned qi)
{
    unsigned p;

    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
    for (p = 0; p < 3; p++) {
        w(VIRTIO_PCI_COMMON_Q_DESCLO + 8 * p, 4, RING(qi, p));
        w(VIRTIO_PCI_COMMON_Q_DESCHI + 8 * p, 4, 0);
    }
    w(VIRTIO_PCI_COMMON_Q_SIZE, 2, QSZ);
    w(VIRTIO_PCI_COMMON_Q_MSIX, 2, qi);
    w(VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
}

/* 复位之后内存归驱动，直接清零。设备这时还在写的话，ThreadSanitizer 看到两边没有先后 */
static void driver_reset(void)
{
    w(STATUS, 1, 0);
    memset(g_ram, 0, sizeof(g_ram));
}

static void driver_start(void)
{
    unsigned i;

    cfg_w(PCI_COMMAND, 2, cfg_r(PCI_COMMAND, 2) | PCI_COMMAND_MASTER);
    driver_reset();
    w(STATUS, 1, 3);
    w(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
    w(VIRTIO_PCI_COMMON_GF, 4, 1);          /* VERSION_1 */
    w(STATUS, 1, 0xB);
    for (i = 0; i < NQ; i++)
        queue_setup(i);
    w(STATUS, 1, 0xF);
}

static void wait_used(unsigned qi, unsigned n)
{
    while (used(qi) != n)
        sched_yield();
}

static void wait_for_waiter(struct ranked_lock *l)
{
    while (!atomic_load(&l->waiting))
        sched_yield();
}

/* 等三个事件循环处理完此刻已经就绪的事件：在每个循环上排一个自己的事件。一批 epoll 事件
 * 之内的先后不定，第二次一定在更晚的一批里 */
static struct event_loop *const g_loops[] = { &g_main_loop, &g_io[0], &g_io[1] };
#define NLOOPS (sizeof(g_loops) / sizeof(g_loops[0]))
static int   g_barrier_fd[NLOOPS];
static sem_t g_barrier;

static void on_barrier(void *opaque, int fd, uint32_t events)
{
    uint64_t n;

    (void)opaque; (void)events;
    if (read(fd, &n, sizeof(n)) == sizeof(n))
        sem_post(&g_barrier);
}

static void settle(void)
{
    const uint64_t one = 1;
    unsigned i;

    for (i = 0; i < 2 * NLOOPS; i++) {
        if (write(g_barrier_fd[i % NLOOPS], &one, sizeof(one)) != sizeof(one))
            abort();
        sem_wait(&g_barrier);
    }
}

/* ------------------------------------------------------------------ */
/* 并行                                                                */
/* ------------------------------------------------------------------ */

static sem_t g_entered, g_go;

/* 队列 0 的请求停住，直到用例放行 */
static void hold_queue0(unsigned qi)
{
    if (qi != 0)
        return;
    sem_post(&g_entered);
    sem_wait(&g_go);
}

static void case_parallel(void)
{
    unsigned qi;

    T_CASE("a request that blocks in one group holds up nobody else");
    driver_start();
    g_hook = hold_queue0;
    post(0, 0, BUF_LEN);
    kick(0);
    sem_wait(&g_entered);
    /* 别的组、没分组的队列和寄存器访问都照常，否则停在这里 */
    for (qi = 1; qi < NQ; qi++) {
        post(qi, 0, BUF_LEN);
        kick(qi);
        wait_used(qi, 1);
        CHECK_U64(g_ram[BUF(qi, 0) + BUF_LEN - 1], FILL, "queue %u served its request", qi);
    }
    CHECK_U64(r(STATUS, 1), 0xF, "registers answer");
    CHECK_U64(used(0), 0, "the request of queue 0 is still being processed");
    sem_post(&g_go);
    wait_used(0, 1);
    g_hook = NULL;
}

/* ------------------------------------------------------------------ */
/* 停下数据面                                                          */
/* ------------------------------------------------------------------ */

static void op_reset(void)       { w(STATUS, 1, 0); }
static void op_bus_master(void)
{
    cfg_w(PCI_COMMAND, 2, cfg_r(PCI_COMMAND, 2) & (uint32_t)~PCI_COMMAND_MASTER);
}
static void op_failed(void)      { w(STATUS, 1, 0x8F); }

/* 下面几个没有对应的单次寄存器写，由 VMM 自己的控制面调用 */
#define UNDER_IO_LOCK(name, call)                                             \
    static void name(void)                                                    \
    {                                                                         \
        lock_take(&g_vm.io_lock);                                             \
        call;                                                                 \
        lock_release(&g_vm.io_lock);                                          \
    }
UNDER_IO_LOCK(op_bus_reset, pci_bus_reset(&g_bus))
UNDER_IO_LOCK(op_queue_disable, virtio_queue_disable(&g_toy, 0))
UNDER_IO_LOCK(op_device_error, virtio_device_error(&g_toy, "told to"))
UNDER_IO_LOCK(op_offload, virtio_queue_set_offloaded(&g_toy, 0, true))

static const struct { const char *name; void (*fn)(void); } g_ops[] = {
    { "a driver reset waits for the request being processed", op_reset },
    { "FAILED waits for the request being processed", op_failed },
    { "clearing Bus Master waits for the request being processed", op_bus_master },
    { "a system reset waits for the request being processed", op_bus_reset },
    { "disabling a queue waits for the request being processed", op_queue_disable },
    { "asking for a reset waits for the request being processed", op_device_error },
    { "handing a queue over waits for the request being processed", op_offload },
};

static bool g_busy_after;

static void *run_op(void *arg)
{
    void (*const *fn)(void) = arg;

    (*fn)();
    g_busy_after = g_busy[0];
    return NULL;
}

static void case_stop(void)
{
    unsigned i, before;
    pthread_t t;

    for (i = 0; i < sizeof(g_ops) / sizeof(g_ops[0]); i++) {
        T_CASE(g_ops[i].name);
        driver_start();
        g_hook = hold_queue0;
        post(0, 0, BUF_LEN);
        post(0, 1, BUF_LEN);
        before = g_served[0];
        kick(0);
        sem_wait(&g_entered);
        pthread_create(&t, NULL, run_op, (void *)&g_ops[i].fn);
        wait_for_waiter(&g_toy.groups[0].lock);
        sem_post(&g_go);
        pthread_join(t, NULL);
        settle();
        CHECK(!g_busy_after, "no request is being processed afterwards");
        CHECK_U64(g_served[0], before + 1, "the request in flight was completed, the next was not "
                                           "started");
        g_hook = NULL;
        /* 复位能从上面每一种状态恢复。offload 由设备在 reset 里收回，这里替它做 */
        lock_take(&g_vm.io_lock);
        virtio_queue_set_offloaded(&g_toy, 0, false);
        pci_bus_reset(&g_bus);
        lock_release(&g_vm.io_lock);
    }
}

/* ------------------------------------------------------------------ */
/* 出错                                                                */
/* ------------------------------------------------------------------ */

static void case_error(void)
{
    unsigned before;

    T_CASE("a broken queue stops every group and the driver sees NEEDS_RESET");
    driver_start();
    post(0, 0, RAM_SIZE);               /* 超出 guest 内存 */
    kick(0);
    while (!(r(STATUS, 1) & VIRTIO_CONFIG_S_NEEDS_RESET))
        sched_yield();
    before = g_served[1];
    post(1, 0, BUF_LEN);
    kick(1);
    driver_start();
    CHECK_U64(g_served[1], before, "the other group did not process anything");
    post(0, 0, BUF_LEN);
    kick(0);
    wait_used(0, 1);
    CHECK_U64(r(STATUS, 1), 0xF, "the device works again after the reset");

    /* I/O 线程放开组锁、等着 io_lock 报错时，驱动正好复位了设备 */
    T_CASE("an error from before a reset does not reach the device after it");
    settle();       /* 没有哪个循环还有上面留下的事要做，等 io_lock 的只会是下面这一次 */
    post(0, 1, RAM_SIZE);
    lock_take(&g_vm.io_lock);
    virtio_kick(&g_toy, 0);
    wait_for_waiter(&g_vm.io_lock);
    CHECK(!virtio_queue_live(&g_toy, 1), "no queue is processed once the error is known");
    virtio_reset(&g_toy);
    virtio_set_status(&g_toy, 3);   /* status 为 0 时报错本来就不生效，看不出旧错误还在 */
    lock_release(&g_vm.io_lock);
    settle();       /* 让它报完，否则下面 driver_start 里的复位会盖掉报错的结果 */
    CHECK_U64(r(STATUS, 1), 3, "the negotiation after the reset goes on");
    driver_start();
    post(0, 0, BUF_LEN);
    kick(0);
    wait_used(0, 1);
    CHECK_U64(r(STATUS, 1), 0xF, "the new session is healthy");
}

/* ------------------------------------------------------------------ */
/* 让出                                                                */
/* ------------------------------------------------------------------ */

static struct ranked_lock *g_contended;

static void until_contended(unsigned qi)
{
    (void)qi;
    sem_post(&g_entered);
    wait_for_waiter(g_contended);
}

/* 队列里排满请求，处理第一个时等到主线程来拿 l。主线程拿到时只该处理了这一个 */
static void check_yield(unsigned qi, struct ranked_lock *l)
{
    unsigned i, before;

    driver_start();
    settle();       /* DRIVER_OK 也会唤醒每个队列，那一次不能碰到下面的请求 */
    for (i = 0; i < QSZ; i++)
        post(qi, i, BUF_LEN);
    before = g_served[qi];
    g_contended = l;
    g_hook = until_contended;
    kick(qi);
    sem_wait(&g_entered);
    lock_take(&g_vm.io_lock);
    virtio_pause(&g_toy);
    i = g_served[qi] - before;
    g_hook = NULL;
    virtio_resume(&g_toy);
    lock_release(&g_vm.io_lock);
    CHECK_U64(i, 1, "batches that ran before the waiting thread got the lock");
    wait_used(qi, QSZ);
}

static void case_yield(void)
{
    T_CASE("a thread waiting for a group gets in between two batches");
    check_yield(0, &g_toy.groups[0].lock);
    T_CASE("a thread waiting for the I/O lock gets in between two batches");
    check_yield(3, &g_vm.io_lock);
}

/* ------------------------------------------------------------------ */
/* 一起来                                                              */
/* ------------------------------------------------------------------ */

static atomic_bool g_stop;

/* 另一个 vCPU：改 MSI-X table、屏蔽、INTx Disable，读 ISR，都和处理完请求发中断的
 * I/O 线程撞在一起 */
static void *noisy_vcpu(void *arg)
{
    uint16_t msix = *(const uint16_t *)arg;
    unsigned i;

    for (i = 0; !g_stop; i++) {
        uint64_t entry = g_bar1 + PCI_MSIX_BAR_TABLE + 16 * (i % NQ);

        bar_w(entry + 12, 4, 1);
        bar_w(entry, 4, 0xFEE00000u);
        bar_w(entry + 8, 4, i % NQ);
        bar_w(entry + 12, 4, 0);
        cfg_w((uint16_t)(msix + PCI_MSIX_FLAGS), 2, i & 1 ? PCI_MSIX_FLAGS_ENABLE : 0);
        cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
                              (i & 2 ? PCI_COMMAND_INTX_DISABLE : 0));
        r(VIRTIO_PCI_ISR_OFF, 1);
        cfg_r(PCI_STATUS, 2);
    }
    return NULL;
}

static void case_together(void)
{
    const unsigned rounds = 150;
    uint16_t msix = 0;
    unsigned round, qi, i, irqs, early = 0, bad = 0;
    pthread_t t;
    uint8_t at;

    T_CASE("resets, interrupts and three I/O threads at the same time");
    for (at = (uint8_t)cfg_r(PCI_CAPABILITY_LIST, 1); at; at = (uint8_t)cfg_r(at + 1, 1))
        if (cfg_r(at, 1) == PCI_CAP_ID_MSIX)
            msix = at;
    pthread_create(&t, NULL, noisy_vcpu, &msix);
    for (round = 0; round < rounds; round++) {
        driver_start();
        for (qi = 0; qi < NQ; qi++) {
            for (i = 0; i < QSZ; i++)
                post(qi, i, BUF_LEN);
            kick(qi);
        }
        /* 驱动可以在运行中重新映射向量 */
        for (qi = 0; qi < NQ; qi++) {
            w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
            w(VIRTIO_PCI_COMMON_Q_MSIX, 2, NQ - 1 - qi);
        }
        /* 让复位落在各种进度上；每隔几轮全部做完，核对内容 */
        while (used(round % NQ) < round % QSZ)
            sched_yield();
        for (qi = 0; qi < NQ && round % 4 == 0; qi++) {
            wait_used(qi, QSZ);
            for (i = 0; i < QSZ; i++)
                bad += g_ram[BUF(qi, i) + BUF_LEN - 1] != FILL;
        }
        for (qi = 0; qi < NQ; qi++)
            early += used(qi) < QSZ;
        driver_reset();
    }
    g_stop = true;
    pthread_join(t, NULL);
    CHECK_U64(bad, 0, "every buffer of a completed request is filled");
    CHECK_U64(g_served_stopped, 0, "no request was processed while the device was stopped");
    CHECK(early > 0, "some resets hit a queue with work left");
    irqs = g_intx + g_msi[0] + g_msi[1] + g_msi[2] + g_msi[3];
    CHECK(irqs > 0, "interrupts were delivered");
}

/* ------------------------------------------------------------------ */

static void setup(void)
{
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .pci = &g_bus, .loop = &g_main_loop };
    unsigned i;

    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    g_vcpu.vm = &g_vm;
    sem_init(&g_entered, 0, 0);
    sem_init(&g_go, 0, 0);
    if (evl_init(&g_main_loop) != VMM_OK || pci_bus_init(&g_bus, &g_vm) != VMM_OK)
        exit(2);
    g_toy = (struct virtio_dev){
        .name = "toy", .device_id = 42, .ops = &toy_ops, .nr_queues = NQ, .queue_size = QSZ,
        .nr_groups = 2,
    };
    for (i = 0; i < 2; i++) {
        if (evl_init(&g_io[i]) != VMM_OK)
            exit(2);
        g_toy.groups[i].loop = &g_io[i];
    }
    g_toy.queues[0].group = &g_toy.groups[0];
    g_toy.queues[1].group = &g_toy.groups[1];
    g_toy.queues[2].group = &g_toy.groups[1];
    sem_init(&g_barrier, 0, 0);
    for (i = 0; i < NLOOPS; i++) {
        g_barrier_fd[i] = eventfd(0, EFD_CLOEXEC);
        if (evl_add(g_loops[i], g_barrier_fd[i], EPOLLIN, on_barrier, NULL) != VMM_OK)
            exit(2);
    }
    if (virtio_pci_attach(&g_vp, &g_toy, &ctx) != VMM_OK)
        exit(2);
    g_bar0 = cfg_r(PCI_BASE_ADDRESS_0, 4) & ~0xFull;
    g_bar1 = cfg_r(PCI_BASE_ADDRESS_1, 4) & ~0xFull;
    for (i = 0; i < NLOOPS; i++)
        if (evl_start(g_loops[i], "io") != VMM_OK)
            exit(2);
}

/* 卡死时在当前用例上记失败并退出。不能用 T_HANG_GUARD：ThreadSanitizer 截住信号，等线程
 * 进入会阻塞的库函数时才投递，而这里的等待都是空转，SIGALRM 永远到不了处理函数 */
static void *watchdog(void *arg)
{
    (void)arg;
    sleep(30);
    t_hung(SIGALRM);
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t t;
    unsigned i;

    T_MAIN_BEGIN();
    if (pthread_create(&t, NULL, watchdog, NULL) || pthread_detach(t))
        exit(2);
    setup();
    case_parallel();
    case_stop();
    case_error();
    case_yield();
    case_together();
    for (i = 0; i < NLOOPS; i++)
        evl_stop(g_loops[i]);
    return T_SUMMARY();
}
