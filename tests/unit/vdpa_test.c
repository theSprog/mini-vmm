/* tests/unit/vdpa_test.c — 以 vhost-vdpa 设备为后端的 virtio 设备
 *
 * vhost-vdpa 字符设备换成桩：ioctl 按次序记成一串，带一个假的 status 寄存器；
 * 设备 fd 是一根管道的写端，IOTLB 消息从读端读回来。PCI transport、virtio 层
 * 和 PCI 核心都是真的，guest 的访问从 io_bus 进去，中断和 KVM 的 irqfd 挂摘
 * 换成记录。
 *
 * 判据：
 *   - vhost-vdpa 的约定（内核 drivers/vhost/vdpa.c）：先 SET_OWNER；IOTLB 用
 *     V2 消息；没有 ENABLE_AFTER_DRIVER_OK 时队列要在 DRIVER_OK 之前设置并
 *     启用；status 只能置位或整体写 0；FEATURES_OK 之后不能再 SET_FEATURES。
 *   - OASIS VirtIO 1.3 第 2.1、2.2、3.1 节：协商失败时 FEATURES_OK 读回 0，
 *     复位之后不再发通知，设备出错时置 NEEDS_RESET 并发配置变更通知。
 *   - PCI 规范第 6.8.3.5 节：被屏蔽的向量不发消息，只记 pending。
 * 真实设备上的端到端行为由 e2e 的 vhost-vdpa 套件测。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/pci_regs.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_pci.h>

#include "vmm.h"
#include "memory.h"
#include "lock.h"
#include "io/event_loop.h"
#include "devices/platform/irqchip.h"
#include "pci/pci.h"
#include "virtio/pci_transport.h"
#include "vhost/vdpa.h"
#include "harness.h"
#include "fake_mem.h"

#define BIT(n) (1ULL << (n))

/* ------------------------------------------------------------------ */
/* 日志与 KVM 的桩                                                     */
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

/* 依次追加一个记号，空格分隔 */
static void logf_(char *log, size_t cap, const char *fmt, ...)
{
    size_t n = strlen(log);
    va_list ap;

    if (n && n < cap - 1)
        log[n++] = ' ', log[n] = 0;
    va_start(ap, fmt);
    vsnprintf(log + n, cap - n, fmt, ap);
    va_end(ap);
}

/* INTx 电平、KVM_SIGNAL_MSI 的 data、irqfd 的挂摘 */
static char g_irq_log[256], g_msi_log[256], g_irqfd_log[256];

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    (void)vm; (void)gsi;
    logf_(g_irq_log, sizeof(g_irq_log), "%d", level);
    return VMM_OK;
}

int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data, const char **why)
{
    (void)vm; (void)addr; (void)why;
    logf_(g_msi_log, sizeof(g_msi_log), "%x", data);
    return VMM_OK;
}

static int g_next_gsi = 100;

int gsi_route_msi_alloc(struct vmm_vm *vm) { (void)vm; return g_next_gsi++; }

int gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data)
{
    (void)vm; (void)gsi; (void)addr; (void)data;
    return VMM_OK;
}

int gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign)
{
    (void)vm; (void)fd;
    logf_(g_irqfd_log, sizeof(g_irqfd_log), "%c%d", assign ? '+' : '-', gsi);
    return VMM_OK;
}

int kvm_ioeventfd(int vm_fd, uint64_t addr, uint32_t len, int fd, int assign)
{
    (void)vm_fd; (void)addr; (void)len; (void)fd; (void)assign;
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* guest 内存                                                          */
/* ------------------------------------------------------------------ */

#define RAM_SIZE 0x40000u
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

static int g_forbid_result = VMM_OK;
static const char *g_pinned_by;
int mem_forbid_discard(struct vmm_vm *vm, const char *who)
{
    (void)vm;
    g_pinned_by = who;
    return g_forbid_result;
}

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

/* 队列由设备处理，本进程不拷贝 guest 内存 */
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
/* 事件循环：只记下登记的 fd，io_run 模拟 I/O 线程跑一轮                */
/* ------------------------------------------------------------------ */

static struct { int fd; evl_handler_fn fn; void *opaque; } g_evl[64];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop; (void)events;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

/* 整个设备都 offloaded 时 kick 根本不登记，不该有人来改它 */
int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    abort();
}

static bool evl_has(int fd)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            return true;
    return false;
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
/* 假的 vhost-vdpa 设备                                                */
/* ------------------------------------------------------------------ */

#define NR_VQS   3
#define CFG_SIZE 10

static struct {
    int      fd;                /* 管道写端，交给 vdpa_dev_init */
    int      iotlb;             /* 管道读端 */
    uint32_t id;
    uint64_t features;
    uint64_t backend;           /* GET_BACKEND_FEATURES 的回答 */
    uint16_t vring_num;
    struct vhost_vdpa_iova_range range;
    uint8_t  status;
    uint8_t  status_or;         /* 设备自己置上的位（NEEDS_RESET） */
    bool     refuse_features;   /* FEATURES_OK 写进去不生效 */
    bool     refuse_driver_ok;
    uint8_t  cfg[CFG_SIZE];
    uint64_t set_features, set_backend;
    int      call[NR_VQS], kick[NR_VQS], config_call;
    unsigned nr_set_call;       /* SET_VRING_CALL 的次数 */
    bool     owned;
    char     log[1024];
} g_dev;

