/* src/devices/device.c — --device 的设备类型表，两阶段的约定见 devices/device.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "devices/device.h"

/* 链接器给名字是合法标识符的段生成的两个边界符号，见 VMM_DEVICE_TYPE */
extern const struct vmm_device_type *const __start_vmm_device_types[];
extern const struct vmm_device_type *const __stop_vmm_device_types[];

#define NR_DEVICE_TYPES  ((size_t)(__stop_vmm_device_types - __start_vmm_device_types))

/* 类型各自登记，两个设备用了同一个名字时编译和链接都不会报错，所以在这里检查。不检查的话用到
 * 的是哪一个取决于链接次序 */
static const struct vmm_device_type *find_type(const char *arg, const char *name)
{
    const struct vmm_device_type *found = NULL;
    size_t i;

    for (i = 0; i < NR_DEVICE_TYPES; i++) {
        if (strcmp(__start_vmm_device_types[i]->name, name))
            continue;
        if (found) {
            vmm_err("--device %s: two device types are named '%s' (\"%s\" and \"%s\")",
                    arg, name, found->desc, __start_vmm_device_types[i]->desc);
            return NULL;
        }
        found = __start_vmm_device_types[i];
    }
    if (!found)
        vmm_err("--device %s: unknown driver '%s' (see --device help)", arg, name);
    return found;
}

static int by_name(const void *a, const void *b)
{
    const struct vmm_device_type *const *x = a, *const *y = b;

    return strcmp((*x)->name, (*y)->name);
}

/* 段里的次序是链接次序，没有意义，所以按名字排序 */
void vmm_device_list_types(FILE *f)
{
    const struct vmm_device_type *sorted[NR_DEVICE_TYPES];
    size_t i;

    memcpy(sorted, __start_vmm_device_types, sizeof(sorted));
    qsort(sorted, NR_DEVICE_TYPES, sizeof(sorted[0]), by_name);
    fprintf(f, "Available --device drivers:\n");
    for (i = 0; i < NR_DEVICE_TYPES; i++)
        fprintf(f, "  %-18s %s\n", sorted[i]->name, sorted[i]->desc);
}

/* 段里在 i 之前的类型是否已经给出过同一个函数 */
static bool monitor_seen(size_t i)
{
    size_t j;

    for (j = 0; j < i; j++)
        if (__start_vmm_device_types[j]->monitor == __start_vmm_device_types[i]->monitor)
            return true;
    return false;
}

int vmm_device_monitor_register(struct monitor *m)
{
    size_t i;
    int r;

    for (i = 0; i < NR_DEVICE_TYPES; i++) {
        const struct vmm_device_type *t = __start_vmm_device_types[i];

        if (!t->monitor || monitor_seen(i))
            continue;
        r = t->monitor(m);
        if (r != VMM_OK) {
            vmm_err("%s: cannot register its monitor commands", t->name);
            return r;
        }
    }
    return VMM_OK;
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
    t = find_type(arg, driver);
    if (!t) {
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
