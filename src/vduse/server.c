/* src/vduse/server.c — VDUSE 设备的进程一侧，设计见 include/vduse/server.h */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <linux/vduse.h>
#include <linux/virtio_config.h>

#include "lock.h"
#include "io/event_loop.h"
#include "vduse/server.h"

#define BIT(n) (1ULL << (n))

#define VDUSE_DIR        "/dev/vduse"
/* 内核要求它是 2 的幂，不超过一页。环按页对齐时三块可以分别映射 */
#define RING_ALIGN       4096
/* 兜底：udev 没有运行，或者没有给本用户权限的规则 */
#define NODE_TIMEOUT_MS  10000

/* ------------------------------------------------------------------ */
/* 环                                                                  */
/* ------------------------------------------------------------------ */

static int queue_info(const struct vduse_server *s, unsigned qi, struct vduse_vq_info *info)
{
    memset(info, 0, sizeof(*info));
    info->index = qi;
    return ioctl(s->fd, VDUSE_VQ_GET_INFO, info);
}

static void set_ring_addr(struct virtio_dev *vd, unsigned qi, enum virtio_ring_part part,
                          uint64_t iova)
{
    virtio_queue_set_addr(vd, qi, part, false, (uint32_t)iova);
    virtio_queue_set_addr(vd, qi, part, true, (uint32_t)(iova >> 32));
}

/* 按驱动给的参数启动环 qi，驱动没有启用它时什么也不做。
 *
 * 从环里记的位置开始，不用 info 里的 avail_index。两者在新的环上都是 0；不同的时候，说明前一
 * 个处理方取走了一些请求而没有完成，那些请求只能由这里再做 */
