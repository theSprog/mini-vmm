/* src/pci/pci.c — PCI 总线：conf1 端口、配置空间读写、BAR decode、INTx、DMA
 *
 * 设计见 include/pci/pci.h；MSI 和 MSI-X 在 msi.c，两者之间的约定见
 * include/pci/pci_internal.h。
 */
#include <stdio.h>
#include <string.h>
#include <linux/pci_regs.h>

#include "vmm.h"
#include "memory.h"
#include "devices/platform/irqchip.h"
#include "pci/pci.h"
#include "pci/pci_internal.h"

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

_Static_assert(PCI_MAX_SLOTS <= 32, "intx_asserted has one bit per slot");

/* d 的输出可能变了：重新计算它所在那根线的电平，变了才通知 KVM。持 irq_lock。
 * 同一根线上别的设备的输出记在 intx_asserted 里，不去读它们的状态，那要拿它们的锁 */
static void intx_line_update(struct pci_device *d)
{
    struct pci_bus *bus = d->bus;
    int gsi, line, s;
    bool level = false;

    if (!d->intx_pin)
        return;
    gsi  = pci_intx_gsi(d->slot, d->intx_pin);
    line = gsi - PCI_INTX_GSI_BASE;
    lock_take(&bus->intx_lock);
    if (intx_output(d))
        bus->intx_asserted |= 1u << d->slot;
    else
        bus->intx_asserted &= ~(1u << d->slot);
    for (s = 0; s < PCI_MAX_SLOTS && !level; s++)
        level = (bus->intx_asserted & (1u << s)) &&
                pci_intx_gsi(s, bus->devs[s]->intx_pin) == gsi;
    if (level != bus->intx_line[line]) {
        bus->intx_line[line] = level;
        irqchip_set_irq(bus->vm, gsi, level);
    }
    lock_release(&bus->intx_lock);
}

void pci_set_irq_locked(struct pci_device *d, bool level)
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
    intx_line_update(d);
}

void pci_set_irq(struct pci_device *d, bool level)
{
    lock_take(&d->irq_lock);
    pci_set_irq_locked(d, level);
    lock_release(&d->irq_lock);
}

/* ------------------------------------------------------------------ */
/* DMA                                                                 */
/* ------------------------------------------------------------------ */

bool pci_bus_master_enabled(const struct pci_device *d)
{
    return cfg_get(d, PCI_COMMAND, 2) & PCI_COMMAND_MASTER;
}

int pci_set_iommu(struct pci_bus *bus, struct pci_iommu *iommu)
{
    if (bus->iommu) {
        vmm_err("pci: the bus already has an IOMMU");
        return VMM_ERR_INVAL;
    }
    bus->iommu = iommu;
    return VMM_OK;
}

static bool dma_allowed(struct pci_device *d, uint64_t addr, size_t len,
                        const char *dir)
{
    if (pci_bus_master_enabled(d))
        return true;
    if (!d->dma_blocked_logged) {
        d->dma_blocked_logged = true;
        vmm_warn("pci 00:%02x.0 %s: DMA %s addr 0x%llx len %zu with bus "
                 "master disabled, dropped (logged once)", d->slot, d->name,
                 dir, (unsigned long long)addr, len);
    }
    return false;
}

/* 设备看到的地址翻译成 GPA，约定同 struct pci_iommu 的 translate */
static bool dma_translate(struct pci_device *d, uint64_t addr, size_t len, bool write,
                          uint64_t *gpa, uint64_t *run)
{
    struct pci_iommu *m = d->bus->iommu;

    if (m)
        return m->translate(m, pci_bdf(d), addr, len, write, gpa, run);
    *gpa = addr;
    *run = len;
    return true;
}

int pci_dma_read(struct pci_device *d, uint64_t addr, void *dst, size_t len)
{
    uint64_t gpa, run;
    int r;

    if (!dma_allowed(d, addr, len, "read"))
        return VMM_ERR_GUEST;
    for (; len; len -= run, addr += run, dst = (char *)dst + run) {
        if (!dma_translate(d, addr, len, false, &gpa, &run))
            return VMM_ERR_GUEST;
        r = mem_read(d->bus->vm, gpa, dst, run);
        if (r != VMM_OK)
            return r;
    }
    return VMM_OK;
}

int pci_dma_write(struct pci_device *d, uint64_t addr, const void *src,
                  size_t len)
{
    uint64_t gpa, run;
    int r;

    if (!dma_allowed(d, addr, len, "write"))
        return VMM_ERR_GUEST;
    for (; len; len -= run, addr += run, src = (const char *)src + run) {
        if (!dma_translate(d, addr, len, true, &gpa, &run))
            return VMM_ERR_GUEST;
        r = mem_write(d->bus->vm, gpa, src, run);
        if (r != VMM_OK)
            return r;
    }
    return VMM_OK;
}

