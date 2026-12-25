/* src/devices/pci/@ident@.c — @desc@，编程接口见 devices/pci/@ident@_regs.h
 *
 * 状态由 vm->io_lock 保护：BAR 的回调和复位都在持锁时调用。
 */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "devices/device.h"
#include "devices/pci/@ident@_regs.h"
#include "pci/pci.h"

struct @ident@ {
    struct pci_device pci;
    uint32_t scratch;
    uint32_t irq;               /* 挂着的中断原因，不为 0 时 INTx 有效 */
};

static uint32_t reg_read(const struct @ident@ *s, uint64_t off)
{
    switch (off) {
    case @UPPER@_REG_ID:      return @UPPER@_ID_VALUE;
    case @UPPER@_REG_SCRATCH: return s->scratch;
    case @UPPER@_REG_IRQ:     return s->irq;
    default:                  return 0;
    }
}

static void reg_write(struct @ident@ *s, uint64_t off, uint32_t v)
{
    switch (off) {
    case @UPPER@_REG_SCRATCH:
        s->scratch = v;
        break;
    case @UPPER@_REG_IRQ:
        s->irq |= v;
        pci_set_irq(&s->pci, s->irq != 0);
        break;
    case @UPPER@_REG_IRQ_ACK:
        s->irq &= ~v;
        pci_set_irq(&s->pci, s->irq != 0);
        break;
    }
}

/* off 和 size 来自 guest：off 一定在 BAR 里，off + size 不一定 */
static int bar_read(void *opaque, uint64_t off, uint32_t size, void *data)
{
    uint32_t v;

    memset(data, 0, size);
    if (size == 4 && !(off & 3)) {
        v = reg_read(opaque, off);
        memcpy(data, &v, 4);
    }
    return VMM_OK;
}

static int bar_write(void *opaque, uint64_t off, uint32_t size, const void *data)
{
    uint32_t v;

    if (size == 4 && !(off & 3)) {
        memcpy(&v, data, 4);
        reg_write(opaque, off, v);
    }
    return VMM_OK;
}

static void @ident@_reset(void *dev)
{
    struct @ident@ *s = dev;

    s->scratch = 0;
    s->irq = 0;
    pci_set_irq(&s->pci, false);
}

static int @ident@_create(const struct opts *o, void **dev)
{
    (void)o;
    *dev = calloc(1, sizeof(struct @ident@));
    return *dev ? VMM_OK : VMM_ERR_NOMEM;
}

/* 更多能力，在注册之前设好：
 *   DMA         p->bus_master = true，之后用 pci_dma_read / pci_dma_write 访问 guest 内存
 *   MSI         p->msi = true，pci_msi_enabled 为真时用 pci_msi_notify 发，否则仍用 pci_set_irq
 *   MSI-X       p->msix_vectors 和 p->msix_bar（一个没有别的用途的 BAR），用 pci_msix_notify
 *   I/O 线程    ctx->loop 是事件循环，用 evl_add 登记一个 eventfd，寄存器回调里写它，活在线程上干
 */
static int @ident@_attach(const struct vmm_device *d, const struct vmm_attach_ctx *ctx)
{
    struct @ident@ *s = d->dev;
    struct pci_device *p = &s->pci;

    p->name       = "@name@";
    p->vendor_id  = @UPPER@_VENDOR_ID;
    p->device_id  = @UPPER@_DEVICE_ID;
    p->class_code = 0xff0000;           /* 不属于任何标准类别，驱动按 vendor 和 device ID 匹配 */
    p->intx_pin   = 1;
    p->bars[0].type   = PCI_BAR_MEM32;
    p->bars[0].size   = @UPPER@_BAR0_SIZE;
    p->bars[0].opaque = s;
    p->bars[0].read   = bar_read;
    p->bars[0].write  = bar_write;
    return pci_register_device(ctx->pci, p);
}

/* 设备自己的属性名加在 NULL 前面，在 create 里用 opts_get 之类的函数取值 */
static const char *const @ident@_props[] = { "driver", NULL };

VMM_DEVICE_TYPE(@ident@_device_type) = {
    .name   = "@name@",
    .desc   = "@desc@",
    .props  = @ident@_props,
    .create = @ident@_create,
    .attach = @ident@_attach,
    .reset  = @ident@_reset,
};