static void dev_set_status(uint8_t s)
{
    if (s == 0) {
        g_dev.status = 0;
        return;
    }
    if (g_dev.refuse_features)
        s &= (uint8_t)~VIRTIO_CONFIG_S_FEATURES_OK;
    if (g_dev.refuse_driver_ok)
        s &= (uint8_t)~VIRTIO_CONFIG_S_DRIVER_OK;
    g_dev.status = s;
}

/* 控制面查询：只回答，记一个短名字 */
static bool dev_query(unsigned long req, void *arg)
{
    switch (req) {
    case VHOST_VDPA_GET_DEVICE_ID:   *(uint32_t *)arg = g_dev.id; break;
    case VHOST_GET_FEATURES:         *(uint64_t *)arg = g_dev.features; break;
    case VHOST_GET_BACKEND_FEATURES: *(uint64_t *)arg = g_dev.backend; break;
    case VHOST_VDPA_GET_VQS_COUNT:   *(uint32_t *)arg = NR_VQS; break;
    case VHOST_VDPA_GET_VRING_NUM:   *(uint16_t *)arg = g_dev.vring_num; break;
    case VHOST_VDPA_GET_CONFIG_SIZE: *(uint32_t *)arg = CFG_SIZE; break;
    case VHOST_VDPA_GET_IOVA_RANGE:
        *(struct vhost_vdpa_iova_range *)arg = g_dev.range;
        break;
    case VHOST_VDPA_GET_STATUS:
        *(uint8_t *)arg = g_dev.status | g_dev.status_or;
        break;
    default:
        return false;
    }
    return true;
}

static void dev_config(unsigned long req, struct vhost_vdpa_config *c)
{
    if (req == VHOST_VDPA_GET_CONFIG)
        memcpy(c->buf, g_dev.cfg + c->off, c->len);
    else
        memcpy(g_dev.cfg + c->off, c->buf, c->len);
    logf_(g_dev.log, sizeof(g_dev.log), "%s:%u:%u",
          req == VHOST_VDPA_GET_CONFIG ? "GETCFG" : "SETCFG", c->off, c->len);
}

/* 改变设备状态的请求：记下名字和关键参数，作为次序判据 */
static void dev_command(unsigned long req, void *arg)
{
    const struct vhost_vring_state *st = arg;
    const struct vhost_vring_file *f = arg;
    const struct vhost_vring_addr *a = arg;
    char *log = g_dev.log;
    size_t cap = sizeof(g_dev.log);

    switch (req) {
    case VHOST_SET_OWNER:      logf_(log, cap, "OWNER"); break;
    case VHOST_SET_FEATURES:
        g_dev.set_features = *(uint64_t *)arg;
        logf_(log, cap, "FEAT");
        break;
    case VHOST_SET_BACKEND_FEATURES:
        g_dev.set_backend = *(uint64_t *)arg;
        logf_(log, cap, "BACKEND");
        break;
    case VHOST_VDPA_SET_STATUS:
        dev_set_status(*(uint8_t *)arg);
        logf_(log, cap, "STATUS:%x", *(uint8_t *)arg);
        break;
    case VHOST_VDPA_SET_CONFIG_CALL:
        g_dev.config_call = *(int *)arg;
        logf_(log, cap, "CFGCALL");
        break;
    case VHOST_SET_VRING_NUM:  logf_(log, cap, "NUM%u:%u", st->index, st->num); break;
    case VHOST_SET_VRING_BASE: logf_(log, cap, "BASE%u:%u", st->index, st->num); break;
    case VHOST_SET_VRING_ADDR:
        logf_(log, cap, "ADDR%u:%llx/%llx/%llx", a->index,
              (unsigned long long)a->desc_user_addr, (unsigned long long)a->avail_user_addr,
              (unsigned long long)a->used_user_addr);
        break;
    case VHOST_SET_VRING_KICK:
        g_dev.kick[f->index] = f->fd;
        logf_(log, cap, "KICK%u", f->index);
        break;
    case VHOST_SET_VRING_CALL:
        g_dev.call[f->index] = f->fd;
        g_dev.nr_set_call++;
        logf_(log, cap, "CALL%u", f->index);
        break;
    case VHOST_VDPA_SET_VRING_ENABLE:
        logf_(log, cap, "EN%u:%u", st->index, st->num);
        break;
    default:
        logf_(log, cap, "?%lx", req);
        break;
    }
}

/* 这个 iova 的映射被内核拒绝，如同钉住的页超过了 RLIMIT_MEMLOCK。0 表示都接受，REFUSE_ALL 表示都拒绝 */
#define REFUSE_ALL (~0ULL)
static uint64_t g_refuse_iova;