static int start_ring(struct vduse_server *s, unsigned qi)
{
    struct virtio_dev *vd = s->vd;
    struct virtio_queue *q = &vd->queues[qi];
    struct vduse_vq_eventfd kick = { .index = qi, .fd = q->kick_fd };
    struct vduse_vq_info info;

    if (queue_info(s, qi, &info) != 0) {
        vmm_err("vduse: queue %u: VDUSE_VQ_GET_INFO: %s", qi, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (!info.ready)
        return VMM_OK;
    if (info.num <= UINT16_MAX)
        virtio_queue_set_size(vd, qi, (uint16_t)info.num);
    set_ring_addr(vd, qi, VIRTIO_RING_DESC, info.desc_addr);
    set_ring_addr(vd, qi, VIRTIO_RING_DRIVER, info.driver_addr);
    set_ring_addr(vd, qi, VIRTIO_RING_DEVICE, info.device_addr);
    if (q->size == info.num)
        virtio_queue_enable(vd, qi);
    if (!q->enabled) {
        vmm_err("vduse: queue %u cannot start (size %u, desc 0x%llx avail 0x%llx used 0x%llx)",
                qi, info.num, (unsigned long long)info.desc_addr,
                (unsigned long long)info.driver_addr, (unsigned long long)info.device_addr);
        return VMM_ERR_INVAL;
    }
    vq_split_resume(&q->vq);
    if (ioctl(s->fd, VDUSE_VQ_SETUP_KICKFD, &kick) != 0) {
        vmm_err("vduse: queue %u: VDUSE_VQ_SETUP_KICKFD: %s", qi, strerror(errno));
        return VMM_ERR_SYS;
    }
    vmm_dbg("vduse: queue %u running from index %u, size %u", qi, vq_split_next_avail(&q->vq),
            info.num);
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 消息                                                                */
/* ------------------------------------------------------------------ */

/* 驱动写了 status。一次可以跨过几个状态：接管的进程没有见过之前那几步 */
static int set_status(struct vduse_server *s, uint8_t status)
{
    struct virtio_dev *vd = s->vd;
    uint8_t added = status & ~vd->status;
    uint64_t f;
    unsigned qi;
    int r = VMM_OK;

    if (status == 0) {
        virtio_reset(vd);
        /* virtio-vdpa 收回映射时不通知，驱动复位之后旧的地址都不能再用 */
        vduse_iova_invalidate(&s->iova, 0, UINT64_MAX);
        vduse_iova_trim(&s->iova);
        return VMM_OK;
    }
    if (added & VIRTIO_CONFIG_S_FEATURES_OK) {
        if (ioctl(s->fd, VDUSE_DEV_GET_FEATURES, &f) != 0) {
            vmm_err("vduse: VDUSE_DEV_GET_FEATURES: %s", strerror(errno));
            return VMM_ERR_SYS;
        }
        virtio_set_driver_features(vd, 0, (uint32_t)f);
        virtio_set_driver_features(vd, 1, (uint32_t)(f >> 32));
    }
    virtio_set_status(vd, status & ~VIRTIO_CONFIG_S_DRIVER_OK);
    if ((status & VIRTIO_CONFIG_S_FEATURES_OK) && !(vd->status & VIRTIO_CONFIG_S_FEATURES_OK))
        return VMM_ERR_INVAL;       /* 原因已由 virtio 层记下 */
    if (added & VIRTIO_CONFIG_S_DRIVER_OK) {
        for (qi = 0; qi < vd->nr_queues && r == VMM_OK; qi++)
            r = start_ring(s, qi);
        if (r != VMM_OK)
            return r;
        virtio_set_status(vd, status);
    }
    return VMM_OK;
}

/* 处理是同步的，和消息在同一个线程上，所以没有取了一半的请求，位置就是下一个要取的 */
static int get_vq_state(struct vduse_server *s, struct vduse_vq_state *state)
{
    struct vduse_vq_info info;

    if (s->vd->queues[state->index].enabled) {
        state->split.avail_index = vq_split_next_avail(&s->vd->queues[state->index].vq);
        return VMM_OK;
    }
    if (queue_info(s, state->index, &info) != 0)
        return VMM_ERR_SYS;
    state->split.avail_index = info.split.avail_index;
    return VMM_OK;
}

static bool any_running(const struct virtio_dev *vd)
{
    unsigned i;

    for (i = 0; i < vd->nr_queues; i++)
        if (vd->queues[i].enabled)
            return true;
    return false;
}

static int handle(struct vduse_server *s, const struct vduse_dev_request *req,
                  struct vduse_dev_response *resp)
{
    switch (req->type) {
    case VDUSE_SET_STATUS:
        return set_status(s, req->s.status);
    case VDUSE_GET_VQ_STATE:
        resp->vq_state = req->vq_state;
        return get_vq_state(s, &resp->vq_state);
    case VDUSE_UPDATE_IOTLB:
        vmm_dbg("vduse: IOVA [0x%llx, 0x%llx] changed", (unsigned long long)req->iova.start,
                (unsigned long long)req->iova.last);
        vduse_iova_invalidate(&s->iova, req->iova.start, req->iova.last);
        if (!any_running(s->vd))
            vduse_iova_trim(&s->iova);
        return VMM_OK;
    }
    vmm_err("vduse: message type %u is not supported", req->type);
    return VMM_ERR_UNSUPPORTED;
}

static void finish(struct vduse_server *s, int result)
{
    s->result = result;
    sem_post(&s->done);
}

static void on_message(void *opaque, int fd, uint32_t events)
{
    struct vduse_server *s = opaque;
    struct vduse_dev_request req;
    struct vduse_dev_response resp = {0};
    ssize_t n;
    int r;

    if (events & EPOLLERR) {
        s->given_up = true;
        vmm_err("vduse: a message was not answered in time, the kernel has given up on %s",
                s->name);
        evl_del(s->loop, fd);
        finish(s, VMM_ERR_SYS);
        return;
    }
    n = read(fd, &req, sizeof(req));
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n != sizeof(req)) {
        vmm_err("vduse: cannot read a message: %s", n < 0 ? strerror(errno) : "short read");
        evl_del(s->loop, fd);
        finish(s, VMM_ERR_SYS);
        return;
    }
    lock_take(&s->vm.io_lock);
    r = handle(s, &req, &resp);
    lock_release(&s->vm.io_lock);
    resp.request_id = req.request_id;
    resp.result = r == VMM_OK ? VDUSE_REQ_RESULT_OK : VDUSE_REQ_RESULT_FAILED;
    /* 来不及的回答内核不再接受，之后会以 EPOLLERR 报告 */
    if (write(fd, &resp, sizeof(resp)) != sizeof(resp))
        vmm_warn("vduse: the answer to message type %u was refused: %s", req.type,
                 strerror(errno));
}

/* ------------------------------------------------------------------ */
/* 作为 transport 给 virtio 层提供的服务                               */
/* ------------------------------------------------------------------ */

static void vduse_notify_queue(struct virtio_dev *vd, unsigned qi)
{
    const struct vduse_server *s = vd->transport_data;
    uint32_t index = qi;

    /* 驱动可能正在复位设备：内核先清 status 再发消息，这时中断没有人要 */
    if (ioctl(s->fd, VDUSE_VQ_INJECT_IRQ, &index) != 0 && errno != EINVAL)
        vmm_err("vduse: queue %u: VDUSE_VQ_INJECT_IRQ: %s", qi, strerror(errno));
}

static void vduse_notify_config(struct virtio_dev *vd)
{
    const struct vduse_server *s = vd->transport_data;

    if (vd->status & VIRTIO_CONFIG_S_NEEDS_RESET) {
        vmm_err("vduse: %s has stopped and vDPA has no way to tell the driver; its requests stay "
                "unanswered until the driver resets the device", s->name);
        return;
    }
    if (ioctl(s->fd, VDUSE_DEV_INJECT_CONFIG_IRQ) != 0 && errno != EINVAL)
        vmm_err("vduse: VDUSE_DEV_INJECT_CONFIG_IRQ: %s", strerror(errno));
}

static void vduse_reset(struct virtio_dev *vd)
{
    (void)vd;
}

static const struct virtio_transport_ops vduse_transport = {
    .notify_queue  = vduse_notify_queue,
    .notify_config = vduse_notify_config,
    .reset         = vduse_reset,
};

/* ------------------------------------------------------------------ */
/* 创建和接管                                                          */
/* ------------------------------------------------------------------ */

static int open_control(void)
{
    int fd = open(VDUSE_DIR "/control", O_RDWR | O_CLOEXEC);

    if (fd < 0)
        vmm_err("cannot open " VDUSE_DIR "/control: %s%s", strerror(errno),
                errno == ENOENT ? " (is the vduse module loaded?)" : "");
    return fd;
}

/* *existed 为 false 表示设备是这次建出来的 */
static int create_device(struct virtio_dev *vd, const char *name, bool *existed)
{
    struct vduse_dev_config *c;
    int fd, r = VMM_OK;

    *existed = true;
    fd = open_control();
    if (fd < 0)
        return VMM_ERR_SYS;
    c = calloc(1, sizeof(*c) + vd->config_len);
    if (!c) {
        close(fd);
        return VMM_ERR_NOMEM;
    }
    memcpy(c->name, name, strlen(name));
    c->vendor_id   = 0x1af4;        /* 和 virtio PCI 设备的 vendor ID 相同 */
    c->device_id   = vd->device_id;
    c->features    = (uint64_t)virtio_get_device_features(vd, 1) << 32 |
                     virtio_get_device_features(vd, 0);
    c->vq_num      = vd->nr_queues;
    c->vq_align    = RING_ALIGN;
    c->config_size = vd->config_len;
    virtio_config_read(vd, 0, vd->config_len, c->config);
    if (ioctl(fd, VDUSE_CREATE_DEV, c) == 0) {
        *existed = false;
    } else if (errno != EEXIST) {
        vmm_err("cannot create the VDUSE device %s: %s", name, strerror(errno));
        r = VMM_ERR_SYS;
    }
    free(c);
    close(fd);
    return r;
}

static int destroy_device(const struct vduse_server *s)
{
    char arg[VDUSE_NAME_MAX] = {0};
    int fd = open_control(), r;

    if (fd < 0)
        return VMM_ERR_SYS;
    memcpy(arg, s->name, strlen(s->name));
    r = ioctl(fd, VDUSE_DESTROY_DEV, arg);
    if (r == 0)
        vmm_info("%s removed", s->name);
    else if (errno != EBUSY)
        vmm_err("cannot remove %s: %s", s->name, strerror(errno));
    else if (s->given_up)
        vmm_err("%s is broken, remove it from the vDPA bus before starting again", s->name);
    else
        vmm_info("%s is still attached to the vDPA bus and waits for a new server", s->name);
    close(fd);
    return r == 0 ? VMM_OK : VMM_ERR_SYS;
}

static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* 打开 /dev/vduse/NAME。节点刚建出来时只有 root 能用，udev 随后按规则改它的属主和权限，每次
 * 改动 inotify 都会报告 */
static int open_node(const char *name)
{
    char path[sizeof(VDUSE_DIR) + 1 + VDUSE_NAME_MAX], events[4096];
    int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), fd;
    int64_t left, end = now_ms() + NODE_TIMEOUT_MS;
    struct pollfd p = { .fd = ino, .events = POLLIN };

    snprintf(path, sizeof(path), VDUSE_DIR "/%s", name);
    /* 先登记再打开，两步之间的改动才不会漏掉。登记失败时 poll 只剩超时，仍然正确 */
    if (inotify_add_watch(ino, VDUSE_DIR, IN_ATTRIB | IN_CREATE | IN_MOVED_TO) < 0)
        vmm_warn("cannot watch " VDUSE_DIR ": %s", strerror(errno));
    while ((fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK)) < 0 &&
           (errno == EACCES || errno == ENOENT) && (left = end - now_ms()) > 0) {
        poll(&p, 1, (int)left);
        while (read(ino, events, sizeof(events)) > 0)
            ;
    }
    if (fd < 0)
        vmm_err("cannot open %s: %s%s", path, strerror(errno),
                errno == EBUSY ? " (another process serves this device)" :
                errno == EACCES ? " (is there a udev rule for the vduse subsystem?)" : "");
    if (ino >= 0)
        close(ino);
    return fd;
}