int pci_dma_map(struct pci_device *d, uint64_t addr, size_t len, bool write, void **hva,
                size_t *run)
{
    uint64_t gpa, bytes;
    enum gpa_status st;
    void *p;

    if (!dma_allowed(d, addr, len, "map") ||
        !dma_translate(d, addr, len, write, &gpa, &bytes))
        return VMM_ERR_GUEST;
    st = gpa_to_hva(d->bus->vm, gpa, bytes, &p);
    if (st != GPA_OK) {
        vmm_guest_warn("pci 00:%02x.0 %s: DMA map GPA [0x%llx,+0x%llx): %s",
                       d->slot, d->name, (unsigned long long)gpa, (unsigned long long)bytes,
                       gpa_status_str(st));
        return VMM_ERR_GUEST;
    }
    *hva = p;
    *run = bytes;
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

struct pci_device *pci_find_device(struct pci_bus *bus, uint16_t bdf)
{
    return find_dev(bus, bdf >> 8, bdf & 0xFF);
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
    uint32_t ones = size >= 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1, v;

    if (!d || !access_ok(reg, size))
        return ones;
    if (d->cfg_read)
        d->cfg_read(d, reg, size);
    /* 设备的数据面随时会改 status 寄存器的 Interrupt Status 位 */
    lock_take(&d->irq_lock);
    v = cfg_get(d, reg, size);
    lock_release(&d->irq_lock);
    return v;
}

/* 写 [reg, end) 碰到了 [at, at + len) */
static bool hits(unsigned reg, unsigned end, unsigned at, unsigned len)
{
    return reg < at + len && end > at;
}

void pci_cfg_write(struct pci_bus *bus, uint8_t busno, uint8_t devfn,
                   uint16_t reg, uint32_t size, uint32_t val)
{
    struct pci_device *d = find_dev(bus, busno, devfn);
    unsigned i, end = reg + size;
    bool cmd, msi, msix, master;

    if (!d || !access_ok(reg, size))
        return;
    cmd  = hits(reg, end, PCI_COMMAND, 2);
    msi  = d->msi && hits(reg, end, MSI_CTRL(d), 2);
    msix = d->msix_vectors && hits(reg, end, MSIX_CTRL(d), 2);
    master = pci_bus_master_enabled(d);

    lock_take(&d->irq_lock);
    for (i = 0; i < size; i++) {
        uint8_t m = d->wmask[reg + i];
        uint8_t b = (uint8_t)(val >> (8 * i));

        d->cfg[reg + i] = (uint8_t)((d->cfg[reg + i] & ~m) | (b & m));
    }

    if (msi)
        msi_note_enable(d);
    if (msix)
        msix_note_enable(d);
    /* INTx Disable、MSI Enable、MSI-X Enable 都决定 INTx 的输出：打开后两者时撤下线上的
     * 请求，关掉时还挂着的请求回到线上 */
    if (cmd || msi || msix)
        intx_line_update(d);
    /* 打开 Enable 或清 Function Mask 可能解除屏蔽，pending 的项要补发 */
    if (msix) {
        msix_irqfd_sync_all(d);
        msix_flush(d);
    }
    irq_release(d);

    if (d->bus_master_changed && pci_bus_master_enabled(d) != master)
        d->bus_master_changed(d, !master);
    /* command 或任一 BAR 被写到，decode 可能变了 */
    if (cmd || hits(reg, end, PCI_BASE_ADDRESS_0, 4 * PCI_NUM_BARS))
        bars_update(d);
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
    lock_init(&d->irq_lock, LOCK_DEV_IRQ, d->name);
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
    int s;

    bus->conf1_addr = 0;
    for (s = 0; s < PCI_MAX_SLOTS; s++) {
        struct pci_device *d = bus->devs[s];

        if (!d)
            continue;
        if (d->bus_master_changed && pci_bus_master_enabled(d))
            d->bus_master_changed(d, false);
        lock_take(&d->irq_lock);
        memcpy(d->cfg, d->cfg_power_on, sizeof(d->cfg));
        d->intx_level         = false;
        d->dma_blocked_logged = false;
        d->msi_was_enabled    = false;
        d->msi_drop_run       = 0;
        msix_reset(d);
        intx_line_update(d);
        irq_release(d);
        /* 内核后端在上面的回调里已经换成别的 eventfd，不会再写进来 */
        msix_irqfd_drain(d);
        bars_update(d);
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
        struct pci_device *d = bus->devs[s];

        if (!d || !(d->msi || d->msix_vectors || d->intx_pin))
            continue;
        lock_take(&d->irq_lock);
        fprintf(out, "00:%02x.0 %s: %s, messages sent %llu (irqfd %llu), dropped %llu\n",
                s, d->name, irq_mode(d), (unsigned long long)d->msi_sent,
                (unsigned long long)d->msi_irqfd_sent, (unsigned long long)d->msi_dropped);
        for (n = 0; n < d->msix_vectors; n++) {
            const struct pci_msix_irqfd *f = &d->msix_irqfds[n];

            if (f->gsi >= 0)
                fprintf(out, "  MSI-X entry %u: GSI %d %s\n", n, f->gsi,
                        f->attached ? "attached" : "detached");
        }
        lock_release(&d->irq_lock);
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
    lock_init(&bus->intx_lock, LOCK_INTX, "pci INTx lines");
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
