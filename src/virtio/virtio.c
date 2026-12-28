/* src/virtio/virtio.c — virtio 设备状态机、feature 协商、队列启停与 kick
 *
 * 分层和线程模型见 include/virtio/virtio.h。 */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "lock.h"
#include "virtio/virtio.h"

#define FEATURE(bit)   (1ULL << (bit))

/* 本层和 virtqueue 实现的 feature，对所有设备类型提供 */
#define CORE_FEATURES  (FEATURE(VIRTIO_F_VERSION_1) |                         \
                        FEATURE(VIRTIO_RING_F_INDIRECT_DESC) |                \
                        FEATURE(VIRTIO_RING_F_EVENT_IDX))

/* 驱动可以置的位。NEEDS_RESET 只由设备置 */
#define DRIVER_STATUS_BITS                                                    \
    (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |                   \
     VIRTIO_CONFIG_S_DRIVER_OK | VIRTIO_CONFIG_S_FEATURES_OK |                \
     VIRTIO_CONFIG_S_FAILED)

static uint64_t offered(const struct virtio_dev *vd)
{
    if (vd->offloaded)
        return vd->dev_features;
    return vd->dev_features | (CORE_FEATURES & ~vd->core_features_off) |
           (vd->ring_packed ? FEATURE(VIRTIO_F_RING_PACKED) : 0);
}