/* 创建或者打开设备。内核放弃了的设备对所有 ioctl 都回答 EPERM，删除它再建一个 */
static int open_device(struct vduse_server *s, bool *existed)
{
    int r = create_device(s->vd, s->name, existed);
    uint64_t f;

    if (r != VMM_OK)
        return r;
    s->fd = open_node(s->name);
    if (s->fd >= 0 && *existed && ioctl(s->fd, VDUSE_DEV_GET_FEATURES, &f) != 0 &&
        errno == EPERM) {
        s->given_up = true;
        close(s->fd);
        s->fd = -1;
        r = destroy_device(s);
        if (r == VMM_OK)
            r = create_device(s->vd, s->name, existed);
        if (r != VMM_OK)
            return r;
        s->given_up = false;
        s->fd = open_node(s->name);
    }
    s->iova.dev_fd = s->fd;
    return s->fd < 0 ? VMM_ERR_SYS : VMM_OK;
}

/* 把队列数和大小告诉内核。已有的设备要和这里要提供的一致：队列数在创建时就定了 */
static int setup_queues(struct vduse_server *s)
{
    struct vduse_vq_info info;
    unsigned qi;

    for (qi = 0; qi < s->vd->nr_queues; qi++) {
        struct vduse_vq_config c = { .index = qi, .max_size = s->vd->queue_size };

        if (ioctl(s->fd, VDUSE_VQ_SETUP, &c) != 0)
            break;
    }
    if (qi == s->vd->nr_queues && queue_info(s, qi, &info) != 0 && errno == EINVAL)
        return VMM_OK;
    if (errno == EINVAL || qi == s->vd->nr_queues)
        vmm_err("%s already exists with a different number of queues than %u", s->name,
                s->vd->nr_queues);
    else
        vmm_err("%s: VDUSE_VQ_SETUP: %s", s->name, strerror(errno));
    return VMM_ERR_SYS;
}

