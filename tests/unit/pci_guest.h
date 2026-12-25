/* tests/unit/pci_guest.h — PCI 设备单元测试里的 guest 一侧：总线、内存、中断和 I/O 线程
 *
 * 设备、类型表、PCI 核心和地址表都是真的，访问从 vCPU 陷出后的入口进去；只有 KVM 的中断注入、
 * guest 内存和事件循环是桩。用法：
 *
 *   PG_DEVICE(foo_device_type);     文件开头，让链接器把设备带进来
 *   pg_start("foo,prop=1");         一台新的 VM，参数和 --device 一样，设备在 slot 1
 *   pg_wr(0, off, 4, v);            写 BAR 0，走 guest 当前配置的地址
 *   v = pg_rd(0, off, 4);
 *   pg_cfg_wr(PCI_COMMAND, 2, v);   写配置空间
 *   pg_irq()                        INTx 此刻的电平
 *   g_pg_msis                       送出的 MSI 和 MSI-X 消息数，最近一条在 g_pg_msi_data
 *   g_pg_ram                        guest 内存，GPA 0 起
 *   pg_io_run();                    扮演 I/O 线程，处理已经就绪的 fd，直到没有
 *   pg_reset();                     整机复位
 */
#ifndef TEST_PCI_GUEST_H
#define TEST_PCI_GUEST_H

#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <linux/pci_regs.h>

#include "vmm.h"
#include "memory.h"
#include "reset.h"
#include "io/event_loop.h"
#include "devices/device.h"
#include "devices/platform/irqchip.h"
#include "devices/platform/gsi_route.h"
#include "pci/pci.h"
#include "harness.h"

#define PG_SLOT  1

/* 类型表里的指针不算引用，不写这一句链接器不会从库里取出设备的对象文件 */
#define PG_DEVICE(type)                                                         \
    extern const struct vmm_device_type type;                                   \
    const struct vmm_device_type *const pg_device_under_test = &type

int vmm_log_level = -1;
static char g_pg_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_pg_last_log, sizeof(g_pg_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_pg_last_log);
}

/* ---- 中断 ---- */

static bool     g_pg_line[64];
static unsigned g_pg_msis;
static uint32_t g_pg_msi_data;

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    (void)vm;
    g_pg_line[gsi] = level;
    return VMM_OK;
}

int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data, const char **why)
{
    (void)vm; (void)addr; (void)why;
    g_pg_msis++;
    g_pg_msi_data = data;
    return VMM_OK;
}

/* 只有置了 msix_irqfd 的设备用得到，那时数的是写进 eventfd 的次数，见 pci_msix_irqfd */
int gsi_route_msi_alloc(struct vmm_vm *vm) { static int gsi = 24; (void)vm; return gsi++; }
int gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data)
{
    (void)vm; (void)gsi; (void)addr; (void)data;
    return VMM_OK;
}
int gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign)
{
    (void)vm; (void)gsi; (void)fd; (void)assign;
    return VMM_OK;
}

static inline bool pg_irq(void) { return g_pg_line[pci_intx_gsi(PG_SLOT, 1)]; }

/* ---- guest 内存 ---- */

static uint8_t g_pg_ram[1u << 20] __attribute__((aligned(4096)));

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{
    (void)vm;
    if (!len)
        return GPA_ERR_ZERO_LEN;
    if (gpa > sizeof(g_pg_ram) || len > sizeof(g_pg_ram) - gpa)
        return GPA_ERR_PAST_END;
    *hva = g_pg_ram + gpa;
    return GPA_OK;
}

const char *gpa_status_str(enum gpa_status st) { return st == GPA_OK ? "ok" : "rejected"; }

int mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len)
{
    void *p;

    if (gpa_to_hva(vm, gpa, len, &p) != GPA_OK)
        return VMM_ERR_GUEST;
    memcpy(dst, p, len);
    return VMM_OK;
}

int mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len)
{
    void *p;

    if (gpa_to_hva(vm, gpa, len, &p) != GPA_OK)
        return VMM_ERR_GUEST;
    memcpy(p, src, len);
    return VMM_OK;
}

/* ---- I/O 线程 ---- */

static struct { int fd; uint32_t events; evl_handler_fn fn; void *opaque; } g_pg_evl[16];
static unsigned g_pg_nr_evl;

int evl_add(struct event_loop *l, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)l;
    if (g_pg_nr_evl == sizeof(g_pg_evl) / sizeof(g_pg_evl[0]))
        return VMM_ERR_NOMEM;
    g_pg_evl[g_pg_nr_evl].fd = fd;
    g_pg_evl[g_pg_nr_evl].events = events;
    g_pg_evl[g_pg_nr_evl].fn = fn;
    g_pg_evl[g_pg_nr_evl++].opaque = opaque;
    return VMM_OK;
}

