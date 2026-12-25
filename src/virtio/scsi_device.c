/* src/virtio/scsi_device.c — SCSI 控制器和磁盘的 --device，见
 * include/virtio/scsi_device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "block/blockdev.h"
#include "scsi/disk.h"
#include "virtio/bind.h"
#include "virtio/scsi.h"
#include "virtio/scsi_device.h"

/* ------------------------------------------------------------------ */
/* 控制器                                                              */
/* ------------------------------------------------------------------ */

struct scsi_glue {
    struct virtio_bind bind;
    unsigned           nr_queues;       /* 0 表示没写 */
    unsigned           max_target;
    const char        *id;
    struct scsi_glue  *next;
    struct virtio_scsi scsi;
};

/* 已挂载的控制器，磁盘按 bus= 找。只在启动时改动 */
static struct scsi_glue *g_hbas;

static int hba_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    struct scsi_glue *d = calloc(1, sizeof(*d));
    int r;

    if (!d)
        return VMM_ERR_NOMEM;
    r = opts_get_uint(o, "num-queues", 1, VIRTIO_SCSI_MAX_REQQ, 0, &d->nr_queues);
    if (r == VMM_OK)
        r = opts_get_uint(o, "max-target", 0, VIRTIO_SCSI_TARGETS - 1, VIRTIO_SCSI_TARGETS - 1,
                          &d->max_target);
    if (r == VMM_OK)
        r = virtio_bind_get_opts(&d->bind, kind, name, o);
    if (r != VMM_OK) {
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static int hba_pci_create(const struct opts *o, void **dev)
{
    return hba_create(o, dev, VIRTIO_BIND_PCI, "virtio-scsi-pci");
}

static int hba_mmio_create(const struct opts *o, void **dev)
{
    return hba_create(o, dev, VIRTIO_BIND_MMIO, "virtio-scsi-mmio");
}

static int hba_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct scsi_glue *d = dev->dev;
    unsigned n = d->nr_queues ? d->nr_queues : (unsigned)ctx->vm->nr_vcpus;
    int r;

    virtio_scsi_init(&d->scsi, d->bind.name, n < VIRTIO_SCSI_MAX_REQQ ? n : VIRTIO_SCSI_MAX_REQQ,
                     d->max_target);
    r = virtio_spread_groups(&d->scsi.vd, dev->iothreads, dev->nr_iothreads);
    if (r == VMM_OK)
        r = virtio_bind_attach(&d->bind, &d->scsi.vd, ctx);
    if (r != VMM_OK)
        return r;
    d->id   = dev->id;
    d->next = g_hbas;
    g_hbas  = d;
    return VMM_OK;
}

static void hba_reset(void *dev)
{
    struct scsi_glue *d = dev;

    virtio_bind_reset(&d->bind);
}

static const char *const hba_pci_props[] = {
    "driver", "num-queues", "max-target", "iothreads", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, NULL
};

static const char *const hba_mmio_props[] = {
    "driver", "num-queues", "max-target", "iothreads", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, NULL
};

#define HBA_DESC "SCSI controller for scsi-hd, num-queues=1..30 (default: the vCPU count), " \
                 "max-target=0..255 is the last SCSI id the guest scans (default: 255), " \
                 "iothreads=ID executes the commands on an --iothread thread"

VMM_DEVICE_TYPE(virtio_scsi_pci_device_type) = {
    .name   = "virtio-scsi-pci",
    .desc   = "virtio (modern virtio-pci) " HBA_DESC,
    .props  = hba_pci_props,
    .create = hba_pci_create,
    .attach = hba_attach,
    .reset  = hba_reset,
};

VMM_DEVICE_TYPE(virtio_scsi_mmio_device_type) = {
    .name   = "virtio-scsi-mmio",
    .desc   = "virtio (virtio-mmio) " HBA_DESC,
    .props  = hba_mmio_props,
    .create = hba_mmio_create,
    .attach = hba_attach,
    .reset  = hba_reset,
};

/* ------------------------------------------------------------------ */
/* 磁盘                                                                */
/* ------------------------------------------------------------------ */

struct hd_glue {
    char            *hba_id;            /* bus= 去掉 ".0"，没写时为 NULL */
    unsigned         target;
    unsigned         lun;               /* SCSI_LUN_INVALID 表示没写 */
    struct scsi_disk disk;
};

static int hd_create(const struct opts *o, void **dev)
{
    struct hd_glue *d;
    int r;

    if (!opts_require(o, "drive"))
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    r = opts_get_uint(o, "scsi-id", 0, VIRTIO_SCSI_TARGETS - 1, 0, &d->target);
    if (r == VMM_OK)
        r = opts_get_uint(o, "lun", 0, SCSI_MAX_LUN, SCSI_LUN_INVALID, &d->lun);
    if (r == VMM_OK)
        r = opts_get_bus(o, &d->hba_id);
    if (r != VMM_OK) {
        free(d);
        return r;
    }
    *dev = d;
    return VMM_OK;
}

static struct virtio_scsi *find_hba(const struct vmm_device *dev, const struct hd_glue *d)
{
    struct scsi_glue *h;

    if (!d->hba_id) {
        if (g_hbas && !g_hbas->next)
            return &g_hbas->scsi;
        vmm_err("--device %s: %s", dev->arg,
                g_hbas ? "there are several SCSI controllers, bus= must name one"
                       : "no SCSI controller before this disk");
        return NULL;
    }
    for (h = g_hbas; h; h = h->next)
        if (h->id && !strcmp(h->id, d->hba_id))
            return &h->scsi;
    vmm_err("--device %s: no SCSI controller with id '%s' (it must come before its disks)",
            dev->arg, d->hba_id);
    return NULL;
}

static unsigned first_free_lun(const struct virtio_scsi *s, unsigned target)
{
    const struct scsi_target *t = s->targets[target];
    unsigned lun = 0;

    while (t && scsi_target_find(t, lun))
        lun++;
    return lun;
}

static int hd_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct hd_glue *d = dev->dev;
    struct virtio_scsi *s = find_hba(dev, d);
    int r;

    (void)ctx;
    if (!s)
        return VMM_ERR_INVAL;
    if (d->target > virtio_scsi_max_target(s)) {
        vmm_err("--device %s: the guest scans the controller only up to target %u", dev->arg,
                virtio_scsi_max_target(s));
        return VMM_ERR_INVAL;
    }
    r = scsi_disk_init(&d->disk, dev->blk);
    if (r != VMM_OK)
        return r;
    if (d->lun == SCSI_LUN_INVALID)
        d->lun = first_free_lun(s, d->target);
    r = virtio_scsi_plug(s, d->target, d->lun, &d->disk);
    if (r == VMM_ERR_INVAL)
        vmm_err("--device %s: target %u has a disk at lun %u already, or no room for more than "
                "%d disks", dev->arg, d->target, d->lun, SCSI_TARGET_UNITS);
    if (r == VMM_OK)
        vmm_info("%s: target %u lun %u: drive %s (%llu blocks%s)", s->vd.name, d->target, d->lun,
                 dev->blk->id, (unsigned long long)d->disk.blocks,
                 dev->blk->read_only ? ", read-only" : "");
    return r;
}

static const char *const hd_props[] = { "driver", "drive", "bus", "scsi-id", "lun", NULL };

VMM_DEVICE_TYPE(scsi_hd_device_type) = {
    .name   = "scsi-hd",
    .desc   = "SCSI disk on drive=, attached to a SCSI controller before it; bus=ID.0, "
              "scsi-id=0..255, lun=0..16383",
    .props  = hd_props,
    .create = hd_create,
    .attach = hd_attach,
};
