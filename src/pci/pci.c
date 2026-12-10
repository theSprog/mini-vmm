/* src/pci/pci.c — PCI 总线：conf1 端口、配置空间读写、BAR decode    [pci-bus]
 *
 * 设计见 include/pci/pci.h。
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <linux/pci_regs.h>

#include "vmm.h"
#include "memory.h"
#include "devices/irqchip.h"
#include "devices/gsi_route.h"
#include "pci/pci.h"

/* CONFIG_ADDRESS 的字段（PCI 3.0 第 3.2.2.3.2 节；Linux drivers/pci/pci.h
 * 的 PCI_CONF1_* 是同一套定义） */
#define CONF1_ENABLE        0x80000000u
#define CONF1_RESERVED      0x7F000000u
#define CONF1_BUS(a)        (((a) >> 16) & 0xFF)
#define CONF1_DEVFN(a)      (((a) >> 8) & 0xFF)
#define CONF1_REG(a)        ((a) & 0xFC)
/* bit 1:0 只读为 0 */
#define CONF1_WRITABLE      (~0x3u)

#define PCI_SLOT_OF(devfn)  (((devfn) >> 3) & 0x1F)
#define PCI_FUNC_OF(devfn)  ((devfn) & 0x07)

#define BAR_REG(i)          (PCI_BASE_ADDRESS_0 + 4 * (i))

/* class code 0x06 / 0x00：bridge / host bridge（PCI Code and ID Assignment
 * Spec；Linux 的 PCI_CLASS_BRIDGE_HOST 在 pci_ids.h 里，不是 UAPI） */
#define CLASS_HOST_BRIDGE   0x060000u

static void cfg_set8(struct pci_device *d, unsigned reg, uint8_t v)
{
    d->cfg[reg] = v;
}

static void cfg_set16(struct pci_device *d, unsigned reg, uint16_t v)
{
    d->cfg[reg]     = (uint8_t)v;
    d->cfg[reg + 1] = (uint8_t)(v >> 8);
}

static void cfg_set32(struct pci_device *d, unsigned reg, uint32_t v)
{
    cfg_set16(d, reg, (uint16_t)v);
    cfg_set16(d, reg + 2, (uint16_t)(v >> 16));
}

static void wmask_set16(struct pci_device *d, unsigned reg, uint16_t v)
{
    d->wmask[reg]     = (uint8_t)v;
    d->wmask[reg + 1] = (uint8_t)(v >> 8);
}

static void wmask_set32(struct pci_device *d, unsigned reg, uint32_t v)
{
    wmask_set16(d, reg, (uint16_t)v);
    wmask_set16(d, reg + 2, (uint16_t)(v >> 16));
}

static uint32_t cfg_get(const struct pci_device *d, unsigned reg, unsigned size)
{
    uint32_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++)
        v |= (uint32_t)d->cfg[reg + i] << (8 * i);
    return v;
}

static const char *bar_type_str(enum pci_bar_type t)
{
    return t == PCI_BAR_IO ? "io" : "mem";
}

/* ------------------------------------------------------------------ */
/* BAR decode                                                          */
/* ------------------------------------------------------------------ */

/* 根据 command 和 BAR 的当前值，算出这个 BAR 现在应当响应的地址。
 * 规范里 decode 只由 command 的 IO/MEM 位控制，BAR 的值是 0 也照样响应，
 * 这里不额外把 0 当作“未分配”，guest 编出什么就是什么。 */
static void bar_update(struct pci_device *d, int i)
{
    struct pci_bar *b = &d->bars[i];
    uint16_t cmd = (uint16_t)cfg_get(d, PCI_COMMAND, 2);
    uint32_t v = cfg_get(d, BAR_REG(i), 4);
    enum vmm_io_space space;
    uint64_t base;
    bool on;

    if (b->type == PCI_BAR_IO) {
        space = VMM_IO_PIO;
        on    = cmd & PCI_COMMAND_IO;
        base  = v & PCI_BASE_ADDRESS_IO_MASK;
    } else {
        space = VMM_IO_MMIO;
        on    = cmd & PCI_COMMAND_MEMORY;
        base  = v & PCI_BASE_ADDRESS_MEM_MASK;
    }
    if (on == b->mapped && (!on || base == b->base))
        return;

    vmm_io_move(d->bus->vm, space, b->io_slot, base, on ? b->size : 0);
    b->mapped = on;
    b->base   = base;
    if (b->moved)
        b->moved(b->opaque);
}

static void bars_update(struct pci_device *d)
{
    int i;

    for (i = 0; i < PCI_NUM_BARS; i++)
        if (d->bars[i].type != PCI_BAR_UNUSED)
            bar_update(d, i);
}

/* ------------------------------------------------------------------ */
/* INTx                                                                */
/* ------------------------------------------------------------------ */

/* 设备实际驱动到 INTx 线上的电平（PCI 3.0 第 6.2.2 节 Interrupt Disable、
 * 第 6.2.3 节 Interrupt Status；MSI 或 MSI-X 打开时不得使用 INTx，
 * 第 6.8.3.3 节） */
static bool intx_output(const struct pci_device *d)
{
    return d->intx_pin && d->intx_level &&
           !(cfg_get(d, PCI_COMMAND, 2) & PCI_COMMAND_INTX_DISABLE) &&
           !pci_msi_enabled(d) && !pci_msix_enabled(d);
}

/* 重新计算 d 所在那根线的电平，变了才通知 KVM */
static void intx_line_update(struct pci_bus *bus, const struct pci_device *d)
{
    int gsi = pci_intx_gsi(d->slot, d->intx_pin);
    int line = gsi - PCI_INTX_GSI_BASE;
    bool level = false;
    int s;

    for (s = 0; s < PCI_MAX_SLOTS && !level; s++) {
        const struct pci_device *o = bus->devs[s];

        if (o && o->intx_pin && pci_intx_gsi(s, o->intx_pin) == gsi)
            level = intx_output(o);
    }
    if (level == bus->intx_line[line])
        return;
    bus->intx_line[line] = level;
    irqchip_set_irq(bus->vm, gsi, level);
}

void pci_set_irq(struct pci_device *d, bool level)
{
    uint16_t st;

    if (!d->intx_pin) {
        vmm_err("pci 00:%02x.0 %s: pci_set_irq on a device without INTx",
                d->slot, d->name);
        return;
    }
    if (level == d->intx_level)
        return;
    d->intx_level = level;
    st = (uint16_t)cfg_get(d, PCI_STATUS, 2);
    st = level ? st | PCI_STATUS_INTERRUPT : st & ~PCI_STATUS_INTERRUPT;
    cfg_set16(d, PCI_STATUS, st);
    intx_line_update(d->bus, d);
}

