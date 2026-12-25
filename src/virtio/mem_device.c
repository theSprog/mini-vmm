/* src/virtio/mem_device.c — --device virtio-mem-*，monitor 的 virtio-mem 和 info virtio-mem */
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "mem_plug.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/mem.h"

/* Linux 在 x86 上添加内存的单位，host 内存 64 GiB 以上的 guest 会用更大的 */
#define LINUX_MEMORY_BLOCK (128ULL << 20)

struct mem_glue {
    struct virtio_bind bind;
    struct virtio_mem  mem;
    const char        *id;
    uint64_t           size, block_size, requested;
    struct mem_glue   *next;
};

/* 按挂载的次序 */
static struct mem_glue *g_mems;

/* ------------------------------------------------------------------ */
/* --device                                                            */
/* ------------------------------------------------------------------ */

static int check_sizes(const struct mem_glue *d, const char *name)
{
    if (d->block_size < MEM_BLOCK_MIN || d->block_size & (d->block_size - 1)) {
        vmm_err("%s: block-size must be a power of two and at least %llu MiB", name,
                MEM_BLOCK_MIN >> 20);
        return VMM_ERR_INVAL;
    }
    if (!d->size || d->size % d->block_size || d->requested % d->block_size) {
        vmm_err("%s: size and requested-size must be multiples of block-size (%" PRIu64
                " MiB), and size must not be 0", name, d->block_size >> 20);
        return VMM_ERR_INVAL;
    }
    if (d->requested > d->size) {
        vmm_err("%s: requested-size is larger than size", name);
        return VMM_ERR_INVAL;
    }
    if (d->size % LINUX_MEMORY_BLOCK)
        vmm_warn("%s: Linux adds memory in units of %llu MiB, it cannot use the last part of a "
                 "region of %" PRIu64 " MiB", name, LINUX_MEMORY_BLOCK >> 20, d->size >> 20);
    return VMM_OK;
}

static int mem_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                      const char *name)
{
    struct mem_glue *d;

    if (!opts_require(o, "id") || !opts_require(o, "size"))
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (opts_get_size(o, "size", 0, &d->size) != VMM_OK ||
        opts_get_size(o, "block-size", MEM_BLOCK_MIN, &d->block_size) != VMM_OK ||
        opts_get_size(o, "requested-size", 0, &d->requested) != VMM_OK ||
        check_sizes(d, name) != VMM_OK ||
        virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    *dev = d;
    return VMM_OK;
}

static int mem_pci_create(const struct opts *o, void **dev)
{
    return mem_create(o, dev, VIRTIO_BIND_PCI, "virtio-mem-pci");
}

static int mem_mmio_create(const struct opts *o, void **dev)
{
    return mem_create(o, dev, VIRTIO_BIND_MMIO, "virtio-mem-mmio");
}

static int mem_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct mem_glue *d = dev->dev, **p;
    uint64_t gpa = mem_free_gpa(ctx->vm);
    int r;

    /* 1 GiB 对齐的起点对更大的块不够 */
    gpa = (gpa + d->block_size - 1) & ~(d->block_size - 1);
    r = mem_plug_add(ctx->vm, gpa, d->size, d->block_size);
    if (r != VMM_OK)
        return r;
    d->id = dev->id;
    virtio_mem_init(&d->mem, d->bind.name, ctx->vm, gpa, d->requested);
    r = virtio_bind_attach(&d->bind, &d->mem.vd, ctx);
    if (r != VMM_OK)
        return r;
    for (p = &g_mems; *p; p = &(*p)->next)
        ;
    *p = d;
    return VMM_OK;
}

static void mem_dev_reset(void *dev)
{
    struct mem_glue *d = dev;

    virtio_bind_reset(&d->bind);
    virtio_mem_system_reset(&d->mem);
}

/* ------------------------------------------------------------------ */
/* monitor                                                             */
/* ------------------------------------------------------------------ */