/* 设备可以碰队列：驱动说了 DRIVER_OK，两边都没有放弃 */
static bool device_live(const struct virtio_dev *vd)
{
    return (vd->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
           !(vd->status & (VIRTIO_CONFIG_S_NEEDS_RESET | VIRTIO_CONFIG_S_FAILED)) &&
           !atomic_load(&vd->failure);
}

/* ------------------------------------------------------------------ */
/* 数据面的锁                                                          */
/* ------------------------------------------------------------------ */

_Static_assert(VIRTIO_MAX_QUEUES <= LOCK_QUEUE_GROUPS, "one lock rank per queue group");

static struct ranked_lock *queue_lock(const struct virtio_queue *q)
{
    return q->group ? &q->group->lock : &q->vd->vm->io_lock;
}

static struct event_loop *queue_loop(const struct virtio_queue *q)
{
    return q->group && q->group->loop ? q->group->loop : q->vd->loop;
}

void virtio_pause(struct virtio_dev *vd)
{
    unsigned i;

    if (vd->pause_depth++)
        return;
    for (i = 0; i < vd->nr_groups; i++)
        lock_take(&vd->groups[i].lock);
}

void virtio_resume(struct virtio_dev *vd)
{
    unsigned i;

    if (--vd->pause_depth)
        return;
    for (i = 0; i < vd->nr_groups; i++)
        lock_release(&vd->groups[i].lock);
}

void virtio_queue_lock(struct virtio_dev *vd, unsigned qi)
{
    lock_take(queue_lock(&vd->queues[qi]));
}

/* 放开组锁和拿到 io_lock 之间驱动可能已经复位了设备，复位时 failure 一起清掉，这里就没有
 * 要报的了 */
static void report_failure(struct virtio_dev *vd)
{
    const char *why;

    lock_take(&vd->vm->io_lock);
    virtio_pause(vd);
    why = atomic_exchange(&vd->failure, NULL);
    if (why)
        virtio_device_error(vd, why);
    virtio_resume(vd);
    lock_release(&vd->vm->io_lock);
}

void virtio_queue_unlock(struct virtio_dev *vd, unsigned qi)
{
    lock_release(queue_lock(&vd->queues[qi]));
    if (atomic_load(&vd->failure))
        report_failure(vd);
}

void virtio_data_error(struct virtio_dev *vd, const char *why)
{
    const char *none = NULL;

    /* 只留第一个原因，后面的往往是它引起的 */
    atomic_compare_exchange_strong(&vd->failure, &none, why);
}

void virtio_set_dma(struct virtio_dev *vd, bool allowed)
{
    unsigned i;

    virtio_pause(vd);
    vd->dma_blocked = !allowed;
    virtio_resume(vd);
    /* 关着的时候 kick 和后端的通知都被吃掉了，它们不会再来一次，所以每个队列都重新看一遍 */
    for (i = 0; allowed && i < vd->nr_queues; i++)
        if (vd->queues[i].enabled)
            virtio_queue_rerun(vd, i);
}

/* ------------------------------------------------------------------ */
/* feature                                                             */
/* ------------------------------------------------------------------ */

uint32_t virtio_get_device_features(const struct virtio_dev *vd, uint32_t sel)
{
    return sel < 2 ? (uint32_t)(offered(vd) >> (32 * sel)) : 0;
}

uint32_t virtio_get_driver_features(const struct virtio_dev *vd, uint32_t sel)
{
    return sel < 2 ? (uint32_t)(vd->driver_features >> (32 * sel)) : 0;
}

void virtio_set_driver_features(struct virtio_dev *vd, uint32_t sel, uint32_t val)
{
    if (vd->status & VIRTIO_CONFIG_S_FEATURES_OK) {
        virtio_guest_warn(vd, "driver feature word %u write 0x%x after FEATURES_OK ignored",
                          sel, val);
        return;
    }
    if (sel < 2) {
        vd->driver_features &= ~(0xFFFFFFFFULL << (32 * sel));
        vd->driver_features |= (uint64_t)val << (32 * sel);
    } else if (val) {
        /* 这些字一位都没提供。记成粘滞的一个标志就够：协商必然失败，驱动要
         * 复位重来 */
        vd->driver_features_high = true;
    }
}

static bool features_acceptable(struct virtio_dev *vd)
{
    uint64_t extra = vd->driver_features & ~offered(vd);

    if (extra || vd->driver_features_high) {
        virtio_guest_warn(vd, "FEATURES_OK refused: driver accepted features 0x%llx%s "
                          "that are not offered (offered 0x%llx)",
                          (unsigned long long)extra,
                          vd->driver_features_high ? " and bits above 63" : "",
                          (unsigned long long)offered(vd));
        return false;
    }
    if (!(vd->driver_features & FEATURE(VIRTIO_F_VERSION_1))) {
        virtio_guest_warn(vd, "FEATURES_OK refused: driver features 0x%llx lack VERSION_1",
                          (unsigned long long)vd->driver_features);
        return false;
    }
    return !vd->ops->accept_features || vd->ops->accept_features(vd, vd->driver_features);
}

/* ------------------------------------------------------------------ */
/* status                                                              */
/* ------------------------------------------------------------------ */

/* status 为 0 时不置位：驱动写 0 之后要读到 0 才算复位完成（Device Reset 一节），
 * Linux 会一直读下去。复位途中停环时处理方可能正好断开，这时置位会让 guest 永远卡在
 * 复位里。处理方不可用这件事由设备类型在下一次协商时拒绝 FEATURES_OK 告诉驱动 */
static void set_needs_reset(struct virtio_dev *vd)
{
    if (vd->status == 0 || vd->status & VIRTIO_CONFIG_S_NEEDS_RESET)
        return;
    vd->status |= VIRTIO_CONFIG_S_NEEDS_RESET;
    /* 只有 DRIVER_OK 之后才能、也必须发配置变更通知（Device Status Field
     * 一节的设备要求） */
    if (vd->status & VIRTIO_CONFIG_S_DRIVER_OK)
        vd->transport->notify_config(vd);
}

void virtio_device_error(struct virtio_dev *vd, const char *why)
{
    virtio_guest_warn(vd, "device needs reset: %s", why);
    virtio_pause(vd);
    set_needs_reset(vd);
    virtio_resume(vd);
}

/* eventfd 是非阻塞的，计数加到上限时写会返回 EAGAIN。那时计数不为 0，I/O
 * 线程本来就会被唤醒，这次通知没有丢 */
static void queue_signal(struct virtio_queue *q)
{
    static const uint64_t one = 1;

    if (write(q->kick_fd, &one, sizeof(one)) != sizeof(one) && errno != EAGAIN)
        vmm_err("%s: write(eventfd) failed: %s", q->vd->name, strerror(errno));
}

/* 设备开始工作。驱动可以在 DRIVER_OK 之前就把 buffer 放进队列，spec 要求它之后才通知，但
 * Linux 的 virtio_balloon 放好统计 buffer 后立刻通知，之后再也不通知。那次通知没有被处理，
 * 所以每个队列都看一遍。交给进程外的队列同样需要：处理方在 driver_ok 里才开始看环，
 * vhost-user 协议也要求启动一个环之后 kick 它一次 */
static void start(struct virtio_dev *vd)
{
    unsigned i;

    if (vd->ops->driver_ok)
        vd->ops->driver_ok(vd);
    for (i = 0; i < vd->nr_queues; i++)
        if (vd->queues[i].enabled)
            queue_signal(&vd->queues[i]);
}

/* 驱动写了一个非 0 的 status。设备已暂停 */
static void status_advance(struct virtio_dev *vd, uint8_t val)
{
    uint8_t old = vd->status, add;

    if (old & ~val & DRIVER_STATUS_BITS)
        virtio_guest_warn(vd, "status write 0x%02x would clear bits of 0x%02x, kept", val, old);
    add = val & ~old & DRIVER_STATUS_BITS;

    if ((add & VIRTIO_CONFIG_S_FEATURES_OK) && !features_acceptable(vd))
        add &= (uint8_t)~VIRTIO_CONFIG_S_FEATURES_OK;
    if ((add & VIRTIO_CONFIG_S_DRIVER_OK) &&
        !((old | add) & VIRTIO_CONFIG_S_FEATURES_OK)) {
        virtio_guest_warn(vd, "DRIVER_OK without FEATURES_OK refused (status 0x%02x)", old);
        add &= (uint8_t)~VIRTIO_CONFIG_S_DRIVER_OK;
    }

    vd->status |= add;
    vmm_dbg("%s: status 0x%02x -> 0x%02x (wrote 0x%02x)", vd->name, old, vd->status, val);
    if (add & VIRTIO_CONFIG_S_DRIVER_OK) {
        vmm_dbg("%s: driver ready, features 0x%llx", vd->name,
                 (unsigned long long)vd->driver_features);
        /* DRIVER_OK 之前出的错那时不能通知，现在补上；已经要求复位的设备
         * 不再启动，驱动复位之后重来 */
        if (vd->status & VIRTIO_CONFIG_S_NEEDS_RESET)
            vd->transport->notify_config(vd);
        else
            start(vd);
    }
}

void virtio_set_status(struct virtio_dev *vd, uint8_t val)
{
    if (val == 0) {
        vmm_dbg("%s: status 0x%02x -> 0 (driver reset)", vd->name, vd->status);
        virtio_reset(vd);
        return;
    }
    virtio_pause(vd);
    status_advance(vd, val);
    virtio_resume(vd);
}

/* 本层和设备类型的状态，不含 transport。设备已暂停 */
static void device_reset(struct virtio_dev *vd)
{
    unsigned i;

    vd->status = 0;
    atomic_store(&vd->failure, NULL);
    vd->driver_features = 0;
    vd->driver_features_high = false;
    for (i = 0; i < vd->nr_queues; i++)
        virtio_queue_disable(vd, i);
    if (vd->ops->reset)
        vd->ops->reset(vd);
}

void virtio_reset(struct virtio_dev *vd)
{
    virtio_pause(vd);
    device_reset(vd);
    vd->transport->reset(vd);
    virtio_resume(vd);
}

/* ------------------------------------------------------------------ */
/* 队列                                                                */
/* ------------------------------------------------------------------ */

/* 队列的参数在启用之后不能再改：vq_enable 已经按它们映射了环 */
static bool queue_configurable(struct virtio_dev *vd, unsigned qi, const char *what)
{
    if (!vd->queues[qi].enabled)
        return true;
    virtio_guest_warn(vd, "queue %u: %s write while the queue is enabled ignored", qi, what);
    return false;
}

void virtio_queue_set_size(struct virtio_dev *vd, unsigned qi, uint16_t size)
{
    struct virtio_queue *q = &vd->queues[qi];

    if (!queue_configurable(vd, qi, "queue_size"))
        return;
    /* packed 的 Queue Size 不必是 2 的幂（spec 2.8.10.1）。驱动在 FEATURES_OK
     * 之后才设置队列，这时协商结果已经定了 */
    bool packed = vd->driver_features & FEATURE(VIRTIO_F_RING_PACKED);

    if (size == 0 || size > q->max_size || (!packed && (size & (size - 1)))) {
        virtio_guest_warn(vd, "queue %u: queue_size %u is not %s in 1..%u, ignored",
                          qi, size, packed ? "a value" : "a power of 2", q->max_size);
        return;
    }
    q->size = size;
}

void virtio_queue_set_addr(struct virtio_dev *vd, unsigned qi,
                           enum virtio_ring_part part, bool hi, uint32_t val)
{
    uint64_t *a = &vd->queues[qi].addr[part];

    if (!queue_configurable(vd, qi, "ring address"))
        return;
    if (hi)
        *a = (*a & 0xFFFFFFFFULL) | (uint64_t)val << 32;
    else
        *a = (*a & ~0xFFFFFFFFULL) | val;
}

void virtio_queue_enable(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_queue *q = &vd->queues[qi];
    struct vq_config cfg = {
        .index     = (uint16_t)qi,
        .num       = q->size,
        .desc_gpa  = q->addr[VIRTIO_RING_DESC],
        .avail_gpa = q->addr[VIRTIO_RING_DRIVER],
        .used_gpa  = q->addr[VIRTIO_RING_DEVICE],
        .event_idx = vd->driver_features & FEATURE(VIRTIO_RING_F_EVENT_IDX),
        .indirect  = vd->driver_features & FEATURE(VIRTIO_RING_F_INDIRECT_DESC),
        .packed    = vd->driver_features & FEATURE(VIRTIO_F_RING_PACKED),
    };

    if (q->enabled)
        return;
    /* 环的用法取决于协商结果，协商没完成时启用，之后 feature 还会变 */
    if (!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK)) {
        virtio_guest_warn(vd, "queue %u: enabled before FEATURES_OK, ignored", qi);
        return;
    }
    virtio_pause(vd);
    q->enabled = vq_enable(&q->vq, &cfg, &vd->mem) == VMM_OK;
    if (q->enabled && vd->hooks)
        vd->hooks->queue_enabled(vd, qi);
    virtio_resume(vd);
    if (!q->enabled) {
        virtio_device_error(vd, "the driver enabled a queue with bad parameters");
        return;
    }
    vmm_dbg("%s: queue %u enabled, size %u, desc 0x%llx avail 0x%llx used 0x%llx",
            vd->name, qi, cfg.num, (unsigned long long)cfg.desc_gpa,
            (unsigned long long)cfg.avail_gpa, (unsigned long long)cfg.used_gpa);
}

