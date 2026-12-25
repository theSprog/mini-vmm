/* src/virtio/faults.c — 改变 virtio 设备完成和通知的时机，见 include/virtio/faults.h
 *
 * 每个队列有一个 vq_sink：设备 push 的完成先记在 held[] 里，vq_flush 时决定推迟多久，到时
 * 间由主循环上的定时器写进 used ring 并通知驱动。 */
#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "virtio/faults.h"
#include "virtio/virtio.h"

#define NEVER        UINT64_MAX
/* 只给 batch 不给 delay 时，凑不齐一批最多等这么久 */
#define BATCH_WAIT_US 1000u

/* 每一种决定用自己的随机数序列，加一种注入不会改变别的决定 */
enum roll { ROLL_DELAY = 1, ROLL_ORDER, ROLL_IRQ_DELAY, ROLL_IRQ_EXTRA, ROLL_CONFIG };

/* 一个设备已经做完、驱动还没看到的完成 */
struct held {
    struct vq_ref ref;
    uint32_t      written;
    uint32_t      n;        /* 本队列的第几个完成，从 1 开始 */
    uint64_t      due;      /* 什么时候交出，单调时钟的微秒 */
    uint64_t      order;    /* 同时到期的，这个值小的先交出 */
};

struct fault_queue {
    struct virtio_faults *f;
    unsigned     qi;
    int          timer_fd;
    struct held *held;      /* 按设备完成的次序，容量是 Queue Size */
    unsigned     nr_held;
    unsigned     nr_new;    /* held 末尾还没有经过 vq_flush 的个数 */
    uint64_t     irq_due;   /* 推迟着的通知，NEVER 表示没有 */
    bool         config_due;
    uint32_t     flushes, notifications;
    struct {
        uint64_t completions, delayed, reordered, irqs_delayed, irqs_merged, irqs_extra, configs,
                 dropped;
    } count;
};

struct virtio_faults {
    struct virtio_faults      *next;
    struct virtio_dev         *vd;
    struct virtio_fault_config cfg;
    FILE                      *log;
    uint64_t                   steps;   /* 见过的寄存器访问 */
    bool                       fired;   /* at 那一步已经走到 */
    atomic_bool                wronged; /* wrong 已经用掉 */
    struct fault_queue         q[];
};

/* 正在注入的设备 */
static struct virtio_faults *g_active;