ssize_t write(int fd, const void *buf, size_t n)
{
    const struct vhost_msg_v2 *m = buf;

    if (g_refuse_iova && fd == g_dev.fd && n == sizeof(*m) &&
        m->iotlb.type == VHOST_IOTLB_UPDATE &&
        (m->iotlb.iova == g_refuse_iova || g_refuse_iova == REFUSE_ALL)) {
        errno = ENOMEM;
        return -1;
    }
    return syscall(SYS_write, fd, buf, n);
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd != g_dev.fd) {
        errno = ENOTTY;
        return -1;
    }
    /* vhost-vdpa 拒绝的调用：没有 owner 时的一切、FEATURES_OK 之后改
     * feature、不经复位清掉 status 位 */
    if (req == VHOST_SET_OWNER)
        g_dev.owned = true;
    if (!g_dev.owned ||
        (req == VHOST_SET_FEATURES && (g_dev.status & VIRTIO_CONFIG_S_FEATURES_OK)) ||
        (req == VHOST_VDPA_SET_STATUS && *(uint8_t *)arg &&
         (g_dev.status & ~*(uint8_t *)arg))) {
        logf_(g_dev.log, sizeof(g_dev.log), "REFUSED:%lx", req);
        errno = req == VHOST_SET_FEATURES ? EBUSY : EINVAL;
        return -1;
    }
    if (dev_query(req, arg))
        return 0;
    if (req == VHOST_VDPA_GET_CONFIG || req == VHOST_VDPA_SET_CONFIG)
        dev_config(req, arg);
    else
        dev_command(req, arg);
    return 0;
}

/* 新的一台设备：net 类型、提供 BATCH 和 PERSIST、IOVA 覆盖全部地址 */
static void dev_fresh(void)
{
    int p[2];

    if (g_dev.fd > 0) {
        close(g_dev.fd);
        close(g_dev.iotlb);
    }
    memset(&g_dev, 0, sizeof(g_dev));
    if (pipe2(p, O_NONBLOCK | O_CLOEXEC))
        abort();
    g_dev.iotlb = p[0];
    g_dev.fd = p[1];
    g_dev.id = VIRTIO_ID_NET;
    g_dev.features = BIT(0) | BIT(5) | BIT(55) | BIT(VIRTIO_F_VERSION_1) |
                     BIT(VIRTIO_RING_F_EVENT_IDX) | BIT(VIRTIO_F_ACCESS_PLATFORM) |
                     BIT(VIRTIO_F_ANY_LAYOUT) | BIT(VIRTIO_F_RING_PACKED) |
                     BIT(VIRTIO_F_NOTIFICATION_DATA) | BIT(VIRTIO_F_RING_RESET);
    g_dev.backend = BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) | BIT(VHOST_BACKEND_F_IOTLB_BATCH) |
                    BIT(VHOST_BACKEND_F_IOTLB_PERSIST);
    g_dev.vring_num = 256;
    g_dev.range.last = ~0ULL;
    memcpy(g_dev.cfg, "\x52\x54\x00\x12\x34\x56\x01\x00\x01\x00", CFG_SIZE);
    g_nr_slots = 1;
    g_slots[0] = (struct vmm_mem_slot){ .gpa = 0, .size = RAM_SIZE, .hva = g_ram };
    g_nr_ranges = 0;
    g_listeners = NULL;
    g_nr_evl = 0;
}

/* 读出一条 IOTLB 消息，没有时 type 为 0 */
static struct vhost_msg_v2 iotlb_next(void)
{
    struct vhost_msg_v2 m = { 0 };

    if (read(g_dev.iotlb, &m, sizeof(m)) != (ssize_t)sizeof(m))
        memset(&m, 0, sizeof(m));
    return m;
}

#define CHECK_LOG(got, want, what)                                            \
    CHECK(!strcmp((got), (want)), "%s\n       got  \"%s\"\n       want \"%s\"",   \
          what, got, want)

/* ------------------------------------------------------------------ */
/* guest 视角                                                          */
/* ------------------------------------------------------------------ */

static struct vmm_vm     g_vm;
static struct vmm_vcpu   g_vcpu;
static struct pci_bus    g_bus;
static struct virtio_pci g_vp;
static struct vdpa_dev   g_v;
static char              g_gsi_router;  /* 只要 vm->gsi 非空，PCI 核心就走 irqfd */

#define SLOT 1

static uint32_t cfg_r(int reg, uint32_t size)
{
    uint32_t a = 0x80000000u | SLOT << 11 | ((uint32_t)reg & 0xFC), v = 0;

    io_bus_dispatch_pio(&g_vcpu, 0xCF8, true, 4, 1, (uint8_t *)&a);
    io_bus_dispatch_pio(&g_vcpu, (uint16_t)(0xCFC + (reg & 3)), false, size, 1, (uint8_t *)&v);
    return v;
}

