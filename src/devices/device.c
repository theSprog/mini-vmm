/* src/devices/device.c — --device 的设备类型表，两阶段的约定见 devices/device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "devices/device.h"
#include "devices/ahci.h"
#include "devices/e1000.h"
#include "devices/edu.h"
#include "devices/pci_test.h"
#include "devices/pvpanic.h"
#include "virtio/balloon.h"
#include "virtio/mem.h"
#include "virtio/blk_device.h"
#include "virtio/fs_device.h"
#include "virtio/net.h"
#include "virtio/p9_device.h"
#include "virtio/rng.h"
#include "virtio/pmem.h"
#include "virtio/scsi_device.h"
#include "virtio/serial.h"
#include "virtio/vsock.h"

static const struct vmm_device_type *const device_types[] = {
    &ahci_device_type,
    &e1000_device_type,
    &edu_device_type,
    &pci_test_device_type,
    &pvpanic_device_type,
    &scsi_hd_device_type,
    &virtio_9p_pci_device_type,
    &virtio_9p_mmio_device_type,
    &virtio_balloon_pci_device_type,
    &virtio_balloon_mmio_device_type,
    &virtio_mem_pci_device_type,
    &virtio_mem_mmio_device_type,
    &virtio_blk_pci_device_type,
    &virtio_blk_mmio_device_type,
    &virtio_fs_pci_device_type,
    &virtio_fs_mmio_device_type,
    &virtio_net_pci_device_type,
    &virtio_net_mmio_device_type,
    &virtio_rng_pci_device_type,
    &virtio_rng_mmio_device_type,
    &virtio_scsi_pci_device_type,
    &virtio_scsi_mmio_device_type,
    &virtio_pmem_pci_device_type,
    &virtio_pmem_mmio_device_type,
    &virtio_serial_pci_device_type,
    &virtio_serial_mmio_device_type,
    &virtio_vsock_pci_device_type,
    &virtio_vsock_mmio_device_type,
    &virtconsole_device_type,
    &virtserialport_device_type,
};

#define NR_DEVICE_TYPES  (sizeof(device_types) / sizeof(device_types[0]))

void vmm_device_list_types(FILE *f)
{
    size_t i;

    fprintf(f, "Available --device drivers:\n");
    for (i = 0; i < NR_DEVICE_TYPES; i++)
        fprintf(f, "  %-14s %s\n", device_types[i]->name, device_types[i]->desc);
}

/* 类型自己的属性，加上每种设备都有的 id */
static int check_keys(const struct opts *o, const struct vmm_device_type *t)
{
    const char *allowed[64];
    size_t n = 0;

    while (t->props[n] && n < sizeof(allowed) / sizeof(allowed[0]) - 2) {
        allowed[n] = t->props[n];
        n++;
    }
    allowed[n++] = "id";
    allowed[n] = NULL;
    return opts_check_keys(o, allowed);
}

/* 属性 key 的值拷贝到 *out，没有这个属性时 *out 为 NULL */
static int copy_prop(const struct opts *o, const char *key, char **out)
{
    const char *v = opts_get(o, key);

    *out = NULL;
    if (!v)
        return VMM_OK;
    *out = strdup(v);
    return *out ? VMM_OK : VMM_ERR_NOMEM;
}

int vmm_device_parse(const char *arg, struct vmm_device *out, bool hotplug)
{
    const struct vmm_device_type *t = NULL;
    struct opts o;
    const char *driver;
    size_t i;
    int r;

    r = opts_parse(&o, "--device", arg, "driver");
    if (r != VMM_OK)
        return r;
    driver = opts_get(&o, "driver");
    if (!driver) {
        /* 第一个元素带了 '='，又没有显式写 driver= */
        vmm_err("--device %s: missing driver (see --device help)", arg);
        r = VMM_ERR_INVAL;
        goto out;
    }
    for (i = 0; i < NR_DEVICE_TYPES; i++)
        if (!strcmp(device_types[i]->name, driver))
            t = device_types[i];
    if (!t) {
        vmm_err("--device %s: unknown driver '%s' (see --device help)",
                arg, driver);
        r = VMM_ERR_INVAL;
        goto out;
    }
    if (hotplug && !t->unplug) {
        vmm_err("device_add %s: '%s' does not support hotplug", arg, driver);
        r = VMM_ERR_UNSUPPORTED;
        goto out;
    }
    r = check_keys(&o, t);
    if (r != VMM_OK)
        goto out;

    memset(out, 0, sizeof(*out));
    out->type = t;
    out->arg = arg;
    r = copy_prop(&o, "id", &out->id);
    if (r == VMM_OK && out->id && !opts_id_wellformed(out->id)) {
        vmm_err("--device %s: invalid id '%s' (a letter followed by letters, "
                "digits, '-', '.' or '_')", arg, out->id);
        r = VMM_ERR_INVAL;
    }
    if (r == VMM_OK)
        r = copy_prop(&o, "netdev", &out->netdev_id);
    if (r == VMM_OK)
        r = copy_prop(&o, "drive", &out->drive_id);
    if (r == VMM_OK)
        r = copy_prop(&o, "chardev", &out->chardev_id);
    if (r == VMM_OK)
        r = copy_prop(&o, "iothreads", &out->iothread_ids);
    if (r == VMM_OK)
        r = t->create(&o, &out->dev);
    if (r != VMM_OK)
        vmm_device_free_props(out);
out:
    opts_free(&o);
    return r;
}

void vmm_device_free_props(struct vmm_device *d)
{
    free(d->id);
    free(d->netdev_id);
    free(d->drive_id);
    free(d->chardev_id);
    free(d->iothread_ids);
    free(d->iothreads);
    d->iothreads = NULL;
    d->nr_iothreads = 0;
    d->id = d->netdev_id = d->drive_id = d->chardev_id = d->iothread_ids = NULL;
}

int vmm_device_attach(const struct vmm_device *d,
                      const struct vmm_attach_ctx *ctx)
{
    int r = d->type->attach(d, ctx);

    if (r == VMM_OK && d->type->reset)
        r = vmm_register_reset(ctx->vm, d->type->name, d->type->reset, d->dev);
    return r;
}
