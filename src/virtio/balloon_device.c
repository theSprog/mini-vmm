/* src/virtio/balloon_device.c — --device virtio-balloon-*，monitor 的 balloon 和 info balloon
 *
 * info balloon 要等 guest 的驱动现做一份统计，所以回复是异步的：请求挂在 waiters 上，统计
 * 到了、设备复位或者等得太久时一起完成。登记和完成都在持 io_lock 时做，正文由 finish 在
 * I/O 线程上写。 */
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

#include "vmm.h"
#include "memory.h"
#include "monitor.h"
#include "opts.h"
#include "io/event_loop.h"
#include "virtio/balloon.h"
#include "virtio/bind.h"

/* 等统计的上限。驱动只是读几个计数器，正常是毫秒级；兜的是 guest 停在调试器里、已经崩溃
 * 或者 workqueue 被冻结，那时统计不会来 */
#define STATS_TIMEOUT_MS 1000

struct waiter {
    struct mon_req *req;
    bool            fresh;      /* 等到了，否则是超时或者复位 */
    struct waiter  *next;
};

struct balloon_glue {
    struct virtio_bind    bind;
    struct virtio_balloon balloon;
    bool                  deflate_on_oom, free_page_reporting;
    struct vmm_vm        *vm;
    int                   timer_fd;
    struct waiter        *waiters;      /* vm->io_lock */
};

/* 只有一个，见 virtio/balloon.h 的限制 */
static struct balloon_glue *g_balloon;

/* ------------------------------------------------------------------ */
/* --device                                                            */
/* ------------------------------------------------------------------ */

/* 持 io_lock 时调用 */
static void finish_waiters(void *opaque, bool fresh)
{
    struct balloon_glue *d = opaque;
    struct waiter *w;

    while ((w = d->waiters)) {
        d->waiters = w->next;
        w->fresh = fresh;
        mon_req_post(w->req);
    }
}

static void on_timer(void *opaque, int fd, uint32_t events)
{
    struct balloon_glue *d = opaque;
    uint64_t n;

    (void)events;
    lock_take(&d->vm->io_lock);
    /* 读不到说明定时器在事件取出之后被重新设过，那是给后来的请求用的 */
    if (read(fd, &n, sizeof(n)) == sizeof(n))
        finish_waiters(d, false);
    lock_release(&d->vm->io_lock);
}

static int balloon_create(const struct opts *o, void **dev, enum virtio_bind_kind kind,
                          const char *name)
{
    struct balloon_glue *d = calloc(1, sizeof(*d));

    if (!d)
        return VMM_ERR_NOMEM;
    d->timer_fd = -1;
    if (opts_get_bool(o, "deflate-on-oom", false, &d->deflate_on_oom) != VMM_OK ||
        opts_get_bool(o, "free-page-reporting", false, &d->free_page_reporting) != VMM_OK ||
        virtio_bind_get_opts(&d->bind, kind, name, o) != VMM_OK) {
        free(d);
        return VMM_ERR_INVAL;
    }
    *dev = d;
    return VMM_OK;
}

static int balloon_pci_create(const struct opts *o, void **dev)
{
    return balloon_create(o, dev, VIRTIO_BIND_PCI, "virtio-balloon-pci");
}

static int balloon_mmio_create(const struct opts *o, void **dev)
{
    return balloon_create(o, dev, VIRTIO_BIND_MMIO, "virtio-balloon-mmio");
}

