/* src/virtio/kv_device.c — --device virtio-kv-*，monitor 的 kv 和 info kv
 *
 * 键和值可以是任意字节，命令行里写的是文本：列出时不可打印的字节写成 \xNN，写入时原样使用命
 * 令的参数。 */
#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/kv.h"

#define DEFAULT_CAPACITY  (1ull << 20)
#define DEFAULT_MAX_VALUE 4096
/* host 为 guest 写的内容分配内存，上限防止一个写错的数字让 guest 用光它 */
#define MAX_CAPACITY      (64ull << 20)
/* list 每个值、每次最多打印这么多。guest 能写进来的内容比 monitor 一次回复的上限多得多，超过
 * 上限的客户端会被断开 */
#define LIST_VALUE        64
#define LIST_KEYS         256

struct kv_glue {
    struct virtio_bind bind;
    struct virtio_kv   kv;
    const char        *id;
    struct vmm_vm     *vm;
    uint64_t           capacity, max_value;
    bool               wait, cas;
    struct kv_glue    *next;
};

/* 按挂载的次序 */
static struct kv_glue *g_kvs;

/* ------------------------------------------------------------------ */
/* --device                                                            */
/* ------------------------------------------------------------------ */

static int kv_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                     const char *name)
{
    struct kv_glue *d;

    if (!opts_require(o, "id"))
        return VMM_ERR_INVAL;
    d = calloc(1, sizeof(*d));
    if (!d)
        return VMM_ERR_NOMEM;
    if (opts_get_size(o, "capacity", DEFAULT_CAPACITY, &d->capacity) != VMM_OK ||
        opts_get_size(o, "max-value", DEFAULT_MAX_VALUE, &d->max_value) != VMM_OK ||
        opts_get_bool(o, "wait", true, &d->wait) != VMM_OK ||
        opts_get_bool(o, "cas", true, &d->cas) != VMM_OK ||
        virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK)
        goto invalid;
    if (d->capacity > MAX_CAPACITY || !d->max_value || d->max_value > VIRTIO_KV_MAX_VALUE) {
        vmm_err("%s: capacity is at most %llu MiB, max-value is 1 to %u bytes", name,
                MAX_CAPACITY >> 20, VIRTIO_KV_MAX_VALUE);
        goto invalid;
    }
    *dev = d;
    return VMM_OK;

invalid:
    free(d);
    return VMM_ERR_INVAL;
}

static int kv_pci_create(const struct opts *o, void **dev)
{
    return kv_create(o, dev, VIRTIO_BIND_PCI, "virtio-kv-pci");
}

static int kv_mmio_create(const struct opts *o, void **dev)
{
    return kv_create(o, dev, VIRTIO_BIND_MMIO, "virtio-kv-mmio");
}

static int kv_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct kv_glue *d = dev->dev, **p;
    int r;

    d->id = dev->id;
    d->vm = ctx->vm;
    virtio_kv_init(&d->kv, d->bind.name, d->capacity, (uint32_t)d->max_value, d->wait, d->cas);
    r = virtio_bind_attach(&d->bind, &d->kv.vd, ctx);
    if (r != VMM_OK)
        return r;
    for (p = &g_kvs; *p; p = &(*p)->next)
        ;
    *p = d;
    return VMM_OK;
}

static void kv_dev_reset(void *dev)
{
    virtio_bind_reset(&((struct kv_glue *)dev)->bind);
}

/* ------------------------------------------------------------------ */
/* monitor                                                             */
/* ------------------------------------------------------------------ */

static void print_bytes(FILE *f, const uint8_t *p, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++)
        if (isprint(p[i]) && p[i] != '\\')
            fputc(p[i], f);
        else
            fprintf(f, "\\x%02x", p[i]);
}

static void print_entry(FILE *f, const struct kv_entry *e, uint32_t max)
{
    fputs("  ", f);
    print_bytes(f, e->data, e->key_len);
    fprintf(f, " version=%" PRIu64 " value=", e->version);
    print_bytes(f, kv_value(e), e->value_len < max ? e->value_len : max);
    if (e->value_len > max)
        fprintf(f, "... (%u bytes)", e->value_len);
    fputc('\n', f);
}

static int kv_list(struct mon_req *req, struct virtio_kv *kv, char **argv)
{
    const struct kv_entry *e = kv_store_next(&kv->store, "", 0);
    unsigned n;

    (void)argv;
    for (n = 0; e && n < LIST_KEYS; n++) {
        print_entry(mon_out(req), e, LIST_VALUE);
        e = kv_store_next(&kv->store, e->data, e->key_len);
    }
    if (e)
        fprintf(mon_out(req), "  ... and %zu more keys\n", kv->store.nr - n);
    return MON_OK;
}

static int kv_get(struct mon_req *req, struct virtio_kv *kv, char **argv)
{
    const struct kv_entry *e = kv_store_get(&kv->store, argv[0], (uint32_t)strlen(argv[0]));

    if (!e)
        return mon_err(req, "kv: there is no key '%s'", argv[0]);
    print_entry(mon_out(req), e, UINT32_MAX);
    return MON_OK;
}