static uint64_t now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* 每行开头是时刻，其余部分只取决于种子和请求 */
#define fault_log(f, fmt, ...)                                                \
    do {                                                                      \
        if ((f)->log)                                                         \
            fprintf((f)->log, "%" PRIu64 " " fmt "\n", now_us(), ##__VA_ARGS__); \
    } while (0)

/* ------------------------------------------------------------------ */
/* 决定                                                                */
/* ------------------------------------------------------------------ */

/* splitmix64 的混合函数：输入差一位，输出各位都有一半机会翻转 */
static uint64_t mix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static uint64_t roll(const struct fault_queue *q, enum roll kind, uint32_t n)
{
    return mix(mix(mix(q->f->cfg.seed) ^ (uint64_t)kind << 32 ^ q->qi) ^ n);
}

static unsigned roll_us(const struct fault_queue *q, enum roll kind, uint32_t n, unsigned max)
{
    return (unsigned)(roll(q, kind, n) % (max + 1ull));
}

static bool roll_pct(const struct fault_queue *q, enum roll kind, uint32_t n, unsigned pct)
{
    return roll(q, kind, n) % 100 < pct;
}

static bool may_reorder(const struct fault_queue *q)
{
    return q->f->cfg.reorder && (q->f->vd->unordered_queues >> q->qi & 1);
}

/* 给刚交来的完成决定交出的时刻和次序。不能打乱次序的队列上，这一次 vq_flush 的几个同时到
 * 期，也不早于前面的 */
static void decide(struct fault_queue *q, uint64_t now)
{
    const struct virtio_fault_config *c = &q->f->cfg;
    struct held *h = q->held + q->nr_held - q->nr_new, *end = q->held + q->nr_held;
    const uint32_t last = end[-1].n;
    const uint64_t before = q->nr_held > q->nr_new ? h[-1].due : 0;
    const bool free_order = may_reorder(q);

    for (; h < end; h++) {
        unsigned us = c->batch ? (c->delay_us ? c->delay_us : BATCH_WAIT_US)
                               : roll_us(q, ROLL_DELAY, free_order ? h->n : last, c->delay_us);

        h->due = now + us;
        h->order = free_order ? roll(q, ROLL_ORDER, h->n) : h->n;
        if (!free_order && h->due < before)
            h->due = before;
        q->count.delayed += us != 0;
        fault_log(q->f, "q%u completion %u written %u held %u us", q->qi, h->n, h->written, us);
    }
}

/* ------------------------------------------------------------------ */
/* 交给驱动                                                            */
/* ------------------------------------------------------------------ */

static void arm(struct fault_queue *q)
{
    struct itimerspec ts;
    uint64_t due = q->config_due ? 0 : q->irq_due;
    unsigned i;

    for (i = 0; i < q->nr_held; i++)
        if (q->held[i].due < due)
            due = q->held[i].due;
    memset(&ts, 0, sizeof(ts));
    if (due != NEVER) {
        ts.it_value.tv_sec = (time_t)(due / 1000000u);
        ts.it_value.tv_nsec = (long)(due % 1000000u * 1000u) + 1;   /* 0 表示关掉定时器 */
    }
    if (timerfd_settime(q->timer_fd, TFD_TIMER_ABSTIME, &ts, NULL) != 0)
        vmm_err("%s: timerfd_settime: %s", q->f->vd->name, strerror(errno));
}

/* held 里到期的完成中应该最先交出的，没有时返回 NULL */
static struct held *next_due(struct fault_queue *q, uint64_t now)
{
    struct held *best = NULL, *h;

    for (h = q->held; h < q->held + q->nr_held; h++)
        if (h->due <= now && (!best || h->order < best->order))
            best = h;
    return best;
}

/* 按 cfg.wrong 写一个不合规范的 used 条目 */
static void push_wrong(struct fault_queue *q, const struct held *h)
{
    /* 队列的容量是 16 位的 id 能表示的一半，最高位置一就一定越界 */
    static const uint16_t beyond = 0x8000;
    static const uint32_t extra = 1u << 20;
    const enum virtio_fault_wrong wrong = q->f->cfg.wrong;
    struct vq *vq = &q->f->vd->queues[q->qi].vq;
    struct vq_ref ref = h->ref;

    if (wrong == VIRTIO_FAULT_WRONG_ID)
        ref.id |= beyond;
    fault_log(q->f, "q%u completion %u is wrong: id %u length %u%s", q->qi, h->n, ref.id,
              h->written + (wrong == VIRTIO_FAULT_WRONG_LEN ? extra : 0),
              wrong == VIRTIO_FAULT_WRONG_REPEAT ? " twice" : "");
    vq_push_now(vq, &ref, h->written + (wrong == VIRTIO_FAULT_WRONG_LEN ? extra : 0));
    if (wrong == VIRTIO_FAULT_WRONG_REPEAT)
        vq_push_now(vq, &ref, h->written);
}

/* 把到期的完成写进 used ring，返回个数。凑够一批时全部算到期。之后由调用方通知驱动 */
static unsigned release(struct fault_queue *q, uint64_t now)
{
    struct vq *vq = &q->f->vd->queues[q->qi].vq;
    const unsigned batch = q->f->cfg.batch;
    struct held *h;
    unsigned n = 0;

    if (batch && q->nr_held >= batch)
        now = NEVER;
    while ((h = next_due(q, now))) {
        q->count.reordered += h != q->held;
        if (q->f->cfg.wrong && !atomic_exchange(&q->f->wronged, true))
            push_wrong(q, h);
        else
            vq_push_now(vq, &h->ref, h->written);
        memmove(h, h + 1, (size_t)(q->held + --q->nr_held - h) * sizeof(*h));
        n++;
    }
    if (n)
        vq_flush_now(vq);
    return n;
}

/* 立刻交出全部，持队列的锁 */
static void release_all(struct fault_queue *q)
{
    struct virtio_dev *vd = q->f->vd;

    if (!virtio_queue_live(vd, q->qi))
        return;
    release(q, NEVER);
    if (vq_should_interrupt(&vd->queues[q->qi].vq) || q->irq_due != NEVER)
        vd->transport->notify_queue(vd, q->qi);
    q->irq_due = NEVER;
}

/* 主循环上，到了某个推迟的时刻 */
static void on_timer(void *opaque, int fd, uint32_t events)
{
    struct fault_queue *q = opaque;
    struct virtio_dev *vd = q->f->vd;
    const uint64_t now = now_us();
    uint64_t expirations;
    bool config;

    (void)events;
    if (read(fd, &expirations, sizeof(expirations)) != sizeof(expirations))
        return;                     /* 醒来之前定时器又被改过 */
    virtio_queue_lock(vd, q->qi);
    config = q->config_due;
    q->config_due = false;
    if (virtio_queue_live(vd, q->qi)) {
        if (release(q, now))
            virtio_queue_notify(vd, q->qi);
        if (q->irq_due <= now) {
            q->irq_due = NEVER;
            vd->transport->notify_queue(vd, q->qi);
        }
    } else {
        /* 设备不能再访问队列，这些完成永远不会到，和真实设备在 DMA 被关掉之后一样 */
        q->count.dropped += q->nr_held;
        q->nr_held = 0;
        q->irq_due = NEVER;
    }
    arm(q);
    virtio_queue_unlock(vd, q->qi);
    if (config) {
        lock_take(&vd->vm->io_lock);
        virtio_config_changed(vd);
        lock_release(&vd->vm->io_lock);
    }
}

/* ------------------------------------------------------------------ */
/* 装在设备上的钩子                                                    */
/* ------------------------------------------------------------------ */

static void on_push(void *opaque, const struct vq_ref *ref, uint32_t written)
{
    struct fault_queue *q = opaque;

    q->held[q->nr_held++] = (struct held){
        .ref = *ref, .written = written, .n = (uint32_t)++q->count.completions, .due = NEVER,
    };
    q->nr_new++;
}

static void on_flush(void *opaque)
{
    struct fault_queue *q = opaque;
    const struct virtio_fault_config *c = &q->f->cfg;
    struct virtio_dev *vd = q->f->vd;
    const uint64_t now = now_us();

    if (!q->nr_new)
        return;
    decide(q, now);
    q->nr_new = 0;
    q->flushes++;
    if (roll_pct(q, ROLL_IRQ_EXTRA, q->flushes, c->irq_extra)) {
        q->count.irqs_extra++;
        fault_log(q->f, "q%u flush %u extra notification", q->qi, q->flushes);
        vd->transport->notify_queue(vd, q->qi);
    }
    /* 配置属于控制面，持队列的锁时不能碰，交给定时器 */
    if (roll_pct(q, ROLL_CONFIG, q->flushes, c->config)) {
        q->count.configs++;
        fault_log(q->f, "q%u flush %u configuration change", q->qi, q->flushes);
        q->config_due = true;
    }
    release(q, now);
    arm(q);
}

static const struct vq_sink fault_sink = { .push = on_push, .flush = on_flush };

static void on_queue_enabled(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_faults *f = vd->hooks_data;

    vq_set_sink(&vd->queues[qi].vq, &fault_sink, &f->q[qi]);
}

/* 设备忘掉这个队列：推迟着的完成和通知都不能再给驱动 */
static void on_queue_disabled(struct virtio_dev *vd, unsigned qi)
{
    struct fault_queue *q = &((struct virtio_faults *)vd->hooks_data)->q[qi];

    if (q->nr_held)
        fault_log(q->f, "q%u stopped with %u completions held", qi, q->nr_held);
    q->count.dropped += q->nr_held;
    q->nr_held = q->nr_new = 0;
    q->irq_due = NEVER;
    q->config_due = false;
    arm(q);
}

static bool on_notify(struct virtio_dev *vd, unsigned qi)
{
    struct fault_queue *q = &((struct virtio_faults *)vd->hooks_data)->q[qi];
    unsigned us;

    if (q->irq_due != NEVER) {
        q->count.irqs_merged++;
        return true;
    }
    q->notifications++;
    us = roll_us(q, ROLL_IRQ_DELAY, q->notifications, q->f->cfg.irq_delay_us);
    if (!us)
        return false;
    q->count.irqs_delayed++;
    fault_log(q->f, "q%u notification %u held %u us", qi, q->notifications, us);
    q->irq_due = now_us() + us;
    arm(q);
    return true;
}

static void on_settle(struct virtio_dev *vd)
{
    struct virtio_faults *f = vd->hooks_data;
    unsigned i;

    for (i = 0; i < vd->nr_queues; i++)
        release_all(&f->q[i]);
}

static void fire(struct virtio_faults *f)
{
    static const char *const what[] = {
        [VIRTIO_FAULT_NOTHING] = "nothing", [VIRTIO_FAULT_IRQ] = "notifications",
        [VIRTIO_FAULT_CONFIG] = "configuration change", [VIRTIO_FAULT_RELEASE] = "release",
    };
    struct virtio_dev *vd = f->vd;
    unsigned i;

    f->fired = true;
    fault_log(f, "step %u: %s at status 0x%x, stall %u us", f->cfg.at, what[f->cfg.action],
              vd->status, f->cfg.stall_us);
    vd->vm->access_stall_us = f->cfg.stall_us;
    /* DRIVER_OK 之前设备不许发任何通知，下面几个函数在那时什么也不做，这一步只剩停顿 */
    virtio_pause(vd);
    if (f->cfg.action == VIRTIO_FAULT_CONFIG)
        virtio_config_changed(vd);
    if (f->cfg.action == VIRTIO_FAULT_RELEASE)
        on_settle(vd);
    if (f->cfg.action == VIRTIO_FAULT_IRQ)
        for (i = 0; i < vd->nr_queues; i++)
            virtio_queue_raise(vd, i);
    virtio_resume(vd);
}

static void on_accessed(struct virtio_dev *vd, bool write, uint32_t off, uint32_t size,
                        const void *data)
{
    struct virtio_faults *f = vd->hooks_data;
    uint64_t v = 0;

    memcpy(&v, data, size < sizeof(v) ? size : sizeof(v));
    f->steps++;
    fault_log(f, "access %" PRIu64 " %c%u offset 0x%x value 0x%" PRIx64, f->steps,
              write ? 'W' : 'R', size, off, v);
    if (f->steps == f->cfg.at)
        fire(f);
}

static const struct virtio_hooks fault_hooks = {
    .queue_enabled = on_queue_enabled, .queue_disabled = on_queue_disabled,
    .notify = on_notify, .settle = on_settle, .accessed = on_accessed,
};

/* ------------------------------------------------------------------ */
/* 开始与停止                                                          */
/* ------------------------------------------------------------------ */

static void faults_free(struct virtio_faults *f)
{
    unsigned i;

    for (i = 0; i < f->vd->nr_queues; i++) {
        if (f->q[i].timer_fd >= 0) {
            evl_del(f->vd->loop, f->q[i].timer_fd);
            close(f->q[i].timer_fd);
        }
        free(f->q[i].held);
    }
    if (f->log)
        fclose(f->log);
    free(f);
}

static int queue_init(struct virtio_faults *f, unsigned qi)
{
    struct fault_queue *q = &f->q[qi];

    q->f = f;
    q->qi = qi;
    q->irq_due = NEVER;
    q->held = calloc(f->vd->queues[qi].max_size, sizeof(*q->held));
    if (!q->held)
        return VMM_ERR_NOMEM;
    q->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (q->timer_fd < 0) {
        vmm_err("%s: timerfd_create: %s", f->vd->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    return evl_add(f->vd->loop, q->timer_fd, EPOLLIN, on_timer, q);
}

static int check(const struct virtio_dev *vd, const struct virtio_fault_config *c)
{
    if (vd->offloaded && (c->delay_us || c->batch || c->reorder || c->irq_delay_us ||
                          c->irq_extra || c->config || c->wrong ||
                          c->action == VIRTIO_FAULT_RELEASE)) {
        vmm_err("%s: its queues are processed outside this process, only at=, do=irq, do=config, "
                "stall= and log= apply", vd->name);
        return VMM_ERR_INVAL;
    }
    if (c->reorder && !vd->unordered_queues) {
        vmm_err("%s: reorder=on does not apply, the order of its completions has a meaning",
                vd->name);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

int virtio_faults_start(struct virtio_dev *vd, const struct virtio_fault_config *c)
{
    struct virtio_faults *f;
    unsigned i;
    int r = check(vd, c);

    if (r != VMM_OK)
        return r;
    virtio_faults_stop(vd);
    f = calloc(1, sizeof(*f) + vd->nr_queues * sizeof(f->q[0]));
    if (!f)
        return VMM_ERR_NOMEM;
    f->vd = vd;
    f->cfg = *c;
    f->cfg.log = NULL;
    for (i = 0; i < vd->nr_queues; i++)
        f->q[i].timer_fd = -1;
    if (c->log && !(f->log = fopen(c->log, "we"))) {
        vmm_err("cannot open %s: %s", c->log, strerror(errno));
        r = VMM_ERR_SYS;
    }
    if (f->log)
        setvbuf(f->log, NULL, _IOLBF, 0);
    for (i = 0; r == VMM_OK && i < vd->nr_queues; i++)
        r = queue_init(f, i);
    if (r != VMM_OK) {
        faults_free(f);
        return r;
    }
    f->next = g_active;
    g_active = f;
    virtio_pause(vd);
    vd->hooks_data = f;
    vd->hooks = &fault_hooks;
    for (i = 0; i < vd->nr_queues; i++)
        if (vd->queues[i].enabled)
            on_queue_enabled(vd, i);
    virtio_resume(vd);
    return VMM_OK;
}

void virtio_faults_stop(struct virtio_dev *vd)
{
    struct virtio_faults *f = vd->hooks_data, **p;
    unsigned i;

    if (!f)
        return;
    for (p = &g_active; *p != f; p = &(*p)->next)
        ;
    *p = f->next;
    virtio_pause(vd);
    on_settle(vd);
    for (i = 0; i < vd->nr_queues; i++)
        vq_set_sink(&vd->queues[i].vq, NULL, NULL);
    vd->hooks = NULL;
    vd->hooks_data = NULL;
    virtio_resume(vd);
    faults_free(f);
}

static void report_queue(const struct fault_queue *q, FILE *f)
{
    if (!q->count.completions && !q->count.irqs_delayed)
        return;
    fprintf(f, "  q%u: completions %" PRIu64 " delayed %" PRIu64 " reordered %" PRIu64
            " waiting %u dropped %" PRIu64 "; notifications delayed %" PRIu64 " merged %" PRIu64
            " extra %" PRIu64 "; config changes %" PRIu64 "\n", q->qi, q->count.completions,
            q->count.delayed, q->count.reordered, q->nr_held, q->count.dropped,
            q->count.irqs_delayed, q->count.irqs_merged, q->count.irqs_extra, q->count.configs);
}

void virtio_faults_report(FILE *f)
{
    struct virtio_faults *vf;
    unsigned i;

    for (vf = g_active; vf; vf = vf->next) {
        struct virtio_dev *vd = vf->vd;

        fprintf(f, "%s: seed %" PRIu64 " accesses %" PRIu64, vd->id ? vd->id : vd->name,
                vf->cfg.seed, vf->steps);
        if (vf->cfg.at)
            fprintf(f, " at %u %s", vf->cfg.at, vf->fired ? "reached" : "not reached");
        fprintf(f, "\n");
        virtio_pause(vd);
        for (i = 0; i < vd->nr_queues; i++)
            report_queue(&vf->q[i], f);
        virtio_resume(vd);
    }
}
