/* src/vhost/net.c — 把收发队列交给 vhost-net，设计见 include/vhost/net.h */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "vhost/net.h"
#include "virtio/virtio.h"

#define VHOST_NET_PATH "/dev/vhost-net"
#define BIT(n)         (1ULL << (n))

/* 由队列的处理方实现的 feature，驱动接受了哪几位就告诉 vhost。提供给 guest 的
 * 正是这几位加上不涉及环的 feature，所以 vhost 必须全都支持 */
#define VQ_FEATURES (BIT(VIRTIO_F_VERSION_1) | BIT(VIRTIO_RING_F_INDIRECT_DESC) |      \
                     BIT(VIRTIO_RING_F_EVENT_IDX) | BIT(VIRTIO_NET_F_MRG_RXBUF))

static int vn_ioctl(const struct vhost_net_vq *q, unsigned long req, void *arg, const char *what)
{
    return vhost_ioctl(q->vhost_fd, req, arg, q->vn->vd->name, what);
}

/* ------------------------------------------------------------------ */
/* 启动与停止                                                          */
/* ------------------------------------------------------------------ */

static int set_backend(struct vhost_net_vq *q, bool on)
{
    struct vhost_vring_file f = {
        .index = q->index,
        .fd    = on ? q->vn->nd->q[q->call.qi / 2].fd : -1,
    };

    if (q->running == on)
        return VMM_OK;
    if (vn_ioctl(q, VHOST_NET_SET_BACKEND, &f, "VHOST_NET_SET_BACKEND") != VMM_OK)
        return VMM_ERR_SYS;
    q->running = on;
    return VMM_OK;
}

static int set_call(struct vhost_call *c, int fd)
{
    struct vhost_net_vq *q = (struct vhost_net_vq *)c;
    struct vhost_vring_file f = { .index = q->index, .fd = fd };

    return vn_ioctl(q, VHOST_SET_VRING_CALL, &f, "VHOST_SET_VRING_CALL");
}

/* 把一个启用了的队列的参数交给 vhost，还不开始处理 */
static int vq_prepare(struct vhost_net_vq *q)
{
    const struct virtio_queue *vq = &q->vn->vd->queues[q->call.qi];
    struct vhost_vring_file err = { .index = q->index, .fd = q->err_fd };
    struct vhost_vring_cfg c = {
        .index = q->index, .num = vq->size, .kick_fd = vq->kick_fd,
    };
    void *hva[3];

    vq_split_rings(&vq->vq, hva);
    c.desc  = (uintptr_t)hva[0];
    c.avail = (uintptr_t)hva[1];
    c.used  = (uintptr_t)hva[2];
    q->call.given = -1;
    if (vhost_vring_setup(q->vhost_fd, q->vn->vd->name, &c) != VMM_OK ||
        vn_ioctl(q, VHOST_SET_VRING_ERR, &err, "VHOST_SET_VRING_ERR") != VMM_OK ||
        vhost_call_sync(&q->call) != VMM_OK)
        return VMM_ERR_SYS;
    q->ready = true;
    return VMM_OK;
}

static int start_all(struct vhost_net *vn, unsigned pairs, unsigned rx_pairs)
{
    uint64_t f = vn->vd->driver_features & VQ_FEATURES;
    unsigned qi;

    for (qi = 0; qi < 2 * pairs; qi++) {
        struct vhost_net_vq *q = &vn->vq[qi];

        /* 没启用的也收回，驱动误发的 kick 不会落到本进程的收发代码上 */
        virtio_queue_set_offloaded(vn->vd, qi, true);
        if (q->index == 0 &&
            vn_ioctl(q, VHOST_SET_FEATURES, &f, "VHOST_SET_FEATURES") != VMM_OK)
            return VMM_ERR_SYS;
        if (vn->vd->queues[qi].enabled && vq_prepare(q) != VMM_OK)
            return VMM_ERR_SYS;
    }
    /* DRIVER_OK 之前到达的帧丢掉：设备那时还没工作，而且它们可能带着上一次
     * 协商的 offload */
    if (netdev_rx_drain(vn->nd) != VMM_OK)
        return VMM_ERR_SYS;
    for (qi = 1; qi < 2 * pairs; qi += 2)
        if (vn->vq[qi].ready && set_backend(&vn->vq[qi], true) != VMM_OK)
            return VMM_ERR_SYS;
    return vhost_net_set_rx(vn, rx_pairs);
}