static int kv_set(struct mon_req *req, struct virtio_kv *kv, char **argv)
{
    size_t key_len = strlen(argv[0]), len = strlen(argv[1]);

    if (key_len > VIRTIO_KV_MAX_KEY || len > le32toh(kv->cfg.max_value_len))
        return mon_err(req, "kv: a key has at most %u bytes, a value at most %u",
                       VIRTIO_KV_MAX_KEY, le32toh(kv->cfg.max_value_len));
    if (virtio_kv_set(kv, argv[0], (uint32_t)key_len, argv[1], (uint32_t)len) != KV_OK)
        return mon_err(req, "kv: no space, %" PRIu64 " of %" PRIu64 " bytes are used",
                       kv->store.used, kv->store.capacity);
    return MON_OK;
}

static int kv_del(struct mon_req *req, struct virtio_kv *kv, char **argv)
{
    if (virtio_kv_del(kv, argv[0], (uint32_t)strlen(argv[0])) != KV_OK)
        return mon_err(req, "kv: there is no key '%s'", argv[0]);
    return MON_OK;
}

static int kv_capacity(struct mon_req *req, struct virtio_kv *kv, char **argv)
{
    unsigned long long n;
    char *end;

    errno = 0;
    n = strtoull(argv[0], &end, 10);
    if (!isdigit((unsigned char)argv[0][0]) || *end || errno || n > MAX_CAPACITY)
        return mon_err(req, "kv: '%s' is not a number of bytes from 0 to %llu", argv[0],
                       MAX_CAPACITY);
    virtio_kv_set_capacity(kv, n);
    return MON_OK;
}

static const struct {
    const char *name;
    int         nargs;
    int       (*fn)(struct mon_req *req, struct virtio_kv *kv, char **argv);
} kv_cmds[] = {
    { "list", 0, kv_list }, { "get", 1, kv_get }, { "set", 2, kv_set }, { "del", 1, kv_del },
    { "capacity", 1, kv_capacity },
};

static int cmd_kv(struct mon_req *req, int argc, char **argv)
{
    struct kv_glue *d;
    size_t i;
    int r;

    for (d = g_kvs; d && strcmp(d->id, argv[1]); d = d->next)
        ;
    if (!d)
        return mon_err(req, "kv: there is no virtio-kv device '%s'", argv[1]);
    for (i = 0; i < sizeof(kv_cmds) / sizeof(kv_cmds[0]); i++) {
        if (strcmp(argv[2], kv_cmds[i].name) || argc != 3 + kv_cmds[i].nargs)
            continue;
        lock_take(&d->vm->io_lock);
        r = kv_cmds[i].fn(req, &d->kv, argv + 3);
        lock_release(&d->vm->io_lock);
        return r;
    }
    return mon_err(req, "kv: expected list, get KEY, set KEY VALUE, del KEY or capacity BYTES");
}

static int info_kv(struct mon_req *req, int argc, char **argv)
{
    struct kv_glue *d;

    (void)argc; (void)argv;
    for (d = g_kvs; d; d = d->next) {
        lock_take(&d->vm->io_lock);
        fprintf(mon_out(req), "  %s: %s, keys %zu, used %" PRIu64 " of %" PRIu64 " bytes, "
                "waits %u\n", d->id, d->bind.name, d->kv.store.nr, d->kv.store.used,
                d->kv.store.capacity, d->kv.nr_parked);
        lock_release(&d->vm->io_lock);
    }
    return MON_OK;
}

static int kv_monitor(struct monitor *m)
{
    const struct mon_cmd cmd = {
        "kv", "<id> list|get KEY|set KEY VALUE|del KEY|capacity BYTES",
        "read and change the table of a virtio-kv device", 2, 4, cmd_kv, NULL,
    };
    const struct mon_cmd info = {
        "kv", "", "the virtio-kv devices, how full they are and how many guest waits they hold",
        0, 0, info_kv, NULL,
    };
    int r = monitor_register(m, MON_TOP, &cmd);

    return r == VMM_OK ? monitor_register(m, MON_INFO, &info) : r;
}

/* ------------------------------------------------------------------ */
/* 类型                                                                */
/* ------------------------------------------------------------------ */

#define KV_PROPS "capacity", "max-value", "wait", "cas"

static const char *const kv_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, KV_PROPS, NULL
};

static const char *const kv_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, KV_PROPS, NULL
};

#define KV_DESC \
    "table of keys and values shared with the guest, this project's own device: " \
    "id=, capacity= (default 1M), max-value= (default 4K), wait=on|off and cas=on|off " \
    "offer its two features, see the monitor commands kv and info kv"

VMM_DEVICE_TYPE(virtio_kv_pci_device_type) = {
    .name    = "virtio-kv-pci",
    .desc    = "virtio (modern virtio-pci) " KV_DESC,
    .props   = kv_pci_props,
    .create  = kv_pci_create,
    .attach  = kv_attach,
    .reset   = kv_dev_reset,
    .monitor = kv_monitor,
};

VMM_DEVICE_TYPE(virtio_kv_mmio_device_type) = {
    .name    = "virtio-kv-mmio",
    .desc    = "virtio (virtio-mmio) " KV_DESC,
    .props   = kv_mmio_props,
    .create  = kv_mmio_create,
    .attach  = kv_attach,
    .reset   = kv_dev_reset,
    .monitor = kv_monitor,
};