static void cfg_w(int reg, uint32_t size, uint32_t v)
{
    uint32_t a = 0x80000000u | SLOT << 11 | ((uint32_t)reg & 0xFC);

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

static uint32_t bar1_r(uint32_t off)
{
    uint32_t v = 0;

    io_bus_dispatch_mmio(&g_vcpu, bar(1) + off, false, 4, (uint8_t *)&v);
    return v;
}

static int msix_cap(void)
{
    int at;

    for (at = (int)cfg_r(PCI_CAPABILITY_LIST, 1); at; at = (int)cfg_r(at + 1, 1))
        if ((int)cfg_r(at, 1) == PCI_CAP_ID_MSIX)
            return at;
    return 0;
}

#define STATUS     VIRTIO_PCI_COMMON_STATUS
#define S_FEAT_OK  0x0Bu                /* ACKNOWLEDGE|DRIVER|FEATURES_OK */
#define S_RUNNING  0x0Fu
#define DEV_CFG(o) (VIRTIO_PCI_DEVICE_OFF + (o))
#define RING(qi, part)  (0x1000u + 0x4000u * (qi) + 0x1000u * (part))

/* guest 接受的 feature：设备提供的子集 */
#define GUEST_FEATURES (BIT(0) | BIT(VIRTIO_RING_F_EVENT_IDX) | BIT(VIRTIO_F_VERSION_1))

static void accept(uint64_t f)
{
    w(STATUS, 1, 0);
    w(STATUS, 1, 1);
    w(STATUS, 1, 3);
    w(VIRTIO_PCI_COMMON_GFSELECT, 4, 0);
    w(VIRTIO_PCI_COMMON_GF, 4, (uint32_t)f);
    w(VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
    w(VIRTIO_PCI_COMMON_GF, 4, (uint32_t)(f >> 32));
    w(STATUS, 1, S_FEAT_OK);
}

static void queue_setup(unsigned qi)
{
    unsigned p;

    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
    for (p = 0; p < 3; p++) {
        w(VIRTIO_PCI_COMMON_Q_DESCLO + 8 * p, 4, RING(qi, p));
        w(VIRTIO_PCI_COMMON_Q_DESCHI + 8 * p, 4, 0);
    }
    w(VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
}

static void queue_vector(unsigned qi, uint16_t v)
{
    w(VIRTIO_PCI_COMMON_Q_SELECT, 2, qi);
    w(VIRTIO_PCI_COMMON_Q_MSIX, 2, v);
}

/* 协商，队列 0 和 1 映射到向量 v0、v1 并启用（队列 2 不用），DRIVER_OK。
 * 向量要在协商之后映射：协商从复位开始，复位把向量清回 NO_VECTOR */
static void driver_start_vec(uint16_t v0, uint16_t v1)
{
    accept(GUEST_FEATURES);
    queue_vector(0, v0);
    queue_vector(1, v1);
    queue_setup(0);
    queue_setup(1);
    w(STATUS, 1, S_RUNNING);
}

static void driver_start(void)
{
    driver_start_vec(VIRTIO_MSI_NO_VECTOR, VIRTIO_MSI_NO_VECTOR);
}

static void msix_on(void)
{
    unsigned i;

    for (i = 0; i <= NR_VQS; i++) {
        bar1_w(16 * i, 0xFEE00000u);
        bar1_w(16 * i + 4, 0);
        bar1_w(16 * i + 8, 0x40 + i);
        bar1_w(16 * i + 12, 0);
    }
    cfg_w(msix_cap() + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
}

static void signal_fd(int fd)
{
    uint64_t one = 1;

    if (write(fd, &one, sizeof(one)) != sizeof(one))
        abort();
}

/* eventfd 的计数，读完清零 */
static uint64_t drain(int fd)
{
    uint64_t n = 0;

    if (read(fd, &n, sizeof(n)) != sizeof(n))
        return 0;
    return n;
}

/* 复位设备、关掉 MSI-X、清空记录 */
static void fresh(void)
{
    unsigned qi;

    w(STATUS, 1, 0);
    cfg_w(msix_cap() + PCI_MSIX_FLAGS, 2, 0);
    while (io_run())
        ;
    for (qi = 0; qi < NR_VQS; qi++)
        drain(g_v.vd.queues[qi].kick_fd);
    while (iotlb_next().type)
        ;
    g_irq_log[0] = g_msi_log[0] = g_irqfd_log[0] = g_dev.log[0] = 0;
    g_dev.refuse_features = g_dev.refuse_driver_ok = false;
    g_dev.status_or = 0;
}

static int init_dev(void)
{
    memset(&g_v, 0, sizeof(g_v));
    return vdpa_dev_init(&g_v, g_dev.fd, VIRTIO_ID_NET, "vdpa-test", &g_vm, NULL);
}

static void world_init(void)
{
    struct vmm_attach_ctx ctx = { .vm = &g_vm, .pci = &g_bus };

    g_vm.kvm_fd = g_vm.vm_fd = -1;
    g_vm.mem.ram_fd = -1;
    g_vm.gsi = (struct gsi_router *)&g_gsi_router;
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    g_vcpu.vm = &g_vm;
    g_vcpu.fd = -1;
    CHECK_U64(pci_bus_init(&g_bus, &g_vm), VMM_OK, "pci_bus_init");
    dev_fresh();
    CHECK_U64(init_dev(), VMM_OK, "vdpa_dev_init");
    g_vp.ioeventfd = g_vp.irqfd = true;
    CHECK_U64(virtio_pci_attach(&g_vp, &g_v.vd, &ctx), VMM_OK, "attach");
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    fresh();
}

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

/* 打开时就该拒绝的设备和内存 */
static void case_open_refusals(void)
{
    T_CASE("open refusals");
    g_last_log[0] = 0;
    CHECK_U64(vdpa_dev_open(&g_v, "/nonexistent/vhost-vdpa", VIRTIO_ID_NET, "t", &g_vm, NULL),
              VMM_ERR_INVAL, "anonymous guest RAM is refused");
    CHECK(strstr(g_last_log, "--mem-backend memfd"), "the error names the fix: %s", g_last_log);

    dev_fresh();
    g_dev.id = VIRTIO_ID_BLOCK;
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "device ID of another type");

    dev_fresh();
    g_dev.backend &= ~BIT(VHOST_BACKEND_F_IOTLB_MSG_V2);
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "no IOTLB_MSG_V2");
    CHECK_U64(g_dev.set_backend, 0, "backend features left alone");

    dev_fresh();
    g_dev.features &= ~BIT(VIRTIO_F_VERSION_1);
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "no VERSION_1");

    dev_fresh();
    g_forbid_result = VMM_ERR_INVAL;
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "a balloon gives pages away");
    CHECK_U64(iotlb_next().type, 0, "nothing was mapped");
    g_forbid_result = VMM_OK;

    dev_fresh();
    g_dev.range.first = 0x1000;
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "RAM below the IOVA range");
    CHECK_U64(iotlb_next().type, 0, "nothing was mapped");
}