/* ------------------------------------------------------------------ */
/* MSI                                                                 */
/* ------------------------------------------------------------------ */

#define MSI_CTRL(d)    ((unsigned)(d)->msi_cap + PCI_MSI_FLAGS)
#define MSI_ADDR(d)    ((d)->msi_cap + PCI_MSI_ADDRESS_LO)
#define MSI_ADDR_HI(d) ((d)->msi_cap + PCI_MSI_ADDRESS_HI)
#define MSI_DATA(d)    ((d)->msi_cap + PCI_MSI_DATA_64)

bool pci_bus_master_enabled(const struct pci_device *d)
{
    return cfg_get(d, PCI_COMMAND, 2) & PCI_COMMAND_MASTER;
}

bool pci_msi_enabled(const struct pci_device *d)
{
    return d->msi && (cfg_get(d, MSI_CTRL(d), 2) & PCI_MSI_FLAGS_ENABLE);
}

static uint64_t msi_addr(const struct pci_device *d)
{
    return (uint64_t)cfg_get(d, MSI_ADDR_HI(d), 4) << 32 | cfg_get(d, MSI_ADDR(d), 4);
}

/* MSI Enable 的切换记一行日志：之后每条中断走哪条路，看这一行就知道 */
static void msi_note_enable(struct pci_device *d)
{
    bool on = pci_msi_enabled(d);

    if (on == d->msi_was_enabled)
        return;
    d->msi_was_enabled = on;
    if (on)
        vmm_info("pci 00:%02x.0 %s: MSI enabled, address 0x%llx data 0x%04x",
                 d->slot, d->name, (unsigned long long)msi_addr(d),
                 cfg_get(d, MSI_DATA(d), 2));
    else
        vmm_info("pci 00:%02x.0 %s: MSI disabled, interrupts go to INT%c",
                 d->slot, d->name, d->intx_pin ? 'A' + d->intx_pin - 1 : '-');
}

/* 发一条消息，MSI 和 MSI-X 共用。what 是日志里消息的来源（"MSI" 或
 * "MSI-X entry n"）。 */
static void msi_deliver(struct pci_device *d, const char *what, uint64_t addr,
                        uint32_t data)
{
    const char *why;

    /* 消息是设备发起的内存写，Bus Master 为 0 时不能发（第 6.2.2 节） */
    if (!pci_bus_master_enabled(d))
        why = "bus master disabled";
    else if (!(why = irqchip_msi_invalid(addr, data)) &&
             irqchip_signal_msi(d->bus->vm, addr, data, &why) == VMM_OK) {
        d->msi_sent++;
        d->msi_drop_run = 0;
        return;
    }

    d->msi_dropped++;
    if (d->msi_drop_run == 0 || addr != d->msi_drop_addr || data != d->msi_drop_data) {
        d->msi_drop_addr = addr;
        d->msi_drop_data = data;
        d->msi_drop_run  = 0;
    }
    d->msi_drop_run++;
    if ((d->msi_drop_run & (d->msi_drop_run - 1)) == 0)
        vmm_warn("pci 00:%02x.0 %s: %s address 0x%llx data 0x%04x not "
                 "delivered: %s (%llu with this address/data, %llu in total)",
                 d->slot, d->name, what, (unsigned long long)addr, data, why,
                 (unsigned long long)d->msi_drop_run,
                 (unsigned long long)d->msi_dropped);
}

void pci_msi_notify(struct pci_device *d)
{
    if (!pci_msi_enabled(d)) {
        vmm_err("pci 00:%02x.0 %s: pci_msi_notify with MSI disabled",
                d->slot, d->name);
        return;
    }
    /* 数据寄存器只有 16 位，消息的高 16 位恒为 0（第 6.8.3.4 节）；
     * MME 为 0，设备不改数据的低位（第 6.8.1.6 节） */
    msi_deliver(d, "MSI", msi_addr(d), cfg_get(d, MSI_DATA(d), 2));
}

/* ------------------------------------------------------------------ */
/* MSI-X                                                               */
/* ------------------------------------------------------------------ */

#define MSIX_CTRL(d)   ((unsigned)(d)->msix_cap + PCI_MSIX_FLAGS)

bool pci_msix_enabled(const struct pci_device *d)
{
    return d->msix_vectors && (cfg_get(d, MSIX_CTRL(d), 2) & PCI_MSIX_FLAGS_ENABLE);
}

static bool msix_func_masked(const struct pci_device *d)
{
    return cfg_get(d, MSIX_CTRL(d), 2) & PCI_MSIX_FLAGS_MASKALL;
}

/* 第 6.8.3.5 节：Function Mask 为 1 时所有项都按屏蔽处理，不论各自的 Mask 位 */
static bool msix_masked(const struct pci_device *d, unsigned n)
{
    return msix_func_masked(d) || (d->msix_table[n].ctrl & PCI_MSIX_ENTRY_CTRL_MASKBIT);
}

static uint64_t msix_addr(const struct pci_msix_entry *e)
{
    return (uint64_t)e->addr_hi << 32 | e->addr_lo;
}

/* ---- MSI-X 经 irqfd，规则见 pci.h 文件头 ---- */

static void msix_irqfd_detach(struct pci_device *d, unsigned n)
{
    struct pci_msix_irqfd *f = &d->msix_irqfds[n];

    if (!f->attached)
        return;
    /* 失败也当作已摘下：eventfd 只有本进程写，摘下之后不再写它，KVM 就
     * 不会为它注入。失败的 ioctl 已带 errno 记了日志 */
    gsi_route_irqfd(d->bus->vm, f->gsi, f->fd, false);
    f->attached = false;
    vmm_dbg("pci 00:%02x.0 %s: MSI-X entry %u irqfd detached from GSI %d",
            d->slot, d->name, n, f->gsi);
}

/* 第一次该挂上时建 eventfd、分 GSI */
static int msix_irqfd_prepare(struct pci_device *d, unsigned n)
{
    struct pci_msix_irqfd *f = &d->msix_irqfds[n];
    int gsi;

    f->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (f->fd < 0) {
        vmm_err("pci 00:%02x.0 %s: MSI-X entry %u: eventfd failed: %s, "
                "the entry stays on KVM_SIGNAL_MSI", d->slot, d->name, n, strerror(errno));
        return VMM_ERR_SYS;
    }
    gsi = gsi_route_msi_alloc(d->bus->vm);
    if (gsi < 0) {
        vmm_err("pci 00:%02x.0 %s: MSI-X entry %u: no GSI for irqfd, "
                "the entry stays on KVM_SIGNAL_MSI", d->slot, d->name, n);
        close(f->fd);
        f->fd = -1;
        return gsi;
    }
    f->gsi = gsi;
    return VMM_OK;
}