void virtio_queue_disable(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_queue *q = &vd->queues[qi];

    virtio_pause(vd);
    if (vd->hooks)
        vd->hooks->queue_disabled(vd, qi);
    vq_reset(&q->vq);
    q->enabled = false;
    virtio_resume(vd);
    q->size = q->max_size;
    memset(q->addr, 0, sizeof(q->addr));
    /* kick_fd 里可能还有没处理的计数，不必清：回调看到队列没启用就什么都不做，
     * 多一次空转不影响重新启用后的队列 */
}

void virtio_kick(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_queue *q = &vd->queues[qi];

    if (!(vd->status & VIRTIO_CONFIG_S_DRIVER_OK)) {
        virtio_guest_warn(vd, "queue %u: notification before DRIVER_OK (status 0x%02x) ignored",
                          qi, vd->status);
        return;
    }
    if (!q->enabled) {
        virtio_guest_warn(vd, "queue %u: notification for a queue that is not enabled ignored", qi);
        return;
    }
    if (!device_live(vd))
        return;
    queue_signal(q);
}

void virtio_queue_notify(struct virtio_dev *vd, unsigned qi)
{
    if (vq_should_interrupt(&vd->queues[qi].vq) &&
        !(vd->hooks && vd->hooks->notify(vd, qi)))
        vd->transport->notify_queue(vd, qi);
}

