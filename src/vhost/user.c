/* src/vhost/user.c — vhost-user 的 front end，设计见 include/vhost/user.h */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "vhost/user.h"
#include "vhost/user_msg.h"

#define BIT(n) (1ULL << (n))

/* 等一个回复或者等在途请求做完，超过这么久提示一次。只影响日志 */
#define SLOW_WARN_S  5
/* 停环时查看 used.idx 的间隔 */
#define DRAIN_POLL_MS 1

static struct vhost_user *to_vu(struct virtio_dev *vd)
{
    return (struct vhost_user *)vd;
}

/* ------------------------------------------------------------------ */
/* 环里的进度                                                          */
/* ------------------------------------------------------------------ */

static uint16_t load_idx(const uint16_t *p)
{
    return le16toh(__atomic_load_n(p, __ATOMIC_ACQUIRE));
}

/* 到 avail 为止还没完成的请求数。环在 guest 手里，差值大于环的大小说明 idx 是
 * 乱写的，或者完成的已经超过 avail（驱动又放了新的请求），都没有可等的 */
static uint16_t ring_pending(const struct vhost_user_ring *r, uint16_t avail)
{
    uint16_t n = (uint16_t)(avail - load_idx(r->used_idx));

    return n <= r->size ? n : 0;
}

static unsigned outstanding(const struct vhost_user *vu)
{
    unsigned qi, n = 0;

    for (qi = 0; qi < vu->vd.nr_queues; qi++)
        if (vu->ring[qi].started)
            n += ring_pending(&vu->ring[qi], load_idx(vu->ring[qi].avail_idx));
    return n;
}

/* ------------------------------------------------------------------ */
/* 消息                                                                */
/* ------------------------------------------------------------------ */

/* 连接不能再用了。只报告一次；主动关掉两个方向，后端知道该退出，登记在事件循环
 * 里的 sock_event 随后收走 fd。持 io_lock，或者还没有挂载 */
__attribute__((format(printf, 2, 3)))
static void lose_backend(struct vhost_user *vu, const char *fmt, ...)
{
    char why[160];
    va_list ap;

    if (vu->dead)
        return;
    vu->dead = true;
    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    shutdown(vu->sock, SHUT_RDWR);
    vmm_err("%s: lost the vhost-user back end %s (pid %d): %s; %u requests were outstanding",
            vu->vd.name, vu->path, (int)vu->pid, why, outstanding(vu));
    if (vu->vd.transport)
        virtio_device_error(&vu->vd, "the vhost-user back end is gone");
}

static void still_waiting(void *opaque)
{
    struct vhost_user *vu = opaque;

    if (vu->slow_warned)
        return;
    vu->slow_warned = true;
    vmm_warn("%s: the vhost-user back end %s (pid %d) has not answered %s for %d s, "
             "still waiting", vu->vd.name, vu->path, (int)vu->pid,
             vhost_user_request_str(vu->waiting), SLOW_WARN_S);
}