static int cmd_virtio_mem(struct mon_req *req, int argc, char **argv)
{
    uint64_t block, max;
    struct mem_glue *d;
    unsigned long long mib;
    char *end;

    (void)argc;
    for (d = g_mems; d && strcmp(d->id, argv[1]); d = d->next)
        ;
    if (!d)
        return mon_err(req, "virtio-mem: there is no virtio-mem device '%s'", argv[1]);
    block = d->block_size >> 20;
    max   = d->size >> 20;
    errno = 0;
    mib = strtoull(argv[2], &end, 10);
    if (argv[2][0] < '0' || argv[2][0] > '9' || *end || errno || mib > max || mib % block)
        return mon_err(req, "virtio-mem: '%s' is not a multiple of %" PRIu64 " MiB from 0 to %"
                       PRIu64, argv[2], block, max);
    lock_take(&d->mem.vm->io_lock);
    virtio_mem_request(&d->mem, (uint64_t)mib << 20);
    lock_release(&d->mem.vm->io_lock);
    return MON_OK;
}

static int info_virtio_mem(struct mon_req *req, int argc, char **argv)
{
    struct mem_glue *d;

    (void)argc; (void)argv;
    if (!g_mems)
        return mon_err(req, "info virtio-mem: the VM has no virtio-mem device");
    lock_take(&g_mems->mem.vm->io_lock);
    for (d = g_mems; d; d = d->next)
        fprintf(mon_out(req), "  %s: requested %" PRIu64 " MiB, plugged %" PRIu64 " MiB, of %"
                PRIu64 " MiB in blocks of %" PRIu64 " MiB at GPA 0x%" PRIx64 "\n", d->id,
                (uint64_t)le64toh(d->mem.cfg.requested_size) >> 20,
                d->mem.slot->blocks->plugged_size >> 20, d->size >> 20, d->block_size >> 20,
                d->mem.slot->gpa);
    lock_release(&g_mems->mem.vm->io_lock);
    return MON_OK;
}

static int mem_monitor(struct monitor *m)
{
    const struct mon_cmd cmd = {
        "virtio-mem", "<id> <MiB>", "ask the guest to use this much memory of a virtio-mem device",
        2, 2, cmd_virtio_mem, NULL,
    };
    const struct mon_cmd info = {
        "virtio-mem", "", "requested and plugged size of the virtio-mem devices", 0, 0,
        info_virtio_mem, NULL,
    };
    int r = monitor_register(m, MON_TOP, &cmd);

    return r == VMM_OK ? monitor_register(m, MON_INFO, &info) : r;
}

/* ------------------------------------------------------------------ */
/* 类型                                                                */
/* ------------------------------------------------------------------ */

#define MEM_PROPS "size", "requested-size", "block-size"

static const char *const mem_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, MEM_PROPS, NULL
};

static const char *const mem_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, MEM_PROPS, NULL
};

#define MEM_DESC "memory that can be added and removed while the guest runs: id= and size= (the " \
                 "most it can hold) are required, requested-size= is plugged from the start, "    \
                 "see the monitor command virtio-mem"

VMM_DEVICE_TYPE(virtio_mem_pci_device_type) = {
    .name   = "virtio-mem-pci",
    .desc   = "virtio (modern virtio-pci) " MEM_DESC,
    .props  = mem_pci_props,
    .create = mem_pci_create,
    .attach = mem_attach,
    .reset  = mem_dev_reset,
    .monitor = mem_monitor,
};

VMM_DEVICE_TYPE(virtio_mem_mmio_device_type) = {
    .name   = "virtio-mem-mmio",
    .desc   = "virtio (virtio-mmio) " MEM_DESC,
    .props  = mem_mmio_props,
    .create = mem_mmio_create,
    .attach = mem_attach,
    .reset  = mem_dev_reset,
    .monitor = mem_monitor,
};