void virtio_settle(struct virtio_dev *vd)
{
    if (vd->hooks)
        vd->hooks->settle(vd);
}

void virtio_accessed(struct virtio_dev *vd, bool write, uint32_t off, uint32_t size,
                     const void *data)
{
    if (vd->hooks)
        vd->hooks->accessed(vd, write, off, size, data);
}

void virtio_queue_raise(struct virtio_dev *vd, unsigned qi)
{
    if (device_live(vd) && vd->queues[qi].enabled)
        vd->transport->notify_queue(vd, qi);
}

unsigned virtio_config_window(const struct virtio_dev *vd)
{
    return vd->config_len ? (vd->config_len + 3) & ~3u : 4;
}

void virtio_config_read(struct virtio_dev *vd, unsigned off, unsigned len, void *buf)
{
    unsigned n = off < vd->config_len ? vd->config_len - off : 0;

    if (vd->ops->config_read) {
        vd->ops->config_read(vd, off, len, buf);
        return;
    }
    memset(buf, 0, len);
    if (n)
        memcpy(buf, (const uint8_t *)vd->config + off, n < len ? n : len);
}

bool virtio_config_write(struct virtio_dev *vd, unsigned off, unsigned len, const void *buf)
{
    if (!vd->ops->config_write)
        return false;
    vd->ops->config_write(vd, off, len, buf);
    return true;
}

