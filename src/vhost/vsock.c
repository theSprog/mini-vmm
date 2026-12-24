/* src/vhost/vsock.c — 收发队列交给 vhost-vsock 的 virtio socket 设备，见 include/vhost/vsock.h */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/vhost.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "vhost/vsock.h"
#include "virtio/vsock.h"

#define VHOST_VSOCK_PATH "/dev/vhost-vsock"
#define BIT(n)           (1ULL << (n))

/* 本进程的 virtio 层提供给 guest 的环 feature，由 vhost 实现，所以它必须全都支持 */
#define RING_FEATURES (BIT(VIRTIO_F_VERSION_1) | BIT(VIRTIO_RING_F_INDIRECT_DESC) |    \
                       BIT(VIRTIO_RING_F_EVENT_IDX))
#define DEV_FEATURES  BIT(VIRTIO_VSOCK_F_SEQPACKET)

_Static_assert(offsetof(struct vhost_vsock, vd) == 0, "vd is cast back to struct vhost_vsock");

static struct vhost_vsock *of(struct virtio_dev *vd)
{
    return (struct vhost_vsock *)vd;
}

/* ------------------------------------------------------------------ */
/* 实例                                                                */
/* ------------------------------------------------------------------ */

static int set_cid(struct vhost_vsock *v)
{
    uint64_t cid = v->guest_cid;

    if (ioctl(v->fd, VHOST_VSOCK_SET_GUEST_CID, &cid) == 0)
        return VMM_OK;
    if (errno == EADDRINUSE)
        vmm_err("%s: guest CID %u is already in use on this host", v->vd.name, v->guest_cid);
    else
        vmm_err("%s: VHOST_VSOCK_SET_GUEST_CID failed: %s", v->vd.name, strerror(errno));
    return VMM_ERR_SYS;
}

static void instance_close(struct vhost_vsock *v)
{
    if (v->fd >= 0)
        close(v->fd);
    v->fd = -1;
}

static int instance_open(struct vhost_vsock *v)
{
    uint64_t have;
    unsigned i;

    v->fd = open(VHOST_VSOCK_PATH, O_RDWR | O_CLOEXEC);
    if (v->fd < 0) {
        vmm_err("%s: cannot open %s: %s (vhost=on needs the vhost_vsock module and read-write "
                "access to it)", v->vd.name, VHOST_VSOCK_PATH, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (vhost_instance_setup(v->fd, v->vd.name, v->vm, RING_FEATURES, &have) != VMM_OK ||
        set_cid(v) != VMM_OK) {
        instance_close(v);
        return VMM_ERR_SYS;
    }
    v->vd.dev_features = have & DEV_FEATURES;
    for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)
        v->vq[i].vhost_fd = v->fd;
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 启动与停止                                                          */
/* ------------------------------------------------------------------ */

static int set_running(struct vhost_vsock *v, int on)
{
    return vhost_ioctl(v->fd, VHOST_VSOCK_SET_RUNNING, &on, v->vd.name,
                       "VHOST_VSOCK_SET_RUNNING");
}

static int start(struct vhost_vsock *v)
{
    uint64_t f = v->vd.driver_features & (RING_FEATURES | DEV_FEATURES);
    unsigned i;

    if (vhost_ioctl(v->fd, VHOST_SET_FEATURES, &f, v->vd.name, "VHOST_SET_FEATURES") != VMM_OK)
        return VMM_ERR_SYS;
    for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)
        if (vhost_vq_hand_over(&v->vq[i]) != VMM_OK)
            return VMM_ERR_SYS;
    return set_running(v, 1);
}

/* 返回时内核不再访问 guest 内存，连接都已经断开，换上了一个没用过的实例。上一次没能换
 * 上时再试一次 */
static void stop(struct vhost_vsock *v)
{
    unsigned i;

    if (v->started) {
        v->started = false;
        set_running(v, 0);
        for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)
            vhost_vq_take_back(&v->vq[i]);
        instance_close(v);
    }
    if (v->fd < 0 && instance_open(v) != VMM_OK)
        vmm_err("%s: the device does not work any more, CID %u is no longer reserved",
                v->vd.name, v->guest_cid);
}

static void on_vring_error(struct vhost_vq *q, unsigned avail_idx)
{
    struct virtio_dev *vd = q->call.vd;

    vmm_guest_warn("%s: vhost-vsock cannot process queue %u at avail index %u (invalid ring "
                   "contents or packet)", vd->name, q->call.qi, avail_idx);
    stop(of(vd));
    virtio_device_error(vd, "vhost-vsock reported an error");
}

/* ------------------------------------------------------------------ */
/* virtio_dev_ops                                                      */
/* ------------------------------------------------------------------ */

/* 收发队列在内核里，走到这里的只有事件队列。没有事件要报，buffer 留在环里 */
static bool vhost_vsock_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    (void)vd; (void)qi;
    return false;
}

static void vhost_vsock_driver_ok(struct virtio_dev *vd)
{
    struct vhost_vsock *v = of(vd);

    if (v->fd < 0) {
        virtio_device_error(vd, "the vhost-vsock instance is gone");
        return;
    }
    if (!vd->queues[VSOCK_RXQ].enabled || !vd->queues[VSOCK_TXQ].enabled) {
        virtio_device_error(vd, "vhost-vsock needs both packet queues");
        return;
    }
    v->started = true;
    if (start(v) != VMM_OK) {
        stop(v);
        virtio_device_error(vd, "vhost-vsock did not start");
        return;
    }
    vmm_dbg("%s: vhost-vsock runs the packet queues", vd->name);
}

static void vhost_vsock_reset(struct virtio_dev *vd)
{
    stop(of(vd));
}

static void vhost_vsock_irq_routing_changed(struct virtio_dev *vd)
{
    unsigned i;

    for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)
        if (of(vd)->vq[i].ready)
            vhost_call_sync(&of(vd)->vq[i].call);
}

static const struct virtio_dev_ops vhost_vsock_ops = {
    .handle_queue        = vhost_vsock_handle_queue,
    .driver_ok           = vhost_vsock_driver_ok,
    .reset               = vhost_vsock_reset,
    .irq_routing_changed = vhost_vsock_irq_routing_changed,
};

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

int vhost_vsock_init(struct vhost_vsock *v, const char *name, uint32_t guest_cid,
                     struct vmm_vm *vm, struct event_loop *loop)
{
    unsigned i;
    int r;

    v->vm            = vm;
    v->guest_cid     = guest_cid;
    v->cfg.guest_cid = htole64(guest_cid);
    v->vd.name       = name;
    v->vd.device_id  = VIRTIO_ID_VSOCK;
    v->vd.ops        = &vhost_vsock_ops;
    v->vd.nr_queues  = VSOCK_NR_QUEUES;
    v->vd.queue_size = VIRTIO_VSOCK_QUEUE_SIZE;
    v->vd.config     = &v->cfg;
    v->vd.config_len = sizeof(v->cfg);
    r = instance_open(v);
    for (i = 0; i < VHOST_VSOCK_NR_VQS && r == VMM_OK; i++)
        r = vhost_vq_init(&v->vq[i], &v->vd, i, v->fd, i, on_vring_error, loop);
    return r;
}

void vhost_vsock_close(struct vhost_vsock *v)
{
    instance_close(v);
}
