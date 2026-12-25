/* src/virtio/iommu_device.c — --device virtio-iommu-pci 和 monitor 的 info iommu
 *
 * 把 virtio-iommu 接到 PCI 总线上：总线上每个设备的 DMA 经它翻译，端点号就是设备的 BDF。guest
 * 从 ACPI 的 VIOT 表知道哪些设备归它管。
 *
 * 只有 PCI 这一种 transport：VIOT 用 ACPI 对象描述不在 PCI 上的 IOMMU，会多一种只为它存在的发
 * 现方式，而它管的设备都在 PCI 上。
 */
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>

#include "vmm.h"
#include "monitor.h"
#include "opts.h"
#include "boot/boot_devices.h"
#include "pci/pci.h"
#include "virtio/bind.h"
#include "virtio/iommu.h"

/* x86 的中断消息地址（SDM “Message Address Register Format”）。设备往这里写就是发中断，由中断
 * 控制器收走，不是内存访问 */
#define MSI_START 0xFEE00000ull
#define MSI_LAST  0xFEEFFFFFull

struct iommu_glue {
    struct virtio_bind  bind;
    struct virtio_iommu io;
    struct pci_iommu    on_bus;
    struct pci_bus     *bus;
    bool                bypass;
};

/* 一条总线只有一个，见 pci_set_iommu */
static struct iommu_glue *g_iommu;

static bool translate(struct pci_iommu *m, uint16_t bdf, uint64_t addr, uint64_t len, bool write,
                      uint64_t *gpa, uint64_t *run)
{
    struct iommu_glue *d = (struct iommu_glue *)((char *)m - offsetof(struct iommu_glue, on_bus));

    return virtio_iommu_translate(&d->io, bdf, addr, len, write, gpa, run);
}

/* 自己不算：它的队列直接访问 guest 内存，翻译自己的话谁也建不了第一个映射 */
static bool endpoint_exists(void *opaque, uint32_t ep)
{
    const struct iommu_glue *d = opaque;
    const struct pci_device *p = pci_find_device(d->bus, (uint16_t)ep);

    return p && p != &d->bind.pci.pci;
}

static int iommu_create(const struct opts *o, void **dev)
{
    struct iommu_glue *d = calloc(1, sizeof(*d));

    if (!d)
        return VMM_ERR_NOMEM;
    if (opts_get_bool(o, "bypass", true, &d->bypass) != VMM_OK ||
        virtio_bind_get_opts(&d->bind, VIRTIO_BIND_PCI, "virtio-iommu-pci", o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    *dev = d;
    return VMM_OK;
}

static int iommu_attach_device(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct iommu_glue *d = dev->dev;
    int r;

    d->bus                = ctx->pci;
    d->on_bus.translate   = translate;
    d->io.endpoint_exists = endpoint_exists;
    d->io.opaque          = d;
    virtio_iommu_init(&d->io, d->bind.name, d->bypass, MSI_START, MSI_LAST);
    r = pci_set_iommu(ctx->pci, &d->on_bus);
    if (r != VMM_OK)
        return r;
    r = virtio_bind_attach(&d->bind, &d->io.vd, ctx);
    if (r != VMM_OK)
        return r;
    ctx->boot->viot.present   = true;
    ctx->boot->viot.iommu_bdf = pci_bdf(&d->bind.pci.pci);
    g_iommu = d;
    return VMM_OK;
}

static void iommu_dev_reset(void *dev)
{
    struct iommu_glue *d = dev;

    virtio_bind_reset(&d->bind);
    virtio_iommu_system_reset(&d->io);
}

/* ------------------------------------------------------------------ */
/* monitor                                                             */
/* ------------------------------------------------------------------ */

static void print_endpoint(FILE *f, const struct iommu_space *s, uint32_t ep, const char *name)
{
    const struct iommu_domain *d = s->endpoint[ep];

    fprintf(f, "  endpoint 0x%x %s: ", ep, name);
    if (!d)
        fprintf(f, "%s\n", s->bypass ? "no domain, bypass" : "no domain, blocked");
    else if (d->bypass)
        fprintf(f, "domain %u, bypass\n", d->id);
    else
        fprintf(f, "domain %u, %zu mappings\n", d->id, d->nr_maps);
}

static int info_iommu(struct mon_req *req, int argc, char **argv)
{
    struct iommu_glue *d = g_iommu;
    FILE *f = mon_out(req);
    uint32_t ep;

    (void)argc; (void)argv;
    if (!d) {
        fprintf(f, "  no IOMMU, devices use guest physical addresses\n");
        return MON_OK;
    }
    lock_take(&d->bus->vm->io_lock);
    fprintf(f, "  mappings %zu, faults %" PRIu64 ", not reported to the guest %" PRIu64 "\n",
            d->io.space.nr_maps, d->io.faults, d->io.faults_lost);
    for (ep = 0; ep < IOMMU_MAX_ENDPOINTS; ep++)
        if (endpoint_exists(d, ep))
            print_endpoint(f, &d->io.space, ep, pci_find_device(d->bus, (uint16_t)ep)->name);
    lock_release(&d->bus->vm->io_lock);
    return MON_OK;
}

static int iommu_monitor(struct monitor *m)
{
    const struct mon_cmd info = {
        "iommu", "", "which address space each PCI device uses, and how many accesses were refused",
        0, 0, info_iommu, NULL,
    };

    return monitor_register(m, MON_INFO, &info);
}

static const char *const iommu_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, "bypass", NULL
};

VMM_DEVICE_TYPE(virtio_iommu_pci_device_type) = {
    .name    = "virtio-iommu-pci",
    .desc    = "virtio IOMMU (modern virtio-pci): translates the DMA of the emulated PCI devices, "
               "bypass=on|off (default on) lets devices use memory before the guest's driver "
               "has set them up, see info iommu",
    .props   = iommu_props,
    .create  = iommu_create,
    .attach  = iommu_attach_device,
    .reset   = iommu_dev_reset,
    .monitor = iommu_monitor,
};