/* 发出 m，等对应的回复，回复写回 *m */
static int transact(struct vhost_user *vu, struct vhost_user_msg *m)
{
    uint32_t req = m->hdr.request;
    const char *name = vhost_user_request_str(req);
    int r;

    if (vu->dead)
        return VMM_ERR_SYS;
    r = vhost_user_send(vu->sock, m);
    if (r == VMM_OK) {
        vu->waiting = req;
        vu->slow_warned = false;
        r = vhost_user_recv(vu->sock, m, still_waiting, vu);
    }
    if (r == VMM_ERR_EXIT) {
        lose_backend(vu, "it closed the connection during %s", name);
        return VMM_ERR_SYS;
    }
    if (r == VMM_ERR_SYS) {
        lose_backend(vu, "%s failed: %s", name, strerror(errno));
        return VMM_ERR_SYS;
    }
    /* 用到的回复都不带 fd */
    vhost_user_close_fds(m);
    if (r != VMM_OK || m->hdr.request != req || !(m->hdr.flags & VHOST_USER_REPLY)) {
        lose_backend(vu, "bad reply to %s (request %u flags 0x%x size %u)", name,
                     m->hdr.request, m->hdr.flags, m->hdr.size);
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* 本身就有回复的请求。回复的 payload 必须正好是 reply_size 字节 */
static int get(struct vhost_user *vu, struct vhost_user_msg *m, uint32_t reply_size)
{
    uint32_t req = m->hdr.request;
    int r = transact(vu, m);

    if (r == VMM_OK && m->hdr.size != reply_size) {
        vmm_err("%s: the vhost-user back end %s answered %s with %u bytes, expected %u",
                vu->vd.name, vu->path, vhost_user_request_str(req), m->hdr.size, reply_size);
        return VMM_ERR_INVAL;
    }
    return r;
}

static int get_u64(struct vhost_user *vu, uint32_t req, uint64_t *out)
{
    struct vhost_user_msg m = { .hdr.request = req };
    int r = get(vu, &m, sizeof(m.u64));

    *out = m.u64;
    return r;
}

/* 改变后端状态的请求：要它处理完再回答，非 0 就是失败 */
static int set(struct vhost_user *vu, struct vhost_user_msg *m)
{
    uint32_t req = m->hdr.request;
    int r;

    m->hdr.flags |= VHOST_USER_NEED_REPLY;
    r = get(vu, m, sizeof(m->u64));
    if (r == VMM_OK && m->u64) {
        vmm_err("%s: the vhost-user back end %s refused %s (%llu)", vu->vd.name, vu->path,
                vhost_user_request_str(req), (unsigned long long)m->u64);
        return VMM_ERR_INVAL;
    }
    return r;
}

static int set_u64(struct vhost_user *vu, uint32_t req, uint64_t val)
{
    struct vhost_user_msg m = { .hdr = { .request = req, .size = sizeof(m.u64) }, .u64 = val };

    return set(vu, &m);
}

static int set_vring(struct vhost_user *vu, uint32_t req, unsigned index, unsigned num)
{
    struct vhost_user_msg m = {
        .hdr   = { .request = req, .size = sizeof(m.state) },
        .state = { .index = index, .num = num },
    };

    return set(vu, &m);
}

/* KICK、CALL、ERR：u64 里是环号，fd 随消息走 */
static int set_vring_fd(struct vhost_user *vu, uint32_t req, unsigned index, int fd)
{
    struct vhost_user_msg m = {
        .hdr = { .request = req, .size = sizeof(m.u64) },
        .u64 = index, .fds = { fd }, .nr_fds = 1,
    };

    return set(vu, &m);
}

static int ring_set_call(struct vhost_call *c, int fd)
{
    return set_vring_fd(to_vu(c->vd), VHOST_USER_SET_VRING_CALL, c->qi, fd);
}

/* ------------------------------------------------------------------ */
/* 环的启动与停止                                                      */
/* ------------------------------------------------------------------ */

static void signal_fd(const struct vhost_user *vu, int fd)
{
    static const uint64_t one = 1;

    /* EAGAIN 是计数已到上限：对方本来就会被唤醒 */
    if (write(fd, &one, sizeof(one)) != sizeof(one) && errno != EAGAIN)
        vmm_err("%s: write(eventfd) failed: %s", vu->vd.name, strerror(errno));
}

static int ring_start(struct vhost_user *vu, unsigned qi)
{
    const struct virtio_queue *q = &vu->vd.queues[qi];
    struct vhost_user_ring *r = &vu->ring[qi];
    struct vhost_user_msg m = { .hdr = { .request = VHOST_USER_SET_VRING_ADDR,
                                         .size = sizeof(m.addr) } };
    void *hva[3];

    vq_split_rings(&q->vq, hva);
    r->size = q->size;
    r->avail_idx = (const uint16_t *)hva[1] + 1;    /* 环的头两个字段是 flags、idx */
    r->used_idx  = (const uint16_t *)hva[2] + 1;
    r->failed = false;
    r->call.given = -1;
    /* 环的地址用本进程的虚拟地址，后端按内存表里的 user_addr 换算 */
    m.addr = (struct vhost_vring_addr){
        .index           = qi,
        .desc_user_addr  = (uintptr_t)hva[0],
        .avail_user_addr = (uintptr_t)hva[1],
        .used_user_addr  = (uintptr_t)hva[2],
    };
    if (set_vring(vu, VHOST_USER_SET_VRING_NUM, qi, q->size) != VMM_OK ||
        set_vring(vu, VHOST_USER_SET_VRING_BASE, qi, 0) != VMM_OK ||
        set(vu, &m) != VMM_OK ||
        vhost_call_sync(&r->call) != VMM_OK ||
        set_vring_fd(vu, VHOST_USER_SET_VRING_ERR, qi, r->err_fd) != VMM_OK ||
        set_vring(vu, VHOST_USER_SET_VRING_ENABLE, qi, 1) != VMM_OK ||
        /* 后端收到 KICK 就开始处理，所以放在最后 */
        set_vring_fd(vu, VHOST_USER_SET_VRING_KICK, qi, q->kick_fd) != VMM_OK)
        return VMM_ERR_SYS;
    r->started = true;
    /* 协议要求启动之后 kick 一次：启动之前驱动放进来的请求可能没人看到 */
    signal_fd(vu, q->kick_fd);
    vmm_dbg("%s: ring %u handed to the back end, size %u", vu->vd.name, qi, q->size);
    return VMM_OK;
}

static double since(const struct timespec *t0)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - t0->tv_sec) + (double)(t.tv_nsec - t0->tv_nsec) / 1e9;
}