static void check_update(uint64_t gpa, uint64_t size, const void *hva)
{
    struct vhost_msg_v2 m = iotlb_next();

    CHECK_U64(m.type, VHOST_IOTLB_MSG_V2, "V2 message");
    CHECK_U64(m.iotlb.type, VHOST_IOTLB_UPDATE, "UPDATE");
    CHECK_U64(m.iotlb.iova, gpa, "iova is the GPA");
    CHECK_U64(m.iotlb.size, size, "size of the slot");
    CHECK_U64(m.iotlb.uaddr, (uintptr_t)hva, "uaddr is the HVA");
    CHECK_U64(m.iotlb.perm, VHOST_ACCESS_RW, "read-write");
}

static void case_open(void)
{
    T_CASE("open");
    dev_fresh();
    g_nr_slots = 2;
    g_slots[1] = (struct vmm_mem_slot){ .gpa = 1ULL << 32, .size = 0x2000, .hva = g_ram + 0x1000 };
    CHECK_U64(init_dev(), VMM_OK, "init");
    CHECK_LOG(g_dev.log, "OWNER BACKEND CFGCALL", "owner first, nothing refused");
    CHECK_U64(g_dev.set_backend, BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) |
              BIT(VHOST_BACKEND_F_IOTLB_BATCH) | BIT(VHOST_BACKEND_F_IOTLB_PERSIST),
              "V2, batching and persistent mappings");
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_update(0, RAM_SIZE, g_ram);
    check_update(1ULL << 32, 0x2000, g_ram + 0x1000);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");
    CHECK_U64(iotlb_next().type, 0, "nothing more");
    CHECK(g_shared_with && !strcmp(g_shared_with, "vdpa-test"), "layout given to %s", g_shared_with);
    CHECK(g_pinned_by && !strcmp(g_pinned_by, "vdpa-test"), "pages pinned by %s", g_pinned_by);

    CHECK(g_v.vd.offloaded, "offloaded");
    CHECK_U64(g_v.vd.nr_queues, NR_VQS, "queue count from the device");
    CHECK_U64(g_v.vd.queue_size, 256, "queue size from the device");
    CHECK_U64(g_v.vd.config_len, CFG_SIZE, "config size from the device");
    /* 设备类型的位照转；环的位只转 transport 不必配合的；ACCESS_PLATFORM
     * 留在本进程和设备之间 */
    CHECK_U64(g_v.vd.dev_features, BIT(0) | BIT(5) | BIT(55) | BIT(VIRTIO_F_VERSION_1) |
              BIT(VIRTIO_RING_F_EVENT_IDX), "offered features");
    CHECK_U64(g_nr_evl, NR_VQS + 1, "a relay eventfd per queue and one for config");
    CHECK_U64(g_dev.config_call, g_v.config_fd, "config call is the relay");

    dev_fresh();
    g_dev.backend &= ~BIT(VHOST_BACKEND_F_IOTLB_BATCH);
    g_dev.vring_num = 200;
    CHECK_U64(init_dev(), VMM_OK, "init without batching");
    CHECK_U64(g_dev.set_backend, BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) |
              BIT(VHOST_BACKEND_F_IOTLB_PERSIST), "batching not asked for");
    check_update(0, RAM_SIZE, g_ram);
    CHECK_U64(iotlb_next().type, 0, "no batch markers");
    CHECK(g_v.iotlb_persist, "mappings survive a reset");
    CHECK_U64(g_v.vd.queue_size, 128, "rounded down to a power of 2");
}

/* VDUSE 这样的设备：只有 MSG_V2 和 BATCH */
static void case_not_persistent(void)
{
    T_CASE("a device whose mappings do not survive a reset is accepted");
    dev_fresh();
    g_dev.backend &= ~BIT(VHOST_BACKEND_F_IOTLB_PERSIST);
    CHECK_U64(init_dev(), VMM_OK, "init");
    CHECK_U64(g_dev.set_backend, BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) |
              BIT(VHOST_BACKEND_F_IOTLB_BATCH), "nothing asked for that is not offered");
    CHECK(!g_v.iotlb_persist, "the driver of the device knows");
}