static int balloon_attach(const struct vmm_device *dev, const struct vmm_attach_ctx *ctx)
{
    struct balloon_glue *d = dev->dev;
    int r;

    if (g_balloon) {
        vmm_err("--device %s: the VM already has a balloon", dev->arg);
        return VMM_ERR_INVAL;
    }
    if (mem_allow_discard(ctx->vm, d->bind.name) != VMM_OK)
        return VMM_ERR_INVAL;
    d->vm = ctx->vm;
    d->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (d->timer_fd < 0) {
        vmm_err("%s: timerfd_create: %s", d->bind.name, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(ctx->loop, d->timer_fd, EPOLLIN, on_timer, d);
    if (r != VMM_OK)
        return r;
    d->balloon.stats_done = finish_waiters;
    d->balloon.stats_opaque = d;
    virtio_balloon_init(&d->balloon, d->bind.name, d->deflate_on_oom, d->free_page_reporting);
    r = virtio_bind_attach(&d->bind, &d->balloon.vd, ctx);
    if (r == VMM_OK)
        g_balloon = d;
    return r;
}

static void balloon_dev_reset(void *dev)
{
    virtio_bind_reset(&((struct balloon_glue *)dev)->bind);
}

void virtio_balloon_stop(void)
{
    if (!g_balloon)
        return;
    lock_take(&g_balloon->vm->io_lock);
    finish_waiters(g_balloon, false);
    lock_release(&g_balloon->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* monitor                                                             */
/* ------------------------------------------------------------------ */

#define PAGES_PER_MIB (1u << (20 - VIRTIO_BALLOON_PFN_SHIFT))

/* balloon <MiB>：和 HMP 一样，参数是留给 guest 的内存，不是气球的大小 */
static int cmd_balloon(struct mon_req *req, int argc, char **argv)
{
    struct balloon_glue *d = g_balloon;
    unsigned long long mib;
    uint64_t ram;
    char *end;

    (void)argc;
    if (!d)
        return mon_err(req, "balloon: the VM has no virtio-balloon device");
    ram = d->vm->mem.ram_size >> 20;
    errno = 0;
    mib = strtoull(argv[1], &end, 10);
    if (argv[1][0] < '0' || argv[1][0] > '9' || *end || errno || mib < 1 || mib > ram)
        return mon_err(req, "balloon: '%s' is not a number of MiB from 1 to %" PRIu64, argv[1],
                       ram);
    lock_take(&d->vm->io_lock);
    virtio_balloon_set_target(&d->balloon, (uint32_t)(ram - mib) * PAGES_PER_MIB);
    lock_release(&d->vm->io_lock);
    return MON_OK;
}

static void print_stats(FILE *f, const struct virtio_balloon *b)
{
    static const char *const names[VIRTIO_BALLOON_S_NR] = VIRTIO_BALLOON_S_NAMES;
    unsigned i;

    for (i = 0; i < VIRTIO_BALLOON_S_NR; i++)
        if (b->stats_have & (1u << i))
            fprintf(f, "  %-20s %" PRIu64 "\n", names[i], b->stats[i]);
}

/* w 为 NULL 表示没有去要统计，因为驱动没有在工作 */
static void report(FILE *f, struct balloon_glue *d, const struct waiter *w)
{
    const struct virtio_balloon *b = &d->balloon;
    uint64_t ram;

    lock_take(&d->vm->io_lock);
    ram = d->vm->mem.ram_size >> 20;
    fprintf(f, "  %s: target %" PRIu64 " MiB, actual %" PRIu64 " MiB, of %" PRIu64 " MiB\n",
            d->bind.name, ram - virtio_balloon_target(b) / PAGES_PER_MIB,
            ram - virtio_balloon_actual(b) / PAGES_PER_MIB, ram);
    fprintf(f, "  given back so far: %" PRIu64 " MiB from the balloon, %" PRIu64 " MiB of "
            "reported free pages\n", b->inflated >> 20, b->reported >> 20);
    if (!w)
        fprintf(f, "  no statistics: no driver is using the device\n");
    else if (!w->fresh)
        fprintf(f, "  no statistics: the guest driver did not answer\n");
    else
        print_stats(f, b);
    lock_release(&d->vm->io_lock);
}

static int info_balloon_finish(struct mon_req *req)
{
    struct waiter *w = mon_req_defer_opaque(req);

    if (!mon_req_orphaned(req))
        report(mon_out(req), g_balloon, w);
    free(w);
    return MON_OK;
}

static int info_balloon(struct mon_req *req, int argc, char **argv)
{
    static const struct itimerspec timeout = {
        .it_value = { STATS_TIMEOUT_MS / 1000, STATS_TIMEOUT_MS % 1000 * 1000000L },
    };
    struct balloon_glue *d = g_balloon;
    struct waiter *w;
    bool asked;

    (void)argc; (void)argv;
    if (!d)
        return mon_err(req, "info balloon: the VM has no virtio-balloon device");
    w = calloc(1, sizeof(*w));
    if (!w)
        return mon_err(req, "out of memory");
    lock_take(&d->vm->io_lock);
    asked = virtio_balloon_request_stats(&d->balloon);
    if (asked) {
        w->req = req;
        w->next = d->waiters;
        d->waiters = w;
        mon_req_defer(req, info_balloon_finish, w);
        if (timerfd_settime(d->timer_fd, 0, &timeout, NULL) != 0)
            vmm_warn("%s: timerfd_settime: %s", d->bind.name, strerror(errno));
    }
    lock_release(&d->vm->io_lock);
    if (asked)
        return MON_PENDING;
    free(w);
    report(mon_out(req), d, NULL);
    return MON_OK;
}

static int balloon_monitor(struct monitor *m)
{
    const struct mon_cmd cmd = {
        "balloon", "<MiB>", "ask the guest to give back all memory above this size", 1, 1,
        cmd_balloon, NULL,
    };
    const struct mon_cmd info = {
        "balloon", "", "balloon size and the memory statistics of the guest", 0, 0,
        info_balloon, NULL,
    };
    int r = monitor_register(m, MON_TOP, &cmd);

    return r == VMM_OK ? monitor_register(m, MON_INFO, &info) : r;
}

/* ------------------------------------------------------------------ */
/* 类型                                                                */
/* ------------------------------------------------------------------ */

#define BALLOON_PROPS "deflate-on-oom", "free-page-reporting"

static const char *const balloon_pci_props[] = {
    "driver", VIRTIO_PCI_PROPS, VIRTIO_BIND_PROPS, BALLOON_PROPS, NULL
};

static const char *const balloon_mmio_props[] = {
    "driver", VIRTIO_MMIO_PROPS, VIRTIO_BIND_PROPS, BALLOON_PROPS, NULL
};

#define BALLOON_DESC "memory balloon: returns guest memory to the host, see the monitor "       \
                     "commands balloon and info balloon; deflate-on-oom=on lets the guest "     \
                     "take pages back when it runs out, free-page-reporting=on returns free "   \
                     "pages all the time"

VMM_DEVICE_TYPE(virtio_balloon_pci_device_type) = {
    .name   = "virtio-balloon-pci",
    .desc   = "virtio (modern virtio-pci) " BALLOON_DESC,
    .props  = balloon_pci_props,
    .create = balloon_pci_create,
    .attach = balloon_attach,
    .reset  = balloon_dev_reset,
    .monitor = balloon_monitor,
};

VMM_DEVICE_TYPE(virtio_balloon_mmio_device_type) = {
    .name   = "virtio-balloon-mmio",
    .desc   = "virtio (virtio-mmio) " BALLOON_DESC,
    .props  = balloon_mmio_props,
    .create = balloon_mmio_create,
    .attach = balloon_attach,
    .reset  = balloon_dev_reset,
    .monitor = balloon_monitor,
};