/* 等此刻已经在环里的请求全部完成，理由见文件头。后端断开或者报告环坏了时返回，
 * 那时不会再有请求完成 */
static void ring_drain(struct vhost_user *vu, unsigned qi)
{
    struct vhost_user_ring *r = &vu->ring[qi];
    uint16_t avail = load_idx(r->avail_idx), n = ring_pending(r, avail);
    struct pollfd p[2] = { { .fd = vu->sock, .events = POLLRDHUP },
                           { .fd = r->err_fd, .events = POLLIN } };
    bool warned = false;
    struct timespec t0;

    if (!n)
        return;
    signal_fd(vu, vu->vd.queues[qi].kick_fd);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (ring_pending(r, avail)) {
        if (poll(p, 2, DRAIN_POLL_MS) > 0) {
            if (p[0].revents)
                lose_backend(vu, "it closed the connection while ring %u was being stopped", qi);
            return;
        }
        if (!warned && since(&t0) > SLOW_WARN_S) {
            warned = true;
            vmm_warn("%s: ring %u: the vhost-user back end %s (pid %d) has not finished %u "
                     "requests in %d s, still waiting", vu->vd.name, qi, vu->path,
                     (int)vu->pid, ring_pending(r, avail), SLOW_WARN_S);
        }
    }
    vmm_dbg("%s: ring %u: the back end finished the last %u requests", vu->vd.name, qi, n);
}

static void ring_stop(struct vhost_user *vu, unsigned qi)
{
    struct vhost_user_ring *r = &vu->ring[qi];
    struct vhost_user_msg m = {
        .hdr   = { .request = VHOST_USER_GET_VRING_BASE, .size = sizeof(m.state) },
        .state = { .index = qi },
    };

    if (!r->started)
        return;
    if (!vu->dead && !r->failed)
        ring_drain(vu, qi);
    /* 停不下来时没有补救办法，日志已经记下 */
    if (!vu->dead)
        get(vu, &m, sizeof(m.state));
    r->started = false;
    /* 停下之后不会再有新的错误；留着的计数属于这一次启动 */
    vhost_eventfd_read(r->err_fd, vu->vd.name);
}

/* ------------------------------------------------------------------ */
/* virtio_dev_ops                                                      */
/* ------------------------------------------------------------------ */

static bool vu_accept_features(struct virtio_dev *vd, uint64_t features)
{
    struct vhost_user *vu = to_vu(vd);

    if (vu->dead) {
        vmm_guest_warn("%s: FEATURES_OK refused: the vhost-user back end %s is gone", vd->name,
                       vu->path);
        return false;
    }
    /* 不确认 PROTOCOL_FEATURES 时后端把所有环当成已启用，不等 SET_VRING_ENABLE */
    return set_u64(vu, VHOST_USER_SET_FEATURES,
                   features | BIT(VHOST_USER_F_PROTOCOL_FEATURES)) == VMM_OK;
}