static void check_invalidate(uint64_t gpa, uint64_t size)
{
    struct vhost_msg_v2 m = iotlb_next();

    CHECK_U64(m.iotlb.type, VHOST_IOTLB_INVALIDATE, "INVALIDATE");
    CHECK_U64(m.iotlb.iova, gpa, "iova");
    CHECK_U64(m.iotlb.size, size, "size");
}

#define BLK 0x1000u
#define REGION (1ULL << 32)

/* 第 i 块插着，hva 从 g_ram + 0x10000 开始 */
static struct mem_range blocks(unsigned i, unsigned n)
{
    return (struct mem_range){ .gpa = REGION + i * BLK, .len = n * BLK, .block = BLK,
                               .hva = g_ram + 0x10000 + i * BLK };
}

static void case_hotplug(void)
{
    T_CASE("pluggable memory: what is plugged at the start is mapped block by block");
    dev_fresh();
    g_nr_slots = 2;
    g_slots[1] = (struct vmm_mem_slot){ .gpa = REGION, .size = 8 * BLK, .hva = g_ram + 0x10000 };
    g_ranges[0] = (struct mem_range){ .gpa = 0, .len = RAM_SIZE, .hva = g_ram };
    g_ranges[1] = blocks(1, 2);
    g_nr_ranges = 2;
    CHECK_U64(init_dev(), VMM_OK, "init");
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_update(0, RAM_SIZE, g_ram);
    check_update(REGION + BLK, BLK, g_ram + 0x11000);
    check_update(REGION + 2 * BLK, BLK, g_ram + 0x12000);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");

    T_CASE("blocks plugged later are mapped, one map per block");
    g_ranges[1] = blocks(1, 4);
    CHECK_U64(fake_mem_changed(REGION + 3 * BLK, 2 * BLK, BLK, true), VMM_OK, "plugged");
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_update(REGION + 3 * BLK, BLK, g_ram + 0x13000);
    check_update(REGION + 4 * BLK, BLK, g_ram + 0x14000);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");
    CHECK_U64(iotlb_next().type, 0, "nothing more");

    T_CASE("unplugged blocks are unmapped");
    g_ranges[1] = blocks(1, 1);
    CHECK_U64(fake_mem_changed(REGION + 2 * BLK, 3 * BLK, BLK, false), VMM_OK, "unplugged");
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_invalidate(REGION + 2 * BLK, 3 * BLK);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");
    CHECK_U64(iotlb_next().type, 0, "nothing more");

    T_CASE("a map that the kernel refuses: the blocks before it are unmapped again");
    g_ranges[1] = blocks(1, 4);
    g_refuse_iova = REGION + 3 * BLK;
    CHECK(fake_mem_changed(REGION + 2 * BLK, 3 * BLK, BLK, true) != VMM_OK, "refused");
    g_refuse_iova = 0;
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_update(REGION + 2 * BLK, BLK, g_ram + 0x12000);
    check_invalidate(REGION + 2 * BLK, 3 * BLK);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");
    CHECK_U64(iotlb_next().type, 0, "nothing more");

    T_CASE("a region beyond the IOVA range is refused at the start, not at the first plug");
    dev_fresh();
    g_nr_slots = 2;
    g_ranges[0] = (struct mem_range){ .gpa = 0, .len = RAM_SIZE, .hva = g_ram };
    g_nr_ranges = 1;
    g_dev.range.last = REGION + 7 * BLK;
    CHECK_U64(init_dev(), VMM_ERR_INVAL, "the last block does not fit");
}

/* ------------------------------------------------------------------ */
/* 协商与启动                                                          */
/* ------------------------------------------------------------------ */

static void case_features(void)
{
    T_CASE("features");
    fresh();
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 0);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), BIT(0) | BIT(5) | BIT(VIRTIO_RING_F_EVENT_IDX),
              "features 0..31");
    w(VIRTIO_PCI_COMMON_DFSELECT, 4, 1);
    CHECK_U64(r(VIRTIO_PCI_COMMON_DF, 4), BIT(VIRTIO_F_VERSION_1 - 32) | BIT(55 - 32),
              "features 32..63");

    /* INDIRECT_DESC 由环的处理方实现，设备没提供就不能接受 */
    accept(GUEST_FEATURES | BIT(VIRTIO_RING_F_INDIRECT_DESC));
    CHECK_U64(r(STATUS, 1), 3, "FEATURES_OK refused");
    CHECK_LOG(g_dev.log, "STATUS:0", "the device is not asked");

    fresh();
    accept(GUEST_FEATURES);
    CHECK_U64(r(STATUS, 1), S_FEAT_OK, "FEATURES_OK");
    CHECK_LOG(g_dev.log, "STATUS:0 FEAT STATUS:b", "features, then status");
    CHECK_U64(g_dev.set_features, GUEST_FEATURES | BIT(VIRTIO_F_ACCESS_PLATFORM),
              "ACCESS_PLATFORM confirmed to the device");

    fresh();
    g_dev.refuse_features = true;
    accept(GUEST_FEATURES);
    CHECK_U64(r(STATUS, 1), 3, "the device refused, so does the guest-visible status");
}