static inline void pg_io_run(void)
{
    unsigned i, rounds = 0;
    bool ran;

    do {
        ran = false;
        for (i = 0; i < g_pg_nr_evl; i++) {
            struct pollfd p = { .fd = g_pg_evl[i].fd, .events = (short)g_pg_evl[i].events };

            if (poll(&p, 1, 0) == 1) {
                g_pg_evl[i].fn(g_pg_evl[i].opaque, p.fd, (uint32_t)p.revents);
                ran = true;
            }
        }
    } while (ran && ++rounds < 1000);
    CHECK(!ran, "the device keeps an fd ready for ever");
}

/* ---- VM 和总线 ---- */

static struct vmm_vm     g_pg_vm;
static struct vmm_vcpu   g_pg_vcpu;
static struct pci_bus    g_pg_bus;
static struct vmm_device g_pg_dev;
static void (*g_pg_reset)(void *);
static void  *g_pg_reset_arg;

int vmm_register_reset(struct vmm_vm *vm, const char *name, vmm_reset_fn fn, void *opaque)
{
    (void)vm; (void)name;
    g_pg_reset = fn;
    g_pg_reset_arg = opaque;
    return VMM_OK;
}

static inline void pg_start(const char *arg)
{
    struct vmm_attach_ctx ctx = { .vm = &g_pg_vm, .pci = &g_pg_bus };

    if (g_pg_dev.type) {
        vmm_device_free_props(&g_pg_dev);
        free(g_pg_dev.dev);
    }
    memset(&g_pg_dev, 0, sizeof(g_pg_dev));
    memset(&g_pg_vm, 0, sizeof(g_pg_vm));
    memset(&g_pg_vcpu, 0, sizeof(g_pg_vcpu));
    memset(&g_pg_bus, 0, sizeof(g_pg_bus));
    memset(g_pg_line, 0, sizeof(g_pg_line));
    memset(g_pg_ram, 0, sizeof(g_pg_ram));
    g_pg_msis = g_pg_nr_evl = 0;
    g_pg_reset = NULL;
    g_pg_vm.kvm_fd = g_pg_vm.vm_fd = g_pg_vcpu.fd = -1;
    g_pg_vcpu.vm = &g_pg_vm;
    if (pci_bus_init(&g_pg_bus, &g_pg_vm) != VMM_OK ||
        vmm_device_parse(arg, &g_pg_dev, false) != VMM_OK ||
        vmm_device_attach(&g_pg_dev, &ctx) != VMM_OK || !g_pg_bus.devs[PG_SLOT]) {
        printf("  FAIL cannot start \"%s\": %s\n", arg, g_pg_last_log);
        exit(1);
    }
}

/* 和 VMM 一样，总线先于设备复位 */
static inline void pg_reset(void)
{
    pci_bus_reset(&g_pg_bus);
    if (g_pg_reset)
        g_pg_reset(g_pg_reset_arg);
}

static inline uint32_t pg_cfg_rd(uint16_t reg, uint32_t size)
{
    return pci_cfg_read(&g_pg_bus, 0, PG_SLOT << 3, reg, size);
}

static inline void pg_cfg_wr(uint16_t reg, uint32_t size, uint32_t v)
{
    pci_cfg_write(&g_pg_bus, 0, PG_SLOT << 3, reg, size, v);
}

/* 访问 BAR bar 里的 off。没有设备响应时读到全 1，和真实的总线一样 */
static inline void pg_access(unsigned bar, uint64_t off, bool write, uint32_t size, void *data)
{
    uint32_t v = pg_cfg_rd((uint16_t)(PCI_BASE_ADDRESS_0 + 4 * bar), 4);

    if (v & PCI_BASE_ADDRESS_SPACE_IO)
        io_bus_dispatch_pio(&g_pg_vcpu, (uint16_t)((v & PCI_BASE_ADDRESS_IO_MASK) + off), write,
                            size, 1, data);
    else
        io_bus_dispatch_mmio(&g_pg_vcpu, (v & PCI_BASE_ADDRESS_MEM_MASK) + off, write, size, data);
}

static inline uint64_t pg_rd(unsigned bar, uint64_t off, uint32_t size)
{
    uint64_t v = 0;

    pg_access(bar, off, false, size, &v);
    return v;
}

static inline void pg_wr(unsigned bar, uint64_t off, uint32_t size, uint64_t v)
{
    pg_access(bar, off, true, size, &v);
}

#endif /* TEST_PCI_GUEST_H */