static void vu_driver_ok(struct virtio_dev *vd)
{
    struct vhost_user *vu = to_vu(vd);
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        if (vd->queues[qi].enabled && ring_start(vu, qi) != VMM_OK) {
            virtio_device_error(vd, "the vhost-user back end did not take a ring");
            return;
        }
}

static void vu_reset(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        ring_stop(to_vu(vd), qi);
}

static void vu_irq_routing_changed(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        if (to_vu(vd)->ring[qi].started)
            vhost_call_sync(&to_vu(vd)->ring[qi].call);
}

static const struct virtio_dev_ops vu_ops = {
    .accept_features     = vu_accept_features,
    .driver_ok           = vu_driver_ok,
    .reset               = vu_reset,
    .irq_routing_changed = vu_irq_routing_changed,
};

/* ------------------------------------------------------------------ */
/* I/O 线程上的事件                                                    */
/* ------------------------------------------------------------------ */

/* 只登记了断开，回复由发消息的线程自己收 */
static void sock_event(void *opaque, int fd, uint32_t events)
{
    struct vhost_user *vu = opaque;

    (void)events;
    pthread_mutex_lock(&vu->vd.vm->io_lock);
    lose_backend(vu, "it closed the connection");
    evl_del(vu->vd.loop, fd);
    close(fd);
    vu->sock = -1;
    pthread_mutex_unlock(&vu->vd.vm->io_lock);
}