int vhost_net_start(struct vhost_net *vn, unsigned pairs, unsigned rx_pairs)
{
    int r = start_all(vn, pairs, rx_pairs);

    if (r != VMM_OK) {
        vhost_net_stop(vn);
        return r;
    }
    vmm_dbg("%s: vhost-net runs %u queue pairs, receiving on %u", vn->vd->name, pairs,
            rx_pairs);
    return VMM_OK;
}

void vhost_net_stop(struct vhost_net *vn)
{
    unsigned qi;

    for (qi = 0; qi < 2 * vn->nr_pairs; qi++) {
        struct vhost_net_vq *q = &vn->vq[qi];
        struct vhost_vring_file kick = { .index = q->index, .fd = VHOST_FILE_UNBIND };

        /* 停不下来时内核还会写 guest 内存，没有补救办法，日志已经记下 */
        set_backend(q, false);
        if (q->ready) {
            /* 下一次协商可能让这个队列号变成控制队列，kick 归本进程 */
            vn_ioctl(q, VHOST_SET_VRING_KICK, &kick, "VHOST_SET_VRING_KICK");
            /* 停下之后不会再有新的错误；留着的计数属于这一次启动 */
            vhost_eventfd_read(q->err_fd, vn->vd->name);
            q->ready = false;
        }
        virtio_queue_set_offloaded(vn->vd, qi, false);
    }
}

int vhost_net_set_rx(struct vhost_net *vn, unsigned rx_pairs)
{
    unsigned p;

    for (p = 0; p < vn->nr_pairs; p++)
        if (vn->vq[2 * p].ready && set_backend(&vn->vq[2 * p], p < rx_pairs) != VMM_OK)
            return VMM_ERR_SYS;
    return VMM_OK;
}

void vhost_net_irq_routing_changed(struct vhost_net *vn)
{
    unsigned qi;

    for (qi = 0; qi < 2 * vn->nr_pairs; qi++)
        if (vn->vq[qi].ready)
            vhost_call_sync(&vn->vq[qi].call);
}

/* ------------------------------------------------------------------ */
/* 错误通知                                                            */
/* ------------------------------------------------------------------ */

