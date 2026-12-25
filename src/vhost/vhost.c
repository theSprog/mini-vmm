/* src/vhost/vhost.c — 各种 vhost 后端共用的队列设置，见 include/vhost/vhost.h */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "virtio/virtio.h"
#include "vhost/vhost.h"

int vhost_ioctl(int fd, unsigned long req, void *arg, const char *dev, const char *what)
{
    if (ioctl(fd, req, arg) < 0) {
        vmm_err("%s: %s failed: %s", dev, what, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

int vhost_vring_setup(int fd, const char *dev, const struct vhost_vring_cfg *c)
{
    struct vhost_vring_state num  = { .index = c->index, .num = c->num };
    struct vhost_vring_state base = { .index = c->index, .num = 0 };
    struct vhost_vring_addr  addr = {
        .index           = c->index,
        .desc_user_addr  = c->desc,
        .avail_user_addr = c->avail,
        .used_user_addr  = c->used,
    };
    struct vhost_vring_file  kick = { .index = c->index, .fd = c->kick_fd };

    if (vhost_ioctl(fd, VHOST_SET_VRING_NUM, &num, dev, "VHOST_SET_VRING_NUM") ||
        vhost_ioctl(fd, VHOST_SET_VRING_BASE, &base, dev, "VHOST_SET_VRING_BASE") ||
        vhost_ioctl(fd, VHOST_SET_VRING_ADDR, &addr, dev, "VHOST_SET_VRING_ADDR") ||
        vhost_ioctl(fd, VHOST_SET_VRING_KICK, &kick, dev, "VHOST_SET_VRING_KICK"))
        return VMM_ERR_SYS;
    vmm_dbg("%s: vring %u: size %u, desc 0x%llx avail 0x%llx used 0x%llx, kick fd %d",
            dev, c->index, c->num, (unsigned long long)c->desc,
            (unsigned long long)c->avail, (unsigned long long)c->used, c->kick_fd);
    return VMM_OK;
}

bool vhost_eventfd_read(int fd, const char *dev)
{
    uint64_t n;

    if (read(fd, &n, sizeof(n)) == sizeof(n))
        return true;
    if (errno != EAGAIN)
        vmm_err("%s: read(eventfd) failed: %s", dev, strerror(errno));
    return false;
}

static void call_relay_fire(void *opaque, int fd, uint32_t events)
{
    struct vhost_call *c = opaque;
    struct vmm_vm *vm = c->vd->vm;

    (void)events;
    if (!vhost_eventfd_read(fd, c->vd->name))
        return;
    pthread_mutex_lock(&vm->io_lock);
    virtio_queue_raise(c->vd, c->qi);
    pthread_mutex_unlock(&vm->io_lock);
}

int vhost_call_init(struct vhost_call *c, struct event_loop *loop)
{
    c->given = -1;
    c->relay_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (c->relay_fd < 0) {
        vmm_err("%s: eventfd failed: %s", c->vd->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    return evl_add(loop, c->relay_fd, EPOLLIN, call_relay_fire, c);
}

int vhost_call_sync(struct vhost_call *c)
{
    struct virtio_dev *vd = c->vd;
    int fd;

    if (!(vd->status & VIRTIO_CONFIG_S_DRIVER_OK) || !vd->queues[c->qi].enabled)
        return VMM_OK;
    fd = vd->transport->queue_irqfd(vd, c->qi);
    if (fd < 0)
        fd = c->relay_fd;
    if (fd == c->given)
        return VMM_OK;
    if (c->set_call(c, fd) != VMM_OK)
        return VMM_ERR_SYS;
    c->given = fd;
    vmm_dbg("%s: queue %u interrupts %s", vd->name, c->qi,
            fd == c->relay_fd ? "relayed by the I/O thread" : "go to KVM via irqfd");
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 实例                                                                */
/* ------------------------------------------------------------------ */

/* 此刻可以访问的内存。merge 时每个 slot 至多一项。调用方 free */
static struct vhost_memory *build_mem_table(struct vmm_vm *vm, bool merge)
{
    struct vhost_memory_region *last;
    struct vhost_memory *m;
    struct mem_range r;
    uint64_t gpa;
    unsigned n = 0;

    for (gpa = 0; mem_next_range(vm, gpa, &r); gpa = r.gpa + r.len)
        n++;
    m = calloc(1, sizeof(*m) + n * sizeof(m->regions[0]));
    if (!m)
        return NULL;
    for (gpa = 0; mem_next_range(vm, gpa, &r); gpa = r.gpa + r.len) {
        last = m->nregions ? &m->regions[m->nregions - 1] : NULL;
        if (merge && last && mem_find_slot(vm, last->guest_phys_addr) == mem_find_slot(vm, r.gpa))
            last->memory_size = r.gpa + r.len - last->guest_phys_addr;
        else
            m->regions[m->nregions++] = (struct vhost_memory_region){
                .guest_phys_addr = r.gpa,
                .memory_size     = r.len,
                .userspace_addr  = (uintptr_t)r.hva,
            };
    }
    return m;
}

static int set_mem_table(struct vhost_instance *in)
{
    struct vhost_memory *m;
    int merge, r = -1;

    for (merge = 0; merge < 2; merge++) {
        m = build_mem_table(in->vm, merge);
        if (!m) {
            vmm_err("%s: no memory for the vhost memory table", in->name);
            return VMM_ERR_SYS;
        }
        r = ioctl(in->fd, VHOST_SET_MEM_TABLE, m);
        vmm_dbg("%s: memory table with %u regions: %s", in->name, m->nregions,
                r < 0 ? strerror(errno) : "ok");
        free(m);
        if (r == 0 || errno != E2BIG)
            break;
    }
    if (r < 0) {
        vmm_err("%s: VHOST_SET_MEM_TABLE failed: %s", in->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

static int mem_changed(void *opaque, uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    struct vhost_instance *in = opaque;

    (void)gpa; (void)len; (void)block; (void)plugged;
    /* 没有实例时没有内存表，再打开时会交出那时的 */
    return in->fd < 0 ? VMM_OK : set_mem_table(in);
}

int vhost_instance_setup(struct vhost_instance *in, int fd, const char *name,
                         struct vmm_vm *vm, uint64_t need, uint64_t *have)
{
    uint64_t f;

    in->fd = fd;
    in->name = name;
    in->vm = vm;
    if (vhost_ioctl(fd, VHOST_SET_OWNER, NULL, name, "VHOST_SET_OWNER") ||
        vhost_ioctl(fd, VHOST_GET_FEATURES, &f, name, "VHOST_GET_FEATURES"))
        return VMM_ERR_SYS;
    if ((f & need) != need) {
        vmm_err("%s: the vhost features 0x%llx of this kernel lack some of 0x%llx", name,
                (unsigned long long)f, (unsigned long long)need);
        return VMM_ERR_SYS;
    }
    if (have)
        *have = f;
    mem_share_layout(vm, name);
    if (!in->mem.changed) {
        in->mem = (struct mem_listener){ .changed = mem_changed, .opaque = in };
        mem_add_listener(vm, &in->mem);
    }
    return set_mem_table(in);
}

/* ------------------------------------------------------------------ */
/* 实例的队列                                                          */
/* ------------------------------------------------------------------ */

static int vq_ioctl(const struct vhost_vq *q, unsigned long req, void *arg, const char *what)
{
    return vhost_ioctl(q->in->fd, req, arg, q->call.vd->name, what);
}

static int vq_set_call(struct vhost_call *c, int fd)
{
    struct vhost_vq *q = (struct vhost_vq *)c;
    struct vhost_vring_file f = { .index = q->index, .fd = fd };

    return vq_ioctl(q, VHOST_SET_VRING_CALL, &f, "VHOST_SET_VRING_CALL");
}

static void vq_err_fire(void *opaque, int fd, uint32_t events)
{
    struct vhost_vq *q = opaque;
    struct vmm_vm *vm = q->call.vd->vm;
    struct vhost_vring_state base = { .index = q->index };

    (void)events;
    pthread_mutex_lock(&vm->io_lock);
    /* 在锁里读：读到计数说明这次启动还没有停下，不会把复位之前的错误算到
     * 重新启动之后的设备头上 */
    if (vhost_eventfd_read(fd, q->call.vd->name) && q->ready) {
        vq_ioctl(q, VHOST_GET_VRING_BASE, &base, "VHOST_GET_VRING_BASE");
        q->on_error(q, base.num);
    }
    pthread_mutex_unlock(&vm->io_lock);
}

int vhost_vq_init(struct vhost_vq *q, struct virtio_dev *vd, unsigned qi,
                  struct vhost_instance *in, unsigned index,
                  void (*on_error)(struct vhost_vq *, unsigned), struct event_loop *loop)
{
    int r;

    q->call = (struct vhost_call){ .vd = vd, .qi = qi, .set_call = vq_set_call };
    q->in = in;
    q->index = index;
    q->on_error = on_error;
    q->err_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (q->err_fd < 0) {
        vmm_err("%s: eventfd failed: %s", vd->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(loop, q->err_fd, EPOLLIN, vq_err_fire, q);
    return r != VMM_OK ? r : vhost_call_init(&q->call, loop);
}

int vhost_vq_hand_over(struct vhost_vq *q)
{
    struct virtio_dev *vd = q->call.vd;
    const struct virtio_queue *vq = &vd->queues[q->call.qi];
    struct vhost_vring_file err = { .index = q->index, .fd = q->err_fd };
    struct vhost_vring_cfg c = {
        .index = q->index, .num = vq->size, .kick_fd = vq->kick_fd,
    };
    void *hva[3];

    virtio_queue_set_offloaded(vd, q->call.qi, true);
    if (!vq->enabled)
        return VMM_OK;
    vq_split_rings(&vq->vq, hva);
    c.desc  = (uintptr_t)hva[0];
    c.avail = (uintptr_t)hva[1];
    c.used  = (uintptr_t)hva[2];
    q->call.given = -1;
    if (vhost_vring_setup(q->in->fd, vd->name, &c) != VMM_OK ||
        vq_ioctl(q, VHOST_SET_VRING_ERR, &err, "VHOST_SET_VRING_ERR") != VMM_OK ||
        vhost_call_sync(&q->call) != VMM_OK)
        return VMM_ERR_SYS;
    q->ready = true;
    return VMM_OK;
}

void vhost_vq_take_back(struct vhost_vq *q)
{
    struct vhost_vring_file kick = { .index = q->index, .fd = VHOST_FILE_UNBIND };

    if (q->ready) {
        /* 下一次协商可能让这个队列号归本进程处理 */
        vq_ioctl(q, VHOST_SET_VRING_KICK, &kick, "VHOST_SET_VRING_KICK");
        /* 停下之后不会再有新的错误；留着的计数属于这一次启动 */
        vhost_eventfd_read(q->err_fd, q->call.vd->name);
        q->ready = false;
    }
    virtio_queue_set_offloaded(q->call.vd, q->call.qi, false);
}
