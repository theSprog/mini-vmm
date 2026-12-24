/* src/vhost/vhost.c — 各种 vhost 后端共用的队列设置，见 include/vhost/vhost.h */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>

#include "vmm.h"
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
    struct vhost_vring_file f = { .index = c->index };

    if (!(vd->status & VIRTIO_CONFIG_S_DRIVER_OK) || !vd->queues[c->qi].enabled)
        return VMM_OK;
    f.fd = vd->transport->queue_irqfd(vd, c->qi);
    if (f.fd < 0)
        f.fd = c->relay_fd;
    if (f.fd == c->given)
        return VMM_OK;
    if (vhost_ioctl(c->vhost_fd, VHOST_SET_VRING_CALL, &f, vd->name, "VHOST_SET_VRING_CALL"))
        return VMM_ERR_SYS;
    c->given = f.fd;
    vmm_dbg("%s: queue %u interrupts %s", vd->name, c->qi,
            f.fd == c->relay_fd ? "relayed by the I/O thread" : "go to KVM via irqfd");
    return VMM_OK;
}