/* 让第 n 项的 irqfd 跟上 table 和控制位：该挂上的把路由改成当前消息再
 * 挂上，不该挂上的摘下 */
static void msix_irqfd_sync(struct pci_device *d, unsigned n)
{
    struct pci_msix_irqfd *f = &d->msix_irqfds[n];
    const struct pci_msix_entry *e = &d->msix_table[n];
    struct vmm_vm *vm = d->bus->vm;
    uint64_t addr = msix_addr(e);

    if (!d->msix_irqfd)
        return;
    if (!pci_msix_enabled(d) || msix_masked(d, n) || irqchip_msi_invalid(addr, e->data)) {
        msix_irqfd_detach(d, n);
        return;
    }
    if (f->fd < 0 && msix_irqfd_prepare(d, n) != VMM_OK)
        return;
    if (gsi_route_msi_set(vm, f->gsi, addr, e->data) != VMM_OK) {
        msix_irqfd_detach(d, n);
        return;
    }
    if (f->attached || gsi_route_irqfd(vm, f->gsi, f->fd, true) != VMM_OK)
        return;
    f->attached = true;
    vmm_dbg("pci 00:%02x.0 %s: MSI-X entry %u irqfd attached to GSI %d, "
            "address 0x%llx data 0x%x", d->slot, d->name, n, f->gsi,
            (unsigned long long)addr, e->data);
}

static void msix_irqfd_sync_all(struct pci_device *d)
{
    unsigned n;

    for (n = 0; n < d->msix_vectors; n++)
        msix_irqfd_sync(d, n);
}

/* 写一次 eventfd，KVM 在 write 里按路由注入。计数器的上限是 2^64-2，
 * 每次注入 KVM 都会读空它，写不会因为满而失败 */
static void msix_irqfd_signal(struct pci_device *d, unsigned n)
{
    const struct pci_msix_irqfd *f = &d->msix_irqfds[n];
    uint64_t one = 1;

    if (write(f->fd, &one, sizeof(one)) != sizeof(one)) {
        d->msi_dropped++;
        vmm_err("pci 00:%02x.0 %s: MSI-X entry %u: write to irqfd %d (GSI %d) "
                "failed: %s", d->slot, d->name, n, f->fd, f->gsi, strerror(errno));
        return;
    }
    d->msi_sent++;
    d->msi_irqfd_sent++;
}

/* 按第 n 项此刻的地址和数据发一条。数据是完整的 32 位，设备不改低位
 * （第 6.8.2.8 节）。irqfd 挂着时路由就是这一项此刻的地址和数据，写
 * eventfd 即可；Bus Master 关着时仍走 msi_deliver，由它记丢弃 */
static void msix_send(struct pci_device *d, unsigned n)
{
    const struct pci_msix_entry *e = &d->msix_table[n];
    char what[32];

    if (d->msix_irqfds[n].attached && pci_bus_master_enabled(d)) {
        msix_irqfd_signal(d, n);
        return;
    }
    snprintf(what, sizeof(what), "MSI-X entry %u", n);
    msi_deliver(d, what, msix_addr(e), e->data);
}

/* 屏蔽可能刚被解除：pending 且现在没被屏蔽的项补发一条，发完清 pending
 * （第 6.8.3.5 节）。MSI-X 没打开时什么都不发，pending 留到打开之后。 */
static void msix_flush(struct pci_device *d)
{
    unsigned n;

    if (!pci_msix_enabled(d) || !d->msix_pba)
        return;
    for (n = 0; n < d->msix_vectors; n++) {
        uint64_t bit = 1ULL << n;

        if ((d->msix_pba & bit) && !msix_masked(d, n)) {
            msix_send(d, n);
            d->msix_pba &= ~bit;
        }
    }
}

void pci_msix_notify(struct pci_device *d, unsigned n)
{
    if (n >= d->msix_vectors || !pci_msix_enabled(d)) {
        vmm_err("pci 00:%02x.0 %s: pci_msix_notify(%u) with %u entries, MSI-X %s",
                d->slot, d->name, n, d->msix_vectors,
                pci_msix_enabled(d) ? "enabled" : "disabled");
        return;
    }
    if (msix_masked(d, n)) {
        d->msix_pba |= 1ULL << n;
        return;
    }
    msix_send(d, n);
}

void pci_msix_clear_pending(struct pci_device *d, unsigned n)
{
    if (n >= d->msix_vectors) {
        vmm_err("pci 00:%02x.0 %s: pci_msix_clear_pending(%u) with %u entries",
                d->slot, d->name, n, d->msix_vectors);
        return;
    }
    d->msix_pba &= ~(1ULL << n);
}

/* 复位状态：每一项都屏蔽，地址和数据为 0，没有 pending（第 6.8.2.6 至
 * 6.8.2.10 节） */
static void msix_reset(struct pci_device *d)
{
    unsigned n;

    memset(d->msix_table, 0, sizeof(d->msix_table));
    for (n = 0; n < d->msix_vectors; n++)
        d->msix_table[n].ctrl = PCI_MSIX_ENTRY_CTRL_MASKBIT;
    d->msix_pba = 0;
    d->msix_was_enabled = false;
    d->msix_bad_access_logged = false;
    for (n = 0; n < d->msix_vectors; n++)
        msix_irqfd_detach(d, n);
}

static void msix_note_enable(struct pci_device *d)
{
    bool on = pci_msix_enabled(d);

    if (on == d->msix_was_enabled)
        return;
    d->msix_was_enabled = on;
    if (on)
        vmm_info("pci 00:%02x.0 %s: MSI-X enabled, %u entries, function mask %s",
                 d->slot, d->name, d->msix_vectors, msix_func_masked(d) ? "on" : "off");
    else
        vmm_info("pci 00:%02x.0 %s: MSI-X disabled, interrupts go to INT%c",
                 d->slot, d->name, d->intx_pin ? 'A' + d->intx_pin - 1 : '-');
}

/* off 落在 table 里时返回第几项，否则返回 -1 */
static int msix_table_index(const struct pci_device *d, uint32_t off)
{
    int64_t t = (int64_t)off - PCI_MSIX_BAR_TABLE;

    if (t < 0 || t >= (int64_t)d->msix_vectors * PCI_MSIX_ENTRY_SIZE)
        return -1;
    return (int)(t / PCI_MSIX_ENTRY_SIZE);
}