void virtio_config_changed(struct virtio_dev *vd)
{
    vd->config_generation++;
    if (vd->status & VIRTIO_CONFIG_S_DRIVER_OK)
        vd->transport->notify_config(vd);
}

void virtio_irq_routing_changed(struct virtio_dev *vd)
{
    if (vd->ops->irq_routing_changed)
        vd->ops->irq_routing_changed(vd);
}

bool virtio_queue_live(struct virtio_dev *vd, unsigned qi)
{
    const struct virtio_queue *q = &vd->queues[qi];

    return device_live(vd) && q->enabled && !vq_broken(&q->vq) &&
           !vd->dma_blocked;
}

/* 处理一批，持 q 的锁。返回 true 表示还有请求，已经安排好下一轮 */
static bool queue_run(struct virtio_queue *q)
{
    struct virtio_dev *vd = q->vd;
    unsigned qi = (unsigned)(q - vd->queues);
    bool more;

    /* 写 eventfd 之后、拿到锁之前，驱动可能已经复位或重新配置了设备，队列也可能刚交给进程外。
     * 交出去之后的 kick 是给处理方的，把读走的计数还回去：另一个进程用 epoll 等同一个 eventfd，
     * 醒来时重新看计数，是 0 就当作没有事。多一次 kick 没有害处 */
    if (q->offloaded)
        queue_signal(q);
    if (!device_live(vd) || !q->enabled || q->offloaded)
        return false;
    /* 环是启用时映射的，Bus Master 之后被关掉时不能再用 */
    if (vd->dma_blocked) {
        virtio_guest_warn(vd, "queue %u: notification with bus master disabled ignored", qi);
        return false;
    }
    more = vd->ops->handle_queue(vd, qi);
    if (vq_broken(&q->vq)) {
        virtio_data_error(vd, "a virtqueue is broken");
        return false;
    }
    if (more)
        queue_signal(q);
    return more;
}

/* 和 queue_run 相同，但处理期间整个设备停下。在拿锁的空当里驱动可能重新协商过，这个队列
 * 不再需要独占，多持几把锁没有坏处，所以不必重新判断 */
