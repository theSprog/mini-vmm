/* src/pci/msi.c — PCI 核心的 MSI 与 MSI-X（含经 irqfd 的投递）
 *
 * 设计见 include/pci/pci.h；和 pci.c 之间的约定见 include/pci/pci_internal.h。
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <linux/pci_regs.h>

#include "vmm.h"
#include "devices/platform/irqchip.h"
#include "devices/platform/gsi_route.h"
#include "pci/pci.h"
#include "pci/pci_internal.h"

/* ------------------------------------------------------------------ */
/* MSI                                                                 */
/* ------------------------------------------------------------------ */

bool pci_msi_enabled(const struct pci_device *d)
{
    return d->msi && (cfg_get(d, MSI_CTRL(d), 2) & PCI_MSI_FLAGS_ENABLE);
}

static uint64_t msi_addr(const struct pci_device *d)
{
    return (uint64_t)cfg_get(d, MSI_ADDR_HI(d), 4) << 32 | cfg_get(d, MSI_ADDR(d), 4);
}

/* MSI Enable 的切换记一行日志：之后每条中断走哪条路，看这一行就知道 */
void msi_note_enable(struct pci_device *d)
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
    lock_take(&d->irq_lock);
    /* 数据寄存器只有 16 位，消息的高 16 位恒为 0（第 6.8.3.4 节）；
     * MME 为 0，设备不改数据的低位（第 6.8.1.6 节） */
    if (pci_msi_enabled(d))
        msi_deliver(d, "MSI", msi_addr(d), cfg_get(d, MSI_DATA(d), 2));
    else
        vmm_err("pci 00:%02x.0 %s: pci_msi_notify with MSI disabled",
                d->slot, d->name);
    lock_release(&d->irq_lock);
}

/* ------------------------------------------------------------------ */
/* MSI-X                                                               */
/* ------------------------------------------------------------------ */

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
    /* 失败也当作已摘下：之后本进程不再写它，写它的内核后端也在下面的回调
     * 里换成别的 eventfd。失败的 ioctl 已带 errno 记了日志 */
    gsi_route_irqfd(d->bus->vm, f->gsi, f->fd, false);
    f->attached = false;
    d->irqfds_changed = true;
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
    d->irqfds_changed = true;
    vmm_dbg("pci 00:%02x.0 %s: MSI-X entry %u irqfd attached to GSI %d, "
            "address 0x%llx data 0x%x", d->slot, d->name, n, f->gsi,
            (unsigned long long)addr, e->data);
}

void irq_release(struct pci_device *d)
{
    bool changed = d->irqfds_changed;

    d->irqfds_changed = false;
    lock_release(&d->irq_lock);
    if (changed && d->msix_irqfd_changed)
        d->msix_irqfd_changed(d);
}

int pci_msix_irqfd(const struct pci_device *d, unsigned n)
{
    return n < d->msix_vectors && d->msix_irqfds[n].attached ? d->msix_irqfds[n].fd : -1;
}

void msix_irqfd_sync_all(struct pci_device *d)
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
void msix_flush(struct pci_device *d)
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

void pci_msix_notify_locked(struct pci_device *d, unsigned n)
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

void pci_msix_notify(struct pci_device *d, unsigned n)
{
    lock_take(&d->irq_lock);
    pci_msix_notify_locked(d, n);
    lock_release(&d->irq_lock);
}

void pci_msix_clear_pending(struct pci_device *d, unsigned n)
{
    if (n >= d->msix_vectors) {
        vmm_err("pci 00:%02x.0 %s: pci_msix_clear_pending(%u) with %u entries",
                d->slot, d->name, n, d->msix_vectors);
        return;
    }
    lock_take(&d->irq_lock);
    d->msix_pba &= ~(1ULL << n);
    lock_release(&d->irq_lock);
}

/* 复位状态：每一项都屏蔽，地址和数据为 0，没有 pending（第 6.8.2.6 至
 * 6.8.2.10 节） */
void msix_reset(struct pci_device *d)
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

/* 摘下期间内核后端写进来的计数，KVM 会在下次挂上时补发（KVM_IRQFD 挂上时发现
 * eventfd 已有计数就注入）。复位时那是复位之前的通知，读掉 */
void msix_irqfd_drain(struct pci_device *d)
{
    unsigned n;

    for (n = 0; n < d->msix_vectors; n++) {
        uint64_t stale;

        if (d->msix_irqfds[n].fd >= 0 &&
            read(d->msix_irqfds[n].fd, &stale, sizeof(stale)) < 0 && errno != EAGAIN)
            vmm_err("pci 00:%02x.0 %s: MSI-X entry %u: read(irqfd) failed: %s",
                    d->slot, d->name, n, strerror(errno));
    }
}

void msix_note_enable(struct pci_device *d)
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
    lock_take(&d->irq_lock);
    for (i = 0; i < size; i += 4) {
        v = msix_dword_read(d, (uint32_t)off + i);
        memcpy((uint8_t *)data + i, &v, 4);
    }
    lock_release(&d->irq_lock);
    return VMM_OK;
}

static int msix_bar_write(void *opaque, uint64_t off, uint32_t size,
                          const void *data)
{
    struct pci_device *d = opaque;
    uint32_t i, v;

    if (!msix_access_ok(d, off, size, true))
        return VMM_OK;
    lock_take(&d->irq_lock);
    for (i = 0; i < size; i += 4) {
        memcpy(&v, (const uint8_t *)data + i, 4);
        msix_dword_write(d, (uint32_t)off + i, v);
    }
    irq_release(d);
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* capability 与 BAR                                                   */
/* ------------------------------------------------------------------ */

/* 64 位、没有 per-vector masking 的 MSI capability 占 0x0E 字节：ID/next、
 * control、地址低 32 位、高 32 位、16 位数据（第 6.8.1 节图 6-9） */
#define MSI_CAP_LEN  0x0E

/* MSI capability（第 6.7、6.8.1 节），形状见 pci.h 文件头。复位值：MSI
 * 关闭、MME 为 0、地址和数据为 0。地址的 bit 1:0 只读为 0（DWORD 对齐，
 * 第 6.8.1.4 节）。MME 按规范是可写的；软件写进大于 MMC 的值时设备照样
 * 只用一个向量，数据也不改。 */
void msi_setup(struct pci_device *d, unsigned *link, unsigned *pos)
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
void msix_cap_setup(struct pci_device *d, unsigned *link, unsigned *pos)
{
    d->msix_cap = cap_add(d, link, pos, PCI_CAP_ID_MSIX, PCI_CAP_MSIX_SIZEOF);
    cfg_set16(d, MSIX_CTRL(d), (uint16_t)(d->msix_vectors - 1));
    wmask_set16(d, MSIX_CTRL(d), PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    cfg_set32(d, d->msix_cap + PCI_MSIX_TABLE, PCI_MSIX_BAR_TABLE | d->msix_bar);
    cfg_set32(d, d->msix_cap + PCI_MSIX_PBA, PCI_MSIX_BAR_PBA | d->msix_bar);
}

/* 设备声明的 MSI-X 参数是否可用，可用时把 msix_bar 交给核心的回调 */
int msix_bar_claim(struct pci_device *d)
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