/* table 和 PBA 里一个 dword 的读。off 4 字节对齐、落在 BAR 里。没有对应
 * 表项或 pending 位的地方读 0。 */
static uint32_t msix_dword_read(const struct pci_device *d, uint32_t off)
{
    int n = msix_table_index(d, off);

    if (n >= 0) {
        const struct pci_msix_entry *e = &d->msix_table[n];

        switch ((off - PCI_MSIX_BAR_TABLE) % PCI_MSIX_ENTRY_SIZE) {
        case PCI_MSIX_ENTRY_LOWER_ADDR: return e->addr_lo;
        case PCI_MSIX_ENTRY_UPPER_ADDR: return e->addr_hi;
        case PCI_MSIX_ENTRY_DATA:       return e->data;
        default:                        return e->ctrl;
        }
    }
    if (off == PCI_MSIX_BAR_PBA)
        return (uint32_t)d->msix_pba;
    if (off == PCI_MSIX_BAR_PBA + 4)
        return (uint32_t)(d->msix_pba >> 32);
    return 0;
}

/* table 里一个 dword 的写；table 以外（PBA 和空白）的写被丢弃。地址的
 * bit 1:0 只读为 0（第 6.8.2.6 节允许只读），Vector Control 只有 Mask 位
 * 可写。清 Mask 位可能让 pending 的这一项补发。 */
static void msix_dword_write(struct pci_device *d, uint32_t off, uint32_t v)
{
    int n = msix_table_index(d, off);
    struct pci_msix_entry *e;

    if (n < 0)
        return;
    e = &d->msix_table[n];
    switch ((off - PCI_MSIX_BAR_TABLE) % PCI_MSIX_ENTRY_SIZE) {
    case PCI_MSIX_ENTRY_LOWER_ADDR: e->addr_lo = v & ~0x3u; break;
    case PCI_MSIX_ENTRY_UPPER_ADDR: e->addr_hi = v; break;
    case PCI_MSIX_ENTRY_DATA:       e->data = v; break;
    default:
        e->ctrl = v & PCI_MSIX_ENTRY_CTRL_MASKBIT;
        /* 先让 irqfd 跟上，补发才会走新的路径和新的消息 */
        msix_irqfd_sync(d, (unsigned)n);
        msix_flush(d);
        return;
    }
    /* 没屏蔽时改地址或数据（规范说结果未定义），路由跟着改，免得 KVM
     * 还按旧消息注入；屏蔽着时 sync 什么都不做 */
    msix_irqfd_sync(d, (unsigned)n);
}

static bool msix_access_ok(struct pci_device *d, uint64_t off, uint32_t size,
                           bool is_write)
{
    if ((size == 4 && !(off & 3)) || (size == 8 && !(off & 7)))
        return true;
    if (!d->msix_bad_access_logged) {
        d->msix_bad_access_logged = true;
        vmm_warn("pci 00:%02x.0 %s: %u-byte MSI-X %s at BAR%u+0x%03llx %s "
                 "(table and PBA take aligned 4- or 8-byte access, logged once)",
                 d->slot, d->name, size, is_write ? "write" : "read",
                 d->msix_bar, (unsigned long long)off,
                 is_write ? "ignored" : "returns all ones");
    }
    return false;
}

/* MSI-X BAR 的回调。BAR 大小是 8 的倍数，对齐的访问不会越过结尾。 */
static int msix_bar_read(void *opaque, uint64_t off, uint32_t size, void *data)
{
    struct pci_device *d = opaque;
    uint32_t i, v;

    if (!msix_access_ok(d, off, size, false)) {
        memset(data, 0xFF, size);
        return VMM_OK;
    }
    for (i = 0; i < size; i += 4) {
        v = msix_dword_read(d, (uint32_t)off + i);
        memcpy((uint8_t *)data + i, &v, 4);
    }
    return VMM_OK;
}