static void case_driver_ok(void)
{
    char want[512];

    T_CASE("DRIVER_OK");
    fresh();
    driver_start();
    CHECK_U64(r(STATUS, 1), S_RUNNING, "running");
    snprintf(want, sizeof(want),
             "STATUS:0 FEAT STATUS:b "
             "NUM0:256 BASE0:0 ADDR0:%x/%x/%x KICK0 CALL0 EN0:1 "
             "NUM1:256 BASE1:0 ADDR1:%x/%x/%x KICK1 CALL1 EN1:1 STATUS:f",
             RING(0, 0), RING(0, 1), RING(0, 2), RING(1, 0), RING(1, 1), RING(1, 2));
    CHECK_LOG(g_dev.log, want, "queues set up and enabled before DRIVER_OK, queue 2 untouched");
    CHECK_U64(g_dev.kick[0], g_v.vd.queues[0].kick_fd, "kick is the ioeventfd eventfd");
    CHECK_U64(g_dev.call[0], g_v.call[0].relay_fd, "MSI-X off: interrupts are relayed");
    CHECK(!evl_has(g_v.vd.queues[0].kick_fd), "the I/O thread does not poll kick eventfds");

    /* MMIO 路径上的通知也写到同一个 eventfd，由设备取走 */
    CHECK_U64(drain(g_v.vd.queues[0].kick_fd), 1, "the device looks at the ring when it starts");
    w(VIRTIO_PCI_NOTIFY_OFF, 2, 0);
    CHECK_U64(drain(g_v.vd.queues[0].kick_fd), 1, "kick reached the device's eventfd");

    fresh();
    g_dev.refuse_driver_ok = true;
    driver_start();
    CHECK_U64(r(STATUS, 1), S_RUNNING | VIRTIO_CONFIG_S_NEEDS_RESET,
              "a device that does not start makes the guest reset");
}

/* ------------------------------------------------------------------ */
/* 中断                                                                */
/* ------------------------------------------------------------------ */

static void case_relay_intx(void)
{
    T_CASE("relay over INTx");
    fresh();
    driver_start();
    signal_fd(g_v.call[0].relay_fd);
    io_run();
    CHECK_LOG(g_irq_log, "1", "INTx raised");
    CHECK_U64(r(VIRTIO_PCI_ISR_OFF, 1), 1, "queue interrupt in ISR");

    /* 复位之前设备写的中转计数，复位之后才被 I/O 线程读到 */
    g_irq_log[0] = 0;
    signal_fd(g_v.call[1].relay_fd);
    w(STATUS, 1, 0);
    CHECK(strstr(g_dev.log, "STATUS:0") != NULL, "reset reached the device");
    io_run();
    CHECK_LOG(g_irq_log, "", "no notification after reset");
}

static void case_irqfd(void)
{
    int fd;

    T_CASE("irqfd");
    fresh();
    msix_on();
    driver_start_vec(1, VIRTIO_MSI_NO_VECTOR);
    fd = pci_msix_irqfd(&g_vp.pci, 1);
    CHECK(fd >= 0 && fd != g_v.call[0].relay_fd, "entry 1 has an irqfd");
    CHECK_U64(g_dev.call[0], fd, "queue 0 interrupts go straight to KVM");
    CHECK_U64(g_dev.call[1], g_v.call[1].relay_fd, "no vector: relayed");

    /* 屏蔽：换回中转，设备的中断变成 pending */
    bar1_w(16 * 1 + 12, PCI_MSIX_ENTRY_CTRL_MASKBIT);
    CHECK_U64(g_dev.call[0], g_v.call[0].relay_fd, "masked: relayed");
    signal_fd(g_v.call[0].relay_fd);
    io_run();
    CHECK_LOG(g_msi_log, "", "nothing sent while masked");
    CHECK_U64(bar1_r(PCI_MSIX_BAR_PBA) & 2, 2, "pending bit set");

    /* 解除屏蔽：pending 补发进 irqfd，设备重新直接写它 */
    bar1_w(16 * 1 + 12, 0);
    CHECK_U64(g_dev.call[0], fd, "unmasked: irqfd again");
    CHECK_U64(drain(fd), 1, "pending sent through the irqfd");
    CHECK_U64(bar1_r(PCI_MSIX_BAR_PBA) & 2, 0, "pending cleared");

    /* 结果没变时不重复下发 */
    {
        unsigned n = g_dev.nr_set_call;

        queue_vector(0, 1);
        CHECK_U64(g_dev.nr_set_call, n, "same fd is not handed over again");
    }

    /* 运行中改队列的向量：设备手上的 call 跟着换 */
    queue_vector(0, VIRTIO_MSI_NO_VECTOR);
    CHECK_U64(g_dev.call[0], g_v.call[0].relay_fd, "vector unmapped while running: relayed");
    queue_vector(0, 1);
    CHECK_U64(g_dev.call[0], fd, "vector mapped again: irqfd");

    /* MSI-X 关掉：INTx 只能经本进程 */
    cfg_w(msix_cap() + PCI_MSIX_FLAGS, 2, 0);
    CHECK_U64(g_dev.call[0], g_v.call[0].relay_fd, "MSI-X off: relayed");
}