static void queue_run_exclusive(struct virtio_queue *q)
{
    struct virtio_dev *vd = q->vd;
    bool more;

    lock_take(&vd->vm->io_lock);
    virtio_pause(vd);
    virtio_settle(vd);
    more = queue_run(q);
    virtio_resume(vd);
    if (more)
        lock_yield(&vd->vm->io_lock);
    lock_release(&vd->vm->io_lock);
    if (atomic_load(&vd->failure))
        report_failure(vd);
}

static void queue_on_kick(void *opaque, int fd, uint32_t events)
{
    struct virtio_queue *q = opaque;
    struct virtio_dev *vd = q->vd;
    unsigned qi = (unsigned)(q - vd->queues);
    bool exclusive;
    uint64_t n;

    (void)events;
    if (read(fd, &n, sizeof(n)) != sizeof(n)) {
        if (errno != EAGAIN)
            vmm_err("%s: read(eventfd) failed: %s", vd->name, strerror(errno));
        return;
    }
    virtio_queue_lock(vd, qi);
    exclusive = vd->ops->exclusive && vd->ops->exclusive(vd, qi);
    if (!exclusive && queue_run(q))
        lock_yield(queue_lock(q));
    virtio_queue_unlock(vd, qi);
    if (exclusive)
        queue_run_exclusive(q);
}

void virtio_queue_rerun(struct virtio_dev *vd, unsigned qi)
{
    queue_signal(&vd->queues[qi]);
}

void virtio_queue_set_offloaded(struct virtio_dev *vd, unsigned qi, bool on)
{
    struct virtio_queue *q = &vd->queues[qi];

    if (q->offloaded == on)
        return;
    virtio_pause(vd);
    q->offloaded = on;
    virtio_resume(vd);
    evl_mod(queue_loop(q), q->kick_fd, on ? 0 : EPOLLIN);
}

void virtio_group_all(struct virtio_dev *vd)
{
    unsigned i;

    vd->nr_groups = 1;
    for (i = 0; i < vd->nr_queues; i++)
        vd->queues[i].group = &vd->groups[0];
}

int virtio_spread_groups(struct virtio_dev *vd, struct event_loop *const *loops, unsigned nr)
{
    unsigned i;

    if (nr > vd->nr_groups) {
        vmm_err("%s: iothreads= lists %u threads, this device has work for at most %u",
                vd->name, nr, vd->nr_groups);
        return VMM_ERR_INVAL;
    }
    for (i = 0; nr && i < vd->nr_groups; i++)
        vd->groups[i].loop = loops[i % nr];
    return VMM_OK;
}

int virtio_init(struct virtio_dev *vd, struct vmm_vm *vm, struct event_loop *loop)
{
    unsigned i;
    int r;

    if (vd->nr_queues == 0 || vd->nr_queues > VIRTIO_MAX_QUEUES) {
        vmm_err("%s: %u queues, expected 1..%u", vd->name, vd->nr_queues, VIRTIO_MAX_QUEUES);
        return VMM_ERR_INVAL;
    }
    vd->vm = vm;
    vd->loop = loop;
    for (i = 0; i < vd->nr_groups; i++)
        lock_init(&vd->groups[i].lock, LOCK_QUEUE + (int)i, vd->name);
    for (i = 0; i < vd->nr_queues; i++) {
        struct virtio_queue *q = &vd->queues[i];

        q->vd       = vd;
        q->max_size = vd->queue_size;
        q->kick_fd  = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (q->kick_fd < 0) {
            vmm_err("%s: eventfd failed: %s", vd->name, strerror(errno));
            return VMM_ERR_SYS;
        }
        if (vd->offloaded)
            continue;
        r = evl_add(queue_loop(q), q->kick_fd, EPOLLIN, queue_on_kick, q);
        if (r != VMM_OK) {
            vmm_err("%s: cannot register the queue %u eventfd with the event loop: %d",
                    vd->name, i, r);
            return r;
        }
    }
    device_reset(vd);
    return VMM_OK;
}