static int msix_bar_write(void *opaque, uint64_t off, uint32_t size,
                          const void *data)
{
    struct pci_device *d = opaque;
    uint32_t i, v;

    if (!msix_access_ok(d, off, size, true))
        return VMM_OK;
    for (i = 0; i < size; i += 4) {
        memcpy(&v, (const uint8_t *)data + i, 4);
        msix_dword_write(d, (uint32_t)off + i, v);
    }
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* DMA                                                                 */
/* ------------------------------------------------------------------ */

static bool dma_allowed(struct pci_device *d, uint64_t gpa, size_t len,
                        const char *dir)
{
    if (pci_bus_master_enabled(d))
        return true;
    if (!d->dma_blocked_logged) {
        d->dma_blocked_logged = true;
        vmm_warn("pci 00:%02x.0 %s: DMA %s gpa 0x%llx len %zu with bus "
                 "master disabled, dropped (logged once)", d->slot, d->name,
                 dir, (unsigned long long)gpa, len);
    }
    return false;
}

int pci_dma_read(struct pci_device *d, uint64_t gpa, void *dst, size_t len)
{
    if (!dma_allowed(d, gpa, len, "read"))
        return VMM_ERR_GUEST;
    return mem_read(d->bus->vm, gpa, dst, len);
}

int pci_dma_write(struct pci_device *d, uint64_t gpa, const void *src,
                  size_t len)
{
    if (!dma_allowed(d, gpa, len, "write"))
        return VMM_ERR_GUEST;
    return mem_write(d->bus->vm, gpa, src, len);
}

int pci_dma_map(struct pci_device *d, uint64_t gpa, size_t len, void **hva)
{
    enum gpa_status st;
    void *p;

    if (!dma_allowed(d, gpa, len, "map"))
        return VMM_ERR_GUEST;
    st = gpa_to_hva(d->bus->vm, gpa, len, &p);
    if (st != GPA_OK) {
        vmm_guest_warn("pci 00:%02x.0 %s: DMA map GPA [0x%llx,+0x%zx): %s",
                       d->slot, d->name, (unsigned long long)gpa, len,
                       gpa_status_str(st));
        return VMM_ERR_GUEST;
    }
    *hva = p;
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 配置空间                                                            */
/* ------------------------------------------------------------------ */

static struct pci_device *find_dev(struct pci_bus *bus, uint8_t busno,
                                   uint8_t devfn)
{
    /* 只有 bus 0，每个 slot 只有 function 0。其余地址上没有设备应答，
     * 真实总线上表现为 master abort，读回全 1。 */
    if (busno != 0 || PCI_FUNC_OF(devfn) != 0)
        return NULL;
    return bus->devs[PCI_SLOT_OF(devfn)];
}

static bool access_ok(uint16_t reg, uint32_t size)
{
    return (size == 1 || size == 2 || size == 4) &&
           (reg & 3) + size <= 4 && reg + size <= PCI_CFG_SPACE_SIZE;
}

uint32_t pci_cfg_read(struct pci_bus *bus, uint8_t busno, uint8_t devfn,
                      uint16_t reg, uint32_t size)
{
    struct pci_device *d = find_dev(bus, busno, devfn);
    uint32_t ones = size >= 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1;

    if (!d || !access_ok(reg, size))
        return ones;
    if (d->cfg_read)
        d->cfg_read(d, reg, size);
    return cfg_get(d, reg, size);
}

void pci_cfg_write(struct pci_bus *bus, uint8_t busno, uint8_t devfn,
                   uint16_t reg, uint32_t size, uint32_t val)
{
    struct pci_device *d = find_dev(bus, busno, devfn);
    unsigned i, end;

    if (!d || !access_ok(reg, size))
        return;
    for (i = 0; i < size; i++) {
        uint8_t m = d->wmask[reg + i];
        uint8_t b = (uint8_t)(val >> (8 * i));

        d->cfg[reg + i] = (uint8_t)((d->cfg[reg + i] & ~m) | (b & m));
    }

    /* command 或任一 BAR 被写到，decode 可能变了；command 还可能改了
     * INTx Disable，设备输出到线上的电平跟着变 */
    end = reg + size;
    if ((reg < PCI_COMMAND + 2 && end > PCI_COMMAND) ||
        (reg < PCI_BASE_ADDRESS_5 + 4 && end > PCI_BASE_ADDRESS_0))
        bars_update(d);
    if (d->intx_pin && reg < PCI_COMMAND + 2 && end > PCI_COMMAND)
        intx_line_update(bus, d);
    /* MSI Enable 变了，INTx 的输出跟着变：打开时撤下线上的请求，关掉时
     * 还挂着的请求回到线上 */
    if (d->msi && reg < MSI_CTRL(d) + 2 && end > MSI_CTRL(d)) {
        msi_note_enable(d);
        if (d->intx_pin)
            intx_line_update(bus, d);
    }
    /* MSI-X Enable 同理；打开 Enable 或清 Function Mask 还可能解除屏蔽，
     * pending 的项要补发 */
    if (d->msix_vectors && reg < MSIX_CTRL(d) + 2 && end > MSIX_CTRL(d)) {
        msix_note_enable(d);
        if (d->intx_pin)
            intx_line_update(bus, d);
        msix_irqfd_sync_all(d);
        msix_flush(d);
    }
    if (d->cfg_written)
        d->cfg_written(d, reg, size);
}

/* ------------------------------------------------------------------ */
/* conf1 端口                                                          */
/* ------------------------------------------------------------------ */

/* CONFIG_ADDRESS 只认 0xCF8 上的 32 位访问。规范规定其他宽度、其他偏移
 * 的访问按普通 I/O 处理，不碰 CONFIG_ADDRESS。Linux 的 pci_check_type1()
 * 就是这么判断 conf1 存在的：先 outb 到 0xCFB，再 outl 0x80000000 到
 * 0xCF8，读回同一个值才算数。这里那条 outb 没有设备接收：写丢弃，读全 1。 */
static int conf1_addr_read(void *opaque, uint64_t off, uint32_t size,
                           void *data)
{
    struct pci_bus *bus = opaque;

    if (off == 0 && size == 4)
        memcpy(data, &bus->conf1_addr, 4);
    else
        memset(data, 0xFF, size);
    return VMM_OK;
}

static int conf1_addr_write(void *opaque, uint64_t off, uint32_t size,
                            const void *data)
{
    struct pci_bus *bus = opaque;
    uint32_t v;

    if (off == 0 && size == 4) {
        memcpy(&v, data, 4);
        bus->conf1_addr = v & CONF1_WRITABLE;
    }
    return VMM_OK;
}

/* CONFIG_ADDRESS 选中的那个 dword 是否可访问。
 *
 * bit 30:24 规范定为保留。AMD 把 bit 27:24 用作扩展寄存器号（ECS，访问
 * 256 字节以上的配置空间），Linux 在 family >= 0x10 的 AMD/海光 CPU 上
 * 默认认为 ECS 已打开（arch/x86/pci/amd_bus.c pci_io_ecs_init），guest 跑
 * 在这类 host 上时可能发出带这些位的地址。这里的设备只有 256 字节配置
 * 空间，所以保留位非 0 一律按“没有这个寄存器”处理：读全 1、写丢弃。
 * 如果忽略这些位，扩展寄存器的写会落到低 256 字节的同偏移处，改坏
 * command 或 BAR。 */
static bool conf1_selected(const struct pci_bus *bus)
{
    return (bus->conf1_addr & CONF1_ENABLE) &&
           !(bus->conf1_addr & CONF1_RESERVED);
}

/* CONFIG_DATA 是 0xCFC-0xCFF 一个 dword 窗口，访问 0xCFC + n 对应选中
 * dword 的第 n 字节。跨出这 4 个端口的访问（比如 inl 0xCFE）不是合法的
 * 配置访问，按普通 I/O 处理。 */
static int conf1_data_read(void *opaque, uint64_t off, uint32_t size,
                           void *data)
{
    struct pci_bus *bus = opaque;
    uint32_t a = bus->conf1_addr, v;

    if (!conf1_selected(bus) || off + size > 4) {
        memset(data, 0xFF, size);
        return VMM_OK;
    }
    v = pci_cfg_read(bus, CONF1_BUS(a), CONF1_DEVFN(a),
                     (uint16_t)(CONF1_REG(a) + off), size);
    memcpy(data, &v, size);
    return VMM_OK;
}

static int conf1_data_write(void *opaque, uint64_t off, uint32_t size,
                            const void *data)
{
    struct pci_bus *bus = opaque;
    uint32_t a = bus->conf1_addr, v = 0;

    if (!conf1_selected(bus) || off + size > 4)
        return VMM_OK;
    memcpy(&v, data, size);
    pci_cfg_write(bus, CONF1_BUS(a), CONF1_DEVFN(a),
                  (uint16_t)(CONF1_REG(a) + off), size, v);
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 设备注册                                                            */
/* ------------------------------------------------------------------ */

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

/* 固件的那一步：给 BAR 分配地址。MMIO 和 IO 各一个游标，按 BAR 大小
 * 自然对齐（规范要求 BAR 地址按自身大小对齐，wmask 也保证了低位写不进去）。 */
static int bar_assign(struct pci_bus *bus, struct pci_device *d, int i)
{
    struct pci_bar *b = &d->bars[i];
    uint64_t base;

    if (b->type == PCI_BAR_IO) {
        base = align_up(bus->io_next, b->size);
        if (base + b->size > PCI_IO_WINDOW_END) {
            vmm_err("pci: %s BAR%d: io window exhausted (needs 0x%x bytes)",
                    d->name, i, b->size);
            return VMM_ERR_NOMEM;
        }
        bus->io_next = (uint32_t)(base + b->size);
        cfg_set32(d, BAR_REG(i), (uint32_t)base | PCI_BASE_ADDRESS_SPACE_IO);
    } else {
        base = align_up(bus->mmio_next, b->size);
        if (base + b->size > PCI_MMIO_WINDOW_END) {
            vmm_err("pci: %s BAR%d: mmio window exhausted (needs 0x%x bytes)",
                    d->name, i, b->size);
            return VMM_ERR_NOMEM;
        }
        bus->mmio_next = base + b->size;
        cfg_set32(d, BAR_REG(i), (uint32_t)base);
    }
    vmm_info("pci 00:%02x.0 %s BAR%d [%s 0x%llx-0x%llx]", d->slot, d->name, i,
             bar_type_str(b->type), (unsigned long long)base,
             (unsigned long long)(base + b->size - 1));
    return VMM_OK;
}

static int bar_setup(struct pci_bus *bus, struct pci_device *d, int i,
                     uint16_t *cmd_mask)
{
    struct pci_bar *b = &d->bars[i];
    struct vmm_io_dev io;
    uint32_t min = b->type == PCI_BAR_IO ? 4 : 16;
    int r;

    if (b->size < min || (b->size & (b->size - 1)) ||
        (b->type == PCI_BAR_IO && b->size > 256)) {
        /* IO BAR 上限 256 字节是规范的要求（PCI 3.0 第 6.2.5.1 节） */
        vmm_err("pci: %s BAR%d: invalid %s size 0x%x", d->name, i,
                bar_type_str(b->type), b->size);
        return VMM_ERR_INVAL;
    }

    snprintf(b->name, sizeof(b->name), "%s.bar%d", d->name, i);
    memset(&io, 0, sizeof(io));
    io.name   = b->name;
    io.opaque = b->opaque;
    io.read   = b->read;
    io.write  = b->write;
    r = vmm_io_reserve(bus->vm, b->type == PCI_BAR_IO ? VMM_IO_PIO : VMM_IO_MMIO,
                       &io, &b->io_slot);
    if (r != VMM_OK)
        return r;
    b->mapped = false;
    b->base   = 0;

    /* 地址位里低于 size 的部分不可写，类型位只读：guest 写全 1 读回的
     * 就是 ~(size - 1) | 类型位，这正是大小探测要的结果。
     * IO BAR 的高 16 位也只读为 0：x86 的端口空间只有 64K。 */
    if (b->type == PCI_BAR_IO) {
        wmask_set32(d, BAR_REG(i), ~(b->size - 1) & 0xFFFFu & (uint32_t)PCI_BASE_ADDRESS_IO_MASK);
        *cmd_mask |= PCI_COMMAND_IO;
    } else {
        wmask_set32(d, BAR_REG(i), ~(b->size - 1) & (uint32_t)PCI_BASE_ADDRESS_MEM_MASK);
        *cmd_mask |= PCI_COMMAND_MEMORY;
    }
    return bar_assign(bus, d, i);
}

/* capability 链表（第 6.7 节）的排布：从 header 之后的 0x40 起依次放，
 * 每项 DWORD 对齐。*link 是上一项的 next 指针（第一项是 0x34 的 capability
 * pointer），*pos 是下一个空位。ID 和 next 指针只读（wmask 保持 0）。 */
static uint8_t cap_add(struct pci_device *d, unsigned *link, unsigned *pos,
                       uint8_t id, unsigned len)
{
    uint8_t at = (uint8_t)*pos;

    cfg_set16(d, PCI_STATUS, (uint16_t)(cfg_get(d, PCI_STATUS, 2) | PCI_STATUS_CAP_LIST));
    cfg_set8(d, *link, at);
    cfg_set8(d, at + PCI_CAP_LIST_ID, id);
    cfg_set8(d, at + PCI_CAP_LIST_NEXT, 0);
    *link = at + PCI_CAP_LIST_NEXT;
    *pos  = at + ((len + 3) & ~3u);
    return at;
}

/* 64 位、没有 per-vector masking 的 MSI capability 占 0x0E 字节：ID/next、
 * control、地址低 32 位、高 32 位、16 位数据（第 6.8.1 节图 6-9） */
#define MSI_CAP_LEN  0x0E

/* MSI capability（第 6.7、6.8.1 节），形状见 pci.h 文件头。复位值：MSI
 * 关闭、MME 为 0、地址和数据为 0。地址的 bit 1:0 只读为 0（DWORD 对齐，
 * 第 6.8.1.4 节）。MME 按规范是可写的；软件写进大于 MMC 的值时设备照样
 * 只用一个向量，数据也不改。 */
static void msi_setup(struct pci_device *d, unsigned *link, unsigned *pos)
{
    d->msi_cap = cap_add(d, link, pos, PCI_CAP_ID_MSI, MSI_CAP_LEN);
    cfg_set16(d, MSI_CTRL(d), PCI_MSI_FLAGS_64BIT);
    wmask_set16(d, MSI_CTRL(d), PCI_MSI_FLAGS_ENABLE | PCI_MSI_FLAGS_QSIZE);
    wmask_set32(d, MSI_ADDR(d), ~0x3u);
    wmask_set32(d, MSI_ADDR_HI(d), ~0u);
    wmask_set16(d, MSI_DATA(d), 0xFFFF);
}

/* MSI-X capability（第 6.8.2.1 至 6.8.2.5 节）。Table Size 编码为 N - 1；
 * table 和 PBA 都在 msix_bar 里，偏移见 pci.h 的 PCI_MSIX_BAR_*。只有
 * MSI-X Enable 和 Function Mask 可写，复位都为 0。 */
static void msix_cap_setup(struct pci_device *d, unsigned *link, unsigned *pos)
{
    d->msix_cap = cap_add(d, link, pos, PCI_CAP_ID_MSIX, PCI_CAP_MSIX_SIZEOF);
    cfg_set16(d, MSIX_CTRL(d), (uint16_t)(d->msix_vectors - 1));
    wmask_set16(d, MSIX_CTRL(d), PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    cfg_set32(d, d->msix_cap + PCI_MSIX_TABLE, PCI_MSIX_BAR_TABLE | d->msix_bar);
    cfg_set32(d, d->msix_cap + PCI_MSIX_PBA, PCI_MSIX_BAR_PBA | d->msix_bar);
}

/* 设备自己的 vendor-specific capability，布局见 pci.h 的 struct pci_vcap */
static int vcaps_setup(struct pci_device *d, unsigned *link, unsigned *pos)
{
    unsigned i, n;

    for (i = 0; i < d->nr_vcaps; i++) {
        struct pci_vcap *c = &d->vcaps[i];

        n = c->len - 2u;
        if (c->len < 3 || n > PCI_VCAP_DATA_MAX || *pos + c->len > PCI_CFG_SPACE_SIZE) {
            vmm_err("pci: %s: vendor capability %u of %u bytes does not fit at 0x%02x",
                    d->name, i, c->len, *pos);
            return VMM_ERR_INVAL;
        }
        c->at = cap_add(d, link, pos, PCI_CAP_ID_VNDR, c->len);
        memcpy(d->cfg + c->at + 2, c->data, n);
        memcpy(d->wmask + c->at + 2, c->wmask, n);
        cfg_set8(d, c->at + 2, c->len);
    }
    return VMM_OK;
}

/* 设备声明的 MSI-X 参数是否可用，可用时把 msix_bar 交给核心的回调 */
static int msix_bar_claim(struct pci_device *d)
{
    struct pci_bar *b;

    if (d->msix_vectors > PCI_MSIX_MAX_VECTORS || d->msix_bar >= PCI_NUM_BARS) {
        vmm_err("pci: %s: MSI-X with %u entries in BAR%u (at most %u entries, BAR0-5)",
                d->name, d->msix_vectors, d->msix_bar, PCI_MSIX_MAX_VECTORS);
        return VMM_ERR_INVAL;
    }
    b = &d->bars[d->msix_bar];
    if (b->type != PCI_BAR_UNUSED) {
        vmm_err("pci: %s: BAR%u is in use, cannot hold the MSI-X table", d->name, d->msix_bar);
        return VMM_ERR_INVAL;
    }
    b->type   = PCI_BAR_MEM32;
    b->size   = PCI_MSIX_BAR_SIZE;
    b->opaque = d;
    b->read   = msix_bar_read;
    b->write  = msix_bar_write;
    return VMM_OK;
}

/* 配置空间头（type 0）。只读字段直接写进 cfg，可写字段在 wmask 里置位。 */
static int dev_setup(struct pci_bus *bus, struct pci_device *d)
{
    unsigned cap_link = PCI_CAPABILITY_LIST, cap_pos = PCI_STD_HEADER_SIZEOF;
    uint16_t cmd_mask = 0;
    int i, r;

    memset(d->cfg, 0, sizeof(d->cfg));
    memset(d->wmask, 0, sizeof(d->wmask));
    d->msi_cap = d->msix_cap = 0;
    if (d->msix_vectors) {
        r = msix_bar_claim(d);
        if (r != VMM_OK)
            return r;
    }

    cfg_set16(d, PCI_VENDOR_ID, d->vendor_id);
    cfg_set16(d, PCI_DEVICE_ID, d->device_id);
    cfg_set32(d, PCI_CLASS_REVISION, d->class_code << 8 | d->revision);
    cfg_set8(d, PCI_HEADER_TYPE, PCI_HEADER_TYPE_NORMAL);
    cfg_set16(d, PCI_SUBSYSTEM_VENDOR_ID, d->subsys_vendor_id);
    cfg_set16(d, PCI_SUBSYSTEM_ID, d->subsys_id);
    /* cache line size 由软件写、硬件只是记住（规范第 6.2.4 节） */
    d->wmask[PCI_CACHE_LINE_SIZE] = 0xFF;

    for (i = 0; i < PCI_NUM_BARS; i++) {
        if (d->bars[i].type == PCI_BAR_UNUSED)
            continue;
        r = bar_setup(bus, d, i, &cmd_mask);
        if (r != VMM_OK)
            return r;
    }

    if (d->intx_pin) {
        if (d->intx_pin > 4) {
            vmm_err("pci: %s: invalid interrupt pin %u", d->name, d->intx_pin);
            return VMM_ERR_INVAL;
        }
        cfg_set8(d, PCI_INTERRUPT_PIN, d->intx_pin);
        /* interrupt line 由固件写入，x86 上 0xFF 表示“未知/不接 8259”
         * （规范第 6.2.4 节）。这里的 INTx 只接到 IOAPIC 16 号以上的脚，
         * 不经过 8259，填 0xFF 是如实描述；guest 拿到的 IRQ 只能来自
         * _PRT 或 MP table，验收时才能证明这两张表真的起了作用。 */
        cfg_set8(d, PCI_INTERRUPT_LINE, 0xFF);
        d->wmask[PCI_INTERRUPT_LINE] = 0xFF;
        cmd_mask |= PCI_COMMAND_INTX_DISABLE;
    }

    if (d->msi)
        msi_setup(d, &cap_link, &cap_pos);
    if (d->msix_vectors)
        msix_cap_setup(d, &cap_link, &cap_pos);
    r = vcaps_setup(d, &cap_link, &cap_pos);
    if (r != VMM_OK)
        return r;
    for (i = 0; i < PCI_MSIX_MAX_VECTORS; i++)
        d->msix_irqfds[i] = (struct pci_msix_irqfd){ .fd = -1, .gsi = -1 };
    msix_reset(d);

    /* command 里只有设备真正具备的功能位可写，其余只读为 0
     * （规范第 6.2.2 节）。没有 DMA 能力的设备 bus master 位也只读；
     * 发 MSI 或 MSI-X 也是做 master，同样需要这一位。 */
    if (d->bus_master || d->msi || d->msix_vectors)
        cmd_mask |= PCI_COMMAND_MASTER;
    wmask_set16(d, PCI_COMMAND, cmd_mask);
    d->intx_level         = false;
    d->dma_blocked_logged = false;
    d->msi_was_enabled    = false;
    d->msi_sent           = 0;
    d->msi_irqfd_sent     = 0;
    d->msi_dropped        = 0;
    d->msi_drop_run       = 0;

    /* 固件分配完 BAR 后打开 decode：Linux 沿用固件的分配，前提是 BAR
     * 已经在响应。Bus Master 保持关闭，由驱动 pci_set_master 打开：
     * 驱动接管之前设备不该能写 guest 内存。 */
    cfg_set16(d, PCI_COMMAND, cmd_mask & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY));
    bars_update(d);
    memcpy(d->cfg_power_on, d->cfg, sizeof(d->cfg));
    return VMM_OK;
}

/* 整机复位时没有固件重新枚举总线，配置空间直接回到注册完成时的样子，
 * guest 看到的仍是"固件已经分配好"的状态。MSI 统计计数跨越复位保留，和
 * --exit-stats 一样统计的是整个进程的运行。 */
void pci_bus_reset(void *opaque)
{
    struct pci_bus *bus = opaque;
    int s, line;

    bus->conf1_addr = 0;
    for (s = 0; s < PCI_MAX_SLOTS; s++) {
        struct pci_device *d = bus->devs[s];

        if (!d)
            continue;
        memcpy(d->cfg, d->cfg_power_on, sizeof(d->cfg));
        d->intx_level         = false;
        d->dma_blocked_logged = false;
        d->msi_was_enabled    = false;
        d->msi_drop_run       = 0;
        msix_reset(d);
        bars_update(d);
    }
    for (line = 0; line < PCI_INTX_LINES; line++) {
        if (bus->intx_line[line]) {
            bus->intx_line[line] = false;
            irqchip_set_irq(bus->vm, PCI_INTX_GSI_BASE + line, 0);
        }
    }
}

static const char *irq_mode(const struct pci_device *d)
{
    if (pci_msix_enabled(d))
        return d->msix_irqfd ? "MSI-X via irqfd" : "MSI-X via KVM_SIGNAL_MSI";
    if (pci_msi_enabled(d))
        return "MSI via KVM_SIGNAL_MSI";
    return d->intx_pin ? "INTx" : "none";
}

void pci_bus_report(struct pci_bus *bus, FILE *out)
{
    unsigned n;
    int s;

    for (s = 0; s < PCI_MAX_SLOTS; s++) {
        const struct pci_device *d = bus->devs[s];

        if (!d || !(d->msi || d->msix_vectors || d->intx_pin))
            continue;
        fprintf(out, "00:%02x.0 %s: %s, messages sent %llu (irqfd %llu), dropped %llu\n",
                s, d->name, irq_mode(d), (unsigned long long)d->msi_sent,
                (unsigned long long)d->msi_irqfd_sent, (unsigned long long)d->msi_dropped);
        for (n = 0; n < d->msix_vectors; n++) {
            const struct pci_msix_irqfd *f = &d->msix_irqfds[n];

            if (f->gsi >= 0)
                fprintf(out, "  MSI-X entry %u: GSI %d %s\n", n, f->gsi,
                        f->attached ? "attached" : "detached");
        }
    }
}

int pci_register_device(struct pci_bus *bus, struct pci_device *dev)
{
    int slot, r;

    for (slot = 0; slot < PCI_MAX_SLOTS && bus->devs[slot]; slot++)
        ;
    if (slot == PCI_MAX_SLOTS) {
        vmm_err("pci: no free slot for %s", dev->name);
        return VMM_ERR_NOMEM;
    }
    dev->bus  = bus;
    dev->slot = slot;
    r = dev_setup(bus, dev);
    if (r != VMM_OK)
        return r;
    bus->devs[slot] = dev;
    vmm_info("pci 00:%02x.0 %s [%04x:%04x] class %06x%s%s", slot, dev->name,
             dev->vendor_id, dev->device_id, dev->class_code,
             dev->intx_pin ? "" : ", no INTx", dev->msi ? ", MSI capable" : "");
    if (dev->msix_vectors && dev->msix_irqfd && !bus->vm->gsi) {
        vmm_info("pci 00:%02x.0 %s: no in-kernel irqchip, MSI-X uses KVM_SIGNAL_MSI "
                 "instead of irqfd", slot, dev->name);
        dev->msix_irqfd = false;
    }
    if (dev->msix_vectors)
        vmm_info("pci 00:%02x.0 %s MSI-X: %u entries, table BAR%u+0x%x, PBA BAR%u+0x%x, "
                 "delivered via %s", slot, dev->name, dev->msix_vectors, dev->msix_bar,
                 PCI_MSIX_BAR_TABLE, dev->msix_bar, PCI_MSIX_BAR_PBA,
                 dev->msix_irqfd ? "irqfd" : "KVM_SIGNAL_MSI");
    if (dev->intx_pin)
        vmm_info("pci 00:%02x.0 %s INT%c -> GSI %d", slot, dev->name,
                 'A' + dev->intx_pin - 1, pci_intx_gsi(slot, dev->intx_pin));
    return VMM_OK;
}

int pci_bus_init(struct pci_bus *bus, struct vmm_vm *vm)
{
    struct pci_device *hb = &bus->host_bridge;
    struct vmm_io_dev io;
    int r;

    memset(bus, 0, sizeof(*bus));
    bus->vm        = vm;
    bus->mmio_next = PCI_MMIO_WINDOW_START;
    bus->io_next   = PCI_IO_ALLOC_START;

    memset(&io, 0, sizeof(io));
    io.name   = "pci-conf1-addr";
    io.base   = PCI_CONF1_ADDR_PORT;
    io.len    = 4;
    io.opaque = bus;
    io.read   = conf1_addr_read;
    io.write  = conf1_addr_write;
    r = vmm_register_pio(vm, &io);
    if (r != VMM_OK)
        return r;

    io.name   = "pci-conf1-data";
    io.base   = PCI_CONF1_DATA_PORT;
    io.read   = conf1_data_read;
    io.write  = conf1_data_write;
    r = vmm_register_pio(vm, &io);
    if (r != VMM_OK)
        return r;

    /* slot 0 的 host bridge 不止是装饰：没有 DMI 信息时（直启没有 SMBIOS），
     * Linux 的 pci_sanity_check() 要在 bus 0 上找到一个 class 为 host bridge
     * 或 VGA 的设备，才承认 conf1 可用；找不到就报
     * "PCI: Fatal: No config space access function found"。 */
    memset(hb, 0, sizeof(*hb));
    hb->name       = "host-bridge";
    hb->vendor_id  = PCI_VENDOR_ID_MINIVMM;
    hb->device_id  = PCI_DEVICE_ID_HOST_BRIDGE;
    hb->class_code = CLASS_HOST_BRIDGE;
    return pci_register_device(bus, hb);
}