static void ring_err_event(void *opaque, int fd, uint32_t events)
{
    struct vhost_user_ring *r = opaque;
    struct virtio_dev *vd = r->call.vd;

    (void)events;
    pthread_mutex_lock(&vd->vm->io_lock);
    /* 在锁里读：读到计数说明这次启动还没有停下 */
    if (vhost_eventfd_read(fd, vd->name) && r->started) {
        r->failed = true;
        /* 后端可以让几个环一起报错，设备只需要报一次 */
        if (!(vd->status & VIRTIO_CONFIG_S_NEEDS_RESET)) {
            vmm_guest_warn("%s: the vhost-user back end reports an error on ring %u",
                           vd->name, r->call.qi);
            virtio_device_error(vd, "the vhost-user back end cannot process a ring");
        }
    }
    pthread_mutex_unlock(&vd->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

static int negotiate(struct vhost_user *vu, const struct vhost_user_class *cls)
{
    uint64_t need = BIT(VHOST_USER_PROTOCOL_F_REPLY_ACK) |
                    (cls->backend_config ? BIT(VHOST_USER_PROTOCOL_F_CONFIG) : 0);
    uint64_t want = BIT(VHOST_USER_F_PROTOCOL_FEATURES) | BIT(VIRTIO_F_VERSION_1);
    struct vhost_user_msg m = { .hdr = { .request = VHOST_USER_SET_PROTOCOL_FEATURES,
                                         .size = sizeof(m.u64) } };
    uint64_t have;

    if (get_u64(vu, VHOST_USER_GET_FEATURES, &vu->features) != VMM_OK)
        return VMM_ERR_SYS;
    if ((vu->features & want) != want) {
        vmm_err("%s: the vhost-user back end %s offers features 0x%llx, "
                "VERSION_1 and PROTOCOL_FEATURES (0x%llx) are required", vu->vd.name, vu->path,
                (unsigned long long)vu->features, (unsigned long long)want);
        return VMM_ERR_INVAL;
    }
    if (get_u64(vu, VHOST_USER_GET_PROTOCOL_FEATURES, &have) != VMM_OK)
        return VMM_ERR_SYS;
    if ((have & need) != need) {
        vmm_err("%s: the vhost-user back end %s offers protocol features 0x%llx, "
                "0x%llx (REPLY_ACK%s) are required", vu->vd.name, vu->path,
                (unsigned long long)have, (unsigned long long)need,
                cls->backend_config ? ", CONFIG" : "");
        return VMM_ERR_INVAL;
    }
    vu->protocol = need | (have & BIT(VHOST_USER_PROTOCOL_F_MQ));
    /* REPLY_ACK 从这一条之后才生效，所以它自己没有回复 */
    m.u64 = vu->protocol;
    if (vhost_user_send(vu->sock, &m) != VMM_OK) {
        lose_backend(vu, "SET_PROTOCOL_FEATURES failed");
        return VMM_ERR_SYS;
    }
    m = (struct vhost_user_msg){ .hdr.request = VHOST_USER_SET_OWNER };
    return set(vu, &m);
}

static int choose_queues(struct vhost_user *vu, unsigned fixed, unsigned want, unsigned nr_vcpus)
{
    uint64_t max = 1;

    if ((vu->protocol & BIT(VHOST_USER_PROTOCOL_F_MQ)) &&
        get_u64(vu, VHOST_USER_GET_QUEUE_NUM, &max) != VMM_OK)
        return VMM_ERR_SYS;
    if (max <= fixed) {
        vmm_err("%s: the vhost-user back end %s has %llu queues, the device needs at least %u",
                vu->vd.name, vu->path, (unsigned long long)max, fixed + 1);
        return VMM_ERR_INVAL;
    }
    if (max > VIRTIO_MAX_QUEUES)
        max = VIRTIO_MAX_QUEUES;
    max -= fixed;
    if (want > max) {
        vmm_err("%s: %u queues requested, the vhost-user back end %s has %llu", vu->vd.name,
                want, vu->path, (unsigned long long)max);
        return VMM_ERR_INVAL;
    }
    if (!want)
        want = nr_vcpus < max ? nr_vcpus : (unsigned)max;
    vu->vd.nr_queues = fixed + want;
    return VMM_OK;
}

static int read_config(struct vhost_user *vu, void *config, unsigned len)
{
    uint32_t size = (uint32_t)offsetof(struct vhost_user_config, data) + len;
    struct vhost_user_msg m = {
        .hdr    = { .request = VHOST_USER_GET_CONFIG, .size = size },
        .config = { .size = len },
    };

    /* 后端给不出这么长的配置空间时回一个空的 payload */
    if (get(vu, &m, size) != VMM_OK)
        return VMM_ERR_SYS;
    memcpy(config, m.config.data, len);
    return VMM_OK;
}

/* 每个 RAM slot 一项。文件偏移等于 HVA 相对最低一段的偏移（memory.h 的 ram_fd），
 * 于是每一项都用同一个 fd、各自的偏移 */
static int share_memory(struct vhost_user *vu, struct vmm_vm *vm)
{
    const struct vmm_mem_slot *s = mem_next_ram_slot(vm, 0);
    const uint8_t *base = s ? s->hva : NULL;
    struct vhost_user_msg m = { .hdr.request = VHOST_USER_SET_MEM_TABLE };

    for (; s; s = mem_next_ram_slot(vm, s->gpa + s->size)) {
        if (m.nr_fds == VHOST_USER_MAX_REGIONS) {
            vmm_err("%s: guest RAM has more than %u regions", vu->vd.name,
                    VHOST_USER_MAX_REGIONS);
            return VMM_ERR_INVAL;
        }
        m.memory.region[m.nr_fds] = (struct vhost_user_region){
            .gpa         = s->gpa,
            .size        = s->size,
            .user_addr   = (uintptr_t)s->hva,
            .mmap_offset = (uint64_t)((const uint8_t *)s->hva - base),
        };
        m.fds[m.nr_fds++] = vm->mem.ram_fd;
    }
    m.memory.nr = m.nr_fds;
    m.hdr.size = (uint32_t)(offsetof(struct vhost_user_memory, region) +
                            m.nr_fds * sizeof(m.memory.region[0]));
    return set(vu, &m);
}

static int ring_init(struct vhost_user *vu, unsigned qi, struct event_loop *loop)
{
    struct vhost_user_ring *r = &vu->ring[qi];
    int ret;

    r->call = (struct vhost_call){ .vd = &vu->vd, .qi = qi, .set_call = ring_set_call };
    r->err_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (r->err_fd < 0) {
        vmm_err("%s: eventfd failed: %s", vu->vd.name, strerror(errno));
        return VMM_ERR_SYS;
    }
    ret = evl_add(loop, r->err_fd, EPOLLIN, ring_err_event, r);
    return ret != VMM_OK ? ret : vhost_call_init(&r->call, loop);
}

/* 后端进程的 pid 只用于日志。它是调 listen 的进程，后端由别人代为监听时不准 */
static pid_t peer_pid(int sock)
{
    struct ucred cred;
    socklen_t len = sizeof(cred);

    return getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 ? cred.pid : 0;
}

int vhost_user_init(struct vhost_user *vu, int sock, const char *path,
                    const struct vhost_user_class *cls, unsigned nr_queues, void *config,
                    const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    struct timeval tick = { .tv_sec = SLOW_WARN_S };
    struct virtio_dev *vd = &vu->vd;
    unsigned qi;
    int r;

    vu->path = strdup(path);
    if (!vu->path)
        return VMM_ERR_NOMEM;
    vu->sock       = sock;
    vu->pid        = peer_pid(sock);
    vd->name       = name;
    vd->device_id  = cls->device_id;
    vd->ops        = &vu_ops;
    vd->offloaded  = true;
    vd->queue_size = cls->queue_size;
    vd->config     = config;
    vd->config_len = cls->config_len;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick)) != 0) {
        vmm_err("%s: setsockopt(SO_RCVTIMEO) failed: %s", name, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = negotiate(vu, cls);
    if (r == VMM_OK)
        r = choose_queues(vu, cls->fixed_queues, nr_queues, (unsigned)vm->nr_vcpus);
    if (r == VMM_OK && cls->backend_config)
        r = read_config(vu, config, cls->config_len);
    if (r == VMM_OK)
        r = share_memory(vu, vm);
    for (qi = 0; qi < vd->nr_queues && r == VMM_OK; qi++)
        r = ring_init(vu, qi, loop);
    if (r == VMM_OK)
        r = evl_add(loop, sock, EPOLLRDHUP, sock_event, vu);
    if (r != VMM_OK)
        return r;
    vd->dev_features = vu->features & (cls->features | VHOST_RING_FEATURES);
    vmm_info("%s: vhost-user back end %s (pid %d), features 0x%llx (offered 0x%llx), "
             "%u queues of %u", name, path, (int)vu->pid, (unsigned long long)vu->features,
             (unsigned long long)vd->dev_features, vd->nr_queues, vd->queue_size);
    return VMM_OK;
}

static int connect_to(const char *path, const char *name)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int sock;

    if (!path[0] || strlen(path) >= sizeof(sa.sun_path)) {
        vmm_err("%s: the vhost-user socket path must be 1 to %zu bytes", name,
                sizeof(sa.sun_path) - 1);
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1);
    sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        vmm_err("%s: socket: %s", name, strerror(errno));
        return -1;
    }
    if (connect(sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vmm_err("%s: cannot connect to the vhost-user back end %s: %s (start the back end "
                "first, the VMM is the client)", name, path, strerror(errno));
        close(sock);
        return -1;
    }
    return sock;
}

int vhost_user_open(struct vhost_user *vu, const char *path, const struct vhost_user_class *cls,
                    unsigned nr_queues, void *config, const char *name, struct vmm_vm *vm,
                    struct event_loop *loop)
{
    int sock, r;

    if (vm->mem.ram_fd < 0) {
        vmm_err("%s: a vhost-user device needs guest RAM in shared memory (--mem-backend "
                "memfd): the back-end process maps guest RAM through its fd", name);
        return VMM_ERR_INVAL;
    }
    sock = connect_to(path, name);
    if (sock < 0)
        return VMM_ERR_SYS;
    r = vhost_user_init(vu, sock, path, cls, nr_queues, config, name, vm, loop);
    if (r != VMM_OK)
        close(sock);
    return r;
}