static void err_fire(void *opaque, int fd, uint32_t events)
{
    struct vhost_net_vq *q = opaque;
    struct virtio_dev *vd = q->vn->vd;
    struct vhost_vring_state base = { .index = q->index };

    (void)events;
    pthread_mutex_lock(&vd->vm->io_lock);
    /* 在锁里读：读到计数说明这次启动还没有停下，不会把复位之前的错误算到
     * 重新启动之后的设备头上 */
    if (vhost_eventfd_read(fd, vd->name) && q->ready) {
        vn_ioctl(q, VHOST_GET_VRING_BASE, &base, "VHOST_GET_VRING_BASE");
        vmm_guest_warn("%s: vhost-net cannot process queue %u at avail index %u "
                       "(invalid ring contents, or the TAP is gone)", vd->name, q->call.qi,
                       base.num);
        vhost_net_stop(q->vn);
        virtio_device_error(vd, "vhost-net reported an error");
    }
    pthread_mutex_unlock(&vd->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

/* 每个内存 slot 一项的内存表，调用方 free */
static struct vhost_memory *build_mem_table(struct vmm_vm *vm)
{
    const struct vmm_mem_slot *s;
    struct vhost_memory *m;
    unsigned n = 0;

    for (s = mem_next_slot(vm, 0); s; s = mem_next_slot(vm, s->gpa + s->size))
        n++;
    m = calloc(1, sizeof(*m) + n * sizeof(m->regions[0]));
    if (!m)
        return NULL;
    for (s = mem_next_slot(vm, 0); s; s = mem_next_slot(vm, s->gpa + s->size))
        m->regions[m->nregions++] = (struct vhost_memory_region){
            .guest_phys_addr = s->gpa,
            .memory_size     = s->size,
            .userspace_addr  = (uintptr_t)s->hva,
        };
    return m;
}

static int instance_init(int fd, const char *name, struct vhost_memory *mem)
{
    uint64_t have;

    if (vhost_ioctl(fd, VHOST_SET_OWNER, NULL, name, "VHOST_SET_OWNER") ||
        vhost_ioctl(fd, VHOST_GET_FEATURES, &have, name, "VHOST_GET_FEATURES"))
        return VMM_ERR_SYS;
    if ((have & VQ_FEATURES) != VQ_FEATURES) {
        vmm_err("%s: vhost-net features 0x%llx lack some of 0x%llx", name,
                (unsigned long long)have, (unsigned long long)VQ_FEATURES);
        return VMM_ERR_INVAL;
    }
    return vhost_ioctl(fd, VHOST_SET_MEM_TABLE, mem, name, "VHOST_SET_MEM_TABLE");
}

static int vq_init(struct vhost_net *vn, unsigned qi, int fd, struct event_loop *loop)
{
    struct vhost_net_vq *q = &vn->vq[qi];
    int r;

    q->vn = vn;
    q->vhost_fd = fd;
    q->index = qi % 2;
    q->call = (struct vhost_call){ .vd = vn->vd, .qi = qi, .set_call = set_call };
    q->err_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (q->err_fd < 0) {
        vmm_err("%s: eventfd failed: %s", vn->vd->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(loop, q->err_fd, EPOLLIN, err_fire, q);
    return r != VMM_OK ? r : vhost_call_init(&q->call, loop);
}

int vhost_net_init(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                   const int *fds, struct vmm_vm *vm, struct event_loop *loop)
{
    struct vhost_memory *mem = build_mem_table(vm);
    unsigned p;
    int r = mem ? VMM_OK : VMM_ERR_NOMEM;

    mem_share_layout(vm, vd->name);
    vn->vd = vd;
    vn->nd = nd;
    vn->nr_pairs = nd->nr_queues;
    for (p = 0; p < vn->nr_pairs && r == VMM_OK; p++) {
        r = instance_init(fds[p], vd->name, mem);
        if (r == VMM_OK)
            r = vq_init(vn, 2 * p, fds[p], loop);
        if (r == VMM_OK)
            r = vq_init(vn, 2 * p + 1, fds[p], loop);
    }
    free(mem);
    if (r == VMM_OK)
        vmm_info("%s: %u queue pair%s handled by vhost-net", vd->name, vn->nr_pairs,
                 vn->nr_pairs > 1 ? "s" : "");
    return r;
}

int vhost_net_open(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                   struct vmm_vm *vm, struct event_loop *loop)
{
    int fds[NETDEV_MAX_QUEUES] = { -1 }, r = VMM_OK;
    unsigned n;

    for (n = 0; n < nd->nr_queues; n++) {
        fds[n] = open(VHOST_NET_PATH, O_RDWR | O_CLOEXEC);
        if (fds[n] < 0) {
            vmm_err("netdev %s: cannot open %s: %s (vhost=on needs the vhost_net module and "
                    "read-write access to it)", nd->id, VHOST_NET_PATH, strerror(errno));
            r = VMM_ERR_SYS;
            break;
        }
    }
    if (r == VMM_OK)
        r = vhost_net_init(vn, vd, nd, fds, vm, loop);
    while (r != VMM_OK && n--)
        close(fds[n]);
    return r;
}

void vhost_net_close(struct vhost_net *vn)
{
    unsigned p;

    /* 关闭 fd 就停下：vhost_net_release 先摘后端、等线程做完手上的事 */
    for (p = 0; p < vn->nr_pairs; p++)
        close(vn->vq[2 * p].vhost_fd);
    vn->nr_pairs = 0;
}