/* 摘下期间写进 irqfd 的计数是复位之前的通知，复位时读掉，KVM 下次挂上时
 * 就不会补发 */
static void case_reset_drains_irqfd(void)
{
    int fd;

    T_CASE("reset drains irqfd");
    fresh();
    msix_on();
    fd = pci_msix_irqfd(&g_vp.pci, 2);
    CHECK(fd >= 0, "entry 2 attached");
    bar1_w(16 * 2 + 12, PCI_MSIX_ENTRY_CTRL_MASKBIT);
    signal_fd(fd);
    pci_bus_reset(&g_bus);
    CHECK_U64(drain(fd), 0, "stale count gone");
    cfg_w(PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
}

/* ------------------------------------------------------------------ */
/* 配置空间与复位                                                      */
/* ------------------------------------------------------------------ */

static void case_config(void)
{
    uint8_t gen;

    T_CASE("config");
    fresh();
    CHECK_U64(r(DEV_CFG(0), 4), 0x12005452u, "bytes 0..3 from the device");
    g_dev.cfg[6] = 0;
    CHECK_U64(r(DEV_CFG(6), 2), 0, "read is not cached");
    CHECK_U64(r(DEV_CFG(8), 4), 0x0001u, "past the end reads 0");
    CHECK(strstr(g_dev.log, "GETCFG:8:2") != NULL, "only the bytes inside are asked: %s",
          g_dev.log);
    w(DEV_CFG(6), 2, 0xBEEF);
    CHECK(strstr(g_dev.log, "SETCFG:6:2") != NULL, "write forwarded");
    CHECK_U64(g_dev.cfg[6] | g_dev.cfg[7] << 8, 0xBEEF, "device got the bytes");

    driver_start();
    gen = (uint8_t)r(VIRTIO_PCI_COMMON_CFGGENERATION, 1);
    signal_fd(g_v.config_fd);
    io_run();
    CHECK_U64((uint8_t)r(VIRTIO_PCI_COMMON_CFGGENERATION, 1), (uint8_t)(gen + 1),
              "generation bumped");
    CHECK_U64(r(VIRTIO_PCI_ISR_OFF, 1), VIRTIO_PCI_ISR_CONFIG, "config interrupt");

    g_dev.status_or = VIRTIO_CONFIG_S_NEEDS_RESET;
    signal_fd(g_v.config_fd);
    io_run();
    CHECK_U64(r(STATUS, 1), S_RUNNING | VIRTIO_CONFIG_S_NEEDS_RESET,
              "the device's NEEDS_RESET reaches the guest");
}

/* 复位转给设备，之后可以重新协商（FEATURES_OK 还在时 vhost-vdpa 拒绝
 * SET_FEATURES），队列重新交给设备 */
static void case_renegotiate(void)
{
    T_CASE("renegotiate after reset");
    fresh();
    driver_start();
    w(STATUS, 1, 0);
    g_dev.log[0] = 0;
    driver_start();
    CHECK_U64(r(STATUS, 1), S_RUNNING, "running again");
    CHECK(!strstr(g_dev.log, "REFUSED"), "nothing refused: %s", g_dev.log);
    /* 复位让设备丢掉了 call（vdpa_sim 清空队列回调），中断路由没变也要重新给 */
    CHECK(strstr(g_dev.log, "CALL0") && strstr(g_dev.log, "CALL1"),
          "call eventfds handed over again after reset: %s", g_dev.log);
    CHECK_U64(iotlb_next().type, 0, "persistent mappings are left alone");

    T_CASE("mappings that do not survive a reset are made again before the queues start");
    fresh();
    g_v.iotlb_persist = false;
    driver_start();
    CHECK_U64(r(STATUS, 1), S_RUNNING, "running");
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_BEGIN, "batch begins");
    check_invalidate(0, RAM_SIZE);          /* 内核拒绝和已有映射重叠的 UPDATE */
    check_update(0, RAM_SIZE, g_ram);
    CHECK_U64(iotlb_next().iotlb.type, VHOST_IOTLB_BATCH_END, "batch ends");
    CHECK_U64(iotlb_next().type, 0, "nothing more");

    fresh();
    g_refuse_iova = REFUSE_ALL;
    driver_start();
    g_refuse_iova = 0;
    CHECK(r(STATUS, 1) & VIRTIO_CONFIG_S_NEEDS_RESET, "status 0x%x without memory",
          r(STATUS, 1));
    CHECK(!strstr(g_dev.log, "EN0"), "no queue was started: %s", g_dev.log);
    g_v.iotlb_persist = true;
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    g_vm.mem.ram_fd = -1;

    case_open_refusals();
    case_open();
    case_not_persistent();
    case_hotplug();
    T_CASE("attach");
    world_init();
    case_features();
    case_driver_ok();
    case_relay_intx();
    case_irqfd();
    case_reset_drains_irqfd();
    case_config();
    case_renegotiate();
    return T_SUMMARY();
}