/* 前一个进程留下的设备，驱动可能正在用。内核没有读 status 的接口，但只有 DRIVER_OK 之后才
 * 接受配置变更中断，多一次这样的中断没有害处：驱动只是再读一遍配置 */
static int take_over(struct vduse_server *s)
{
    unsigned qi;
    int r;

    if (ioctl(s->fd, VDUSE_DEV_INJECT_CONFIG_IRQ) != 0) {
        vmm_info("%s exists and no driver is using it", s->name);
        return VMM_OK;
    }
    r = set_status(s, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                      VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    if (r != VMM_OK) {
        vmm_err("cannot take over %s from the previous server", s->name);
        return r;
    }
    for (qi = 0; qi < s->vd->nr_queues; qi++)
        virtio_queue_raise(s->vd, qi);
    vmm_info("%s taken over from the previous server", s->name);
    return VMM_OK;
}

int vduse_server_init(struct vduse_server *s, struct virtio_dev *vd, const char *name,
                      struct event_loop *loop)
{
    bool existed = true;
    int r;

    s->fd   = -1;
    s->vd   = vd;
    s->loop = loop;
    s->name = name;
    lock_init(&s->vm.io_lock, LOCK_VM, "io_lock");
    sem_init(&s->done, 0, 0);
    /* 设备只能经 IOVA 访问内存，vduse 模块不接受没有这一位的设备 */
    vd->dev_features  |= BIT(VIRTIO_F_ACCESS_PLATFORM);
    vd->transport      = &vduse_transport;
    vd->transport_data = s;
    vd->mem            = (struct vq_mem){ .map = vduse_iova_map, .opaque = &s->iova };
    if (strlen(name) >= VDUSE_NAME_MAX) {
        vmm_err("the device name is longer than %d bytes", VDUSE_NAME_MAX - 1);
        return VMM_ERR_INVAL;
    }
    r = virtio_init(vd, &s->vm, loop);
    if (r == VMM_OK)
        r = open_device(s, &existed);
    if (r == VMM_OK)
        r = setup_queues(s);
    if (r == VMM_OK && existed) {
        lock_take(&s->vm.io_lock);
        r = take_over(s);
        lock_release(&s->vm.io_lock);
    }
    if (r == VMM_OK)
        r = evl_add(loop, s->fd, EPOLLIN, on_message, s);
    if (r != VMM_OK) {
        if (s->fd >= 0)
            close(s->fd);
        /* 本来就在的设备可能有别人在用，留给用户处理 */
        if (!existed)
            destroy_device(s);
    }
    return r;
}

int vduse_server_wait(struct vduse_server *s)
{
    while (sem_wait(&s->done) != 0 && errno == EINTR)
        ;
    return s->result;
}

void vduse_server_stop(struct vduse_server *s)
{
    finish(s, VMM_OK);
}

void vduse_server_close(struct vduse_server *s)
{
    virtio_reset(s->vd);
    vduse_iova_invalidate(&s->iova, 0, UINT64_MAX);
    vduse_iova_trim(&s->iova);
    /* 打开着的设备删不掉 */
    close(s->fd);
    destroy_device(s);
}
