/* include/pci/pci_internal.h — PCI 核心内部的共用部分
 *
 * PCI 核心分在几个文件里：pci.c 是总线、配置空间访问和 BAR，msi.c 是 MSI
 * 和 MSI-X（含 irqfd）。这里放它们共用的配置空间访问函数和 capability 的
 * 偏移，以及 pci.c 在配置空间写、注册、复位时调用的 MSI 钩子。设备模型
 * 不包含这个头文件，只用 pci.h。
 */
#ifndef PCI_PCI_INTERNAL_H
#define PCI_PCI_INTERNAL_H

#include <stdint.h>
#include <linux/pci_regs.h>

#include "pci/pci.h"

/* ---- 配置空间与写掩码的小端读写 ---- */

static inline void cfg_set8(struct pci_device *d, unsigned reg, uint8_t v)
{
    d->cfg[reg] = v;
}

static inline void cfg_set16(struct pci_device *d, unsigned reg, uint16_t v)
{
    d->cfg[reg]     = (uint8_t)v;
    d->cfg[reg + 1] = (uint8_t)(v >> 8);
}

static inline void cfg_set32(struct pci_device *d, unsigned reg, uint32_t v)
{
    cfg_set16(d, reg, (uint16_t)v);
    cfg_set16(d, reg + 2, (uint16_t)(v >> 16));
}

static inline void wmask_set16(struct pci_device *d, unsigned reg, uint16_t v)
{
    d->wmask[reg]     = (uint8_t)v;
    d->wmask[reg + 1] = (uint8_t)(v >> 8);
}

static inline void wmask_set32(struct pci_device *d, unsigned reg, uint32_t v)
{
    wmask_set16(d, reg, (uint16_t)v);
    wmask_set16(d, reg + 2, (uint16_t)(v >> 16));
}

static inline uint32_t cfg_get(const struct pci_device *d, unsigned reg, unsigned size)
{
    uint32_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++)
        v |= (uint32_t)d->cfg[reg + i] << (8 * i);
    return v;
}

/* capability 链表（第 6.7 节）的排布：从 header 之后的 0x40 起依次放，
 * 每项 DWORD 对齐。*link 是上一项的 next 指针（第一项是 0x34 的 capability
 * pointer），*pos 是下一个空位。ID 和 next 指针只读（wmask 保持 0）。 */
static inline uint8_t cap_add(struct pci_device *d, unsigned *link, unsigned *pos,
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

/* ---- capability 里的寄存器 ---- */

#define MSI_CTRL(d)    ((unsigned)(d)->msi_cap + PCI_MSI_FLAGS)
#define MSI_ADDR(d)    ((d)->msi_cap + PCI_MSI_ADDRESS_LO)
#define MSI_ADDR_HI(d) ((d)->msi_cap + PCI_MSI_ADDRESS_HI)
#define MSI_DATA(d)    ((d)->msi_cap + PCI_MSI_DATA_64)
#define MSIX_CTRL(d)   ((unsigned)(d)->msix_cap + PCI_MSIX_FLAGS)

/* ---- msi.c 提供给 pci.c 的钩子 ---- */

/* 注册时：在配置空间里放 MSI / MSI-X capability；把 msix_bar 交给核心 */
void msi_setup(struct pci_device *d, unsigned *link, unsigned *pos);
void msix_cap_setup(struct pci_device *d, unsigned *link, unsigned *pos);
int  msix_bar_claim(struct pci_device *d);

/* 放开 irq_lock。持锁期间有 irqfd 挂上或摘下时接着调设备的 msix_irqfd_changed。
 * 会改动 irqfd 的地方都用它放锁 */
void irq_release(struct pci_device *d);

/* 配置空间写之后：MSI / MSI-X Enable 的切换记日志，irqfd 跟着 table 和
 * 屏蔽状态走，解除屏蔽时补发挂起的消息。都持 irq_lock */
void msi_note_enable(struct pci_device *d);
void msix_note_enable(struct pci_device *d);
void msix_irqfd_sync_all(struct pci_device *d);
void msix_flush(struct pci_device *d);

/* 复位时：table 和 PBA 回到初值，摘下 irqfd，持 irq_lock；放锁之后读掉 irqfd 里
 * 剩下的计数 */
void msix_reset(struct pci_device *d);
void msix_irqfd_drain(struct pci_device *d);

#endif /* PCI_PCI_INTERNAL_H */
