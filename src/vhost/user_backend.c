/* src/vhost/user_backend.c — vhost-user 的 back end，设计见
 * include/vhost/user_backend.h */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/virtio_config.h>

#include "io_lock.h"
#include "io/event_loop.h"
#include "vhost/user_backend.h"
#include "vhost/user_msg.h"

#define BIT(n) (1ULL << (n))

#define PROTOCOL_FEATURES (BIT(VHOST_USER_PROTOCOL_F_MQ) |                            \
                           BIT(VHOST_USER_PROTOCOL_F_REPLY_ACK) |                     \
                           BIT(VHOST_USER_PROTOCOL_F_CONFIG))

/* ------------------------------------------------------------------ */
/* 内存表                                                              */
/* ------------------------------------------------------------------ */

struct vub_memory {
    struct vub_memory *older;
    unsigned           nr;
    struct {
        struct vhost_user_region r;
        uint8_t                 *base;     /* 文件偏移 0 */
    } map[VHOST_USER_MAX_REGIONS];
};

static void memory_free(struct vub_memory *t)
{
    while (t) {
        struct vub_memory *older = t->older;
        unsigned i;

        for (i = 0; i < t->nr; i++)
            munmap(t->map[i].base, t->map[i].r.mmap_offset + t->map[i].r.size);
        free(t);
        t = older;
    }
}

static bool any_running(const struct vhost_user_backend *b)
{
    unsigned i;

    for (i = 0; i < b->vd->nr_queues; i++)
        if (b->vd->queues[i].enabled)
            return true;
    return false;
}

/* 没有环在运行时，旧表的映射就没有人用了 */
static void memory_trim(struct vhost_user_backend *b)
{
    if (b->mem && !any_running(b)) {
        memory_free(b->mem->older);
        b->mem->older = NULL;
    }
}

/* 从偏移 0 起映射，不从 mmap_offset：文件可能是大页的，那时偏移和长度都要按大页
 * 对齐，而一段内存的起点不一定对齐。多映射的部分只占地址空间 */
static int map_region(struct vub_memory *t, const struct vhost_user_region *r, int fd)
{
    struct stat st;
    uint64_t end;
    void *p;

    if (r->size == 0 || r->gpa + r->size < r->gpa || r->user_addr + r->size < r->user_addr ||
        __builtin_add_overflow(r->mmap_offset, r->size, &end) ||
        fstat(fd, &st) != 0 || end > (uint64_t)st.st_size) {
        vmm_err("vhost-user: bad memory region: gpa 0x%llx size 0x%llx file offset 0x%llx",
                (unsigned long long)r->gpa, (unsigned long long)r->size,
                (unsigned long long)r->mmap_offset);
        return VMM_ERR_INVAL;
    }
    p = mmap(NULL, end, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (p == MAP_FAILED) {
        vmm_err("vhost-user: mmap of a memory region of 0x%llx bytes failed: %s",
                (unsigned long long)end, strerror(errno));
        return VMM_ERR_SYS;
    }
    t->map[t->nr].r = *r;
    t->map[t->nr++].base = p;
    return VMM_OK;
}

static int set_mem_table(struct vhost_user_backend *b, const struct vhost_user_msg *m)
{
    struct vub_memory *t;
    unsigned i;
    int r = VMM_OK;

    if (m->memory.nr == 0 || m->memory.nr > VHOST_USER_MAX_REGIONS ||
        m->memory.nr != m->nr_fds) {
        vmm_err("vhost-user: memory table of %u regions with %u fds", m->memory.nr, m->nr_fds);
        return VMM_ERR_INVAL;
    }
    t = calloc(1, sizeof(*t));
    if (!t)
        return VMM_ERR_NOMEM;
    for (i = 0; i < m->nr_fds && r == VMM_OK; i++)
        r = map_region(t, &m->memory.region[i], m->fds[i]);
    if (r != VMM_OK) {
        memory_free(t);
        return r;
    }
    t->older = b->mem;
    b->mem = t;
    memory_trim(b);
    vmm_dbg("vhost-user: memory table of %u regions", t->nr);
    return VMM_OK;
}

/* struct vq_mem 的 map：guest 给的 GPA 只能落在内存表的一段里 */
static int map_gpa(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    const struct vub_memory *t = ((struct vhost_user_backend *)opaque)->mem;
    unsigned i;

    for (i = 0; t && i < t->nr; i++) {
        const struct vhost_user_region *r = &t->map[i].r;

        if (gpa >= r->gpa && gpa - r->gpa < r->size && len <= r->size - (gpa - r->gpa)) {
            *hva = t->map[i].base + r->mmap_offset + (gpa - r->gpa);
            return 0;
        }
    }
    return -1;
}

static bool user_to_gpa(const struct vhost_user_backend *b, uint64_t addr, uint64_t *gpa)
{
    const struct vub_memory *t = b->mem;
    unsigned i;

    for (i = 0; t && i < t->nr; i++) {
        const struct vhost_user_region *r = &t->map[i].r;

        if (addr >= r->user_addr && addr - r->user_addr < r->size) {
            *gpa = r->gpa + (addr - r->user_addr);
            return true;
        }
    }
    vmm_err("vhost-user: ring address 0x%llx is not in the memory table",
            (unsigned long long)addr);
    return false;
}

/* ------------------------------------------------------------------ */
/* 作为 transport 给 virtio 层提供的服务                               */
/* ------------------------------------------------------------------ */

static struct vhost_user_backend *to_backend(const struct virtio_dev *vd)
{
    return vd->transport_data;
}

static void signal_fd(int fd)
{
    static const uint64_t one = 1;

    /* 计数到上限时写返回 EAGAIN，对方本来就会被唤醒 */
    if (fd >= 0 && write(fd, &one, sizeof(one)) != sizeof(one) && errno != EAGAIN)
        vmm_err("vhost-user: write(eventfd) failed: %s", strerror(errno));
}

static void vub_notify_queue(struct virtio_dev *vd, unsigned qi)
{
    signal_fd(to_backend(vd)->ring[qi].call_fd);
}

/* 设备要求复位时停下的是整个设备，每个环都不再有请求完成，所以每个环都报错：
 * 只报坏掉的那个，等着别的环做完在途请求的 front end 会一直等下去。
 *
 * 别的配置变更没有对应的协议消息可发，需要它的设备不能用这个 transport：front
 * end 要另外协商一条反方向的通道（BACKEND_REQ）才收得到 */
static void vub_notify_config(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; (vd->status & VIRTIO_CONFIG_S_NEEDS_RESET) && qi < vd->nr_queues; qi++)
        signal_fd(to_backend(vd)->ring[qi].err_fd);
}

static bool vub_dma_enabled(struct virtio_dev *vd)
{
    (void)vd;
    return true;
}

static void vub_reset(struct virtio_dev *vd)
{
    (void)vd;
}

static const struct virtio_transport_ops vub_transport = {
    .notify_queue  = vub_notify_queue,
    .notify_config = vub_notify_config,
    .dma_enabled   = vub_dma_enabled,
    .reset         = vub_reset,
};

/* ------------------------------------------------------------------ */
/* 环                                                                  */
/* ------------------------------------------------------------------ */

static void on_kick(void *opaque, int fd, uint32_t events)
{
    struct vub_ring *r = opaque;
    struct vhost_user_backend *b = r->b;
    uint64_t n;

    (void)events;
    if (read(fd, &n, sizeof(n)) != sizeof(n)) {
        if (errno != EAGAIN)
            vmm_err("vhost-user: read(eventfd) failed: %s", strerror(errno));
        return;
    }
    pthread_mutex_lock(&b->vm.io_lock);
    virtio_kick(b->vd, (unsigned)(r - b->ring));
    pthread_mutex_unlock(&b->vm.io_lock);
}

/* 换掉 *slot 里的 fd；fd 可以是 -1 */
static void replace_fd(int *slot, int fd)
{
    if (*slot >= 0)
        close(*slot);
    *slot = fd;
}

static void drop_kick(struct vub_ring *r)
{
    if (r->kick_fd >= 0)
        evl_del(r->b->loop, r->kick_fd);
    replace_fd(&r->kick_fd, -1);
}

/* 环启动并且启用了才处理它；停止由 GET_VRING_BASE 单独做 */
static int ring_update(struct vhost_user_backend *b, unsigned qi)
{
    struct vub_ring *r = &b->ring[qi];
    struct virtio_queue *q = &b->vd->queues[qi];

    if (r->kick_fd < 0)
        return VMM_OK;
    /* 禁用期间的 kick 留在 eventfd 里，重新启用时补上 */
    evl_mod(b->loop, r->kick_fd, r->enabled ? EPOLLIN : 0);
    if (!r->enabled)
        return VMM_OK;
    if (!q->enabled) {
        virtio_queue_enable(b->vd, qi);
        if (!q->enabled) {
            vmm_err("vhost-user: ring %u cannot start (size %u, desc 0x%llx avail 0x%llx "
                    "used 0x%llx)", qi, q->size,
                    (unsigned long long)q->addr[VIRTIO_RING_DESC],
                    (unsigned long long)q->addr[VIRTIO_RING_DRIVER],
                    (unsigned long long)q->addr[VIRTIO_RING_DEVICE]);
            return VMM_ERR_INVAL;
        }
        vmm_dbg("vhost-user: ring %u running, size %u", qi, q->size);
    }
    /* 启动之前驱动可能已经放了请求 */
    virtio_kick(b->vd, qi);
    return VMM_OK;
}

static int set_vring_num(struct vhost_user_backend *b, unsigned qi, uint32_t num)
{
    if (num <= UINT16_MAX)
        virtio_queue_set_size(b->vd, qi, (uint16_t)num);
    if (b->vd->queues[qi].size == num)
        return VMM_OK;
    vmm_err("vhost-user: ring %u: size %u is not supported (a power of 2 up to %u)", qi, num,
            b->vd->queues[qi].max_size);
    return VMM_ERR_INVAL;
}

static int set_vring_addr(struct vhost_user_backend *b, const struct vhost_vring_addr *a)
{
    const uint64_t user[3] = {
        [VIRTIO_RING_DESC]   = a->desc_user_addr,
        [VIRTIO_RING_DRIVER] = a->avail_user_addr,
        [VIRTIO_RING_DEVICE] = a->used_user_addr,
    };
    uint64_t gpa;
    unsigned p;

    for (p = 0; p < 3; p++) {
        if (!user_to_gpa(b, user[p], &gpa))
            return VMM_ERR_INVAL;
        virtio_queue_set_addr(b->vd, a->index, (enum virtio_ring_part)p, false, (uint32_t)gpa);
        virtio_queue_set_addr(b->vd, a->index, (enum virtio_ring_part)p, true,
                              (uint32_t)(gpa >> 32));
    }
    return VMM_OK;
}

static int set_vring_base(unsigned qi, uint32_t base)
{
    if (base == 0)
        return VMM_OK;
    vmm_err("vhost-user: ring %u: starting at index %u is not supported, only a ring that was "
            "just reset (index 0)", qi, base);
    return VMM_ERR_UNSUPPORTED;
}

/* 取走消息带来的 fd，没带时为 -1。设成非阻塞：本线程还要处理别的环，不能停在
 * 一个 eventfd 上 */
static int take_fd(struct vhost_user_msg *m)
{
    int fd;

    if ((m->u64 & VHOST_USER_VRING_NOFD) || m->nr_fds != 1)
        return -1;
    fd = m->fds[--m->nr_fds];
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

static int set_vring_kick(struct vhost_user_backend *b, unsigned qi, struct vhost_user_msg *m)
{
    struct vub_ring *r = &b->ring[qi];
    int fd = take_fd(m);

    if (fd < 0) {
        vmm_err("vhost-user: ring %u: a kick eventfd is required, polling the ring is not "
                "supported", qi);
        return VMM_ERR_UNSUPPORTED;
    }
    drop_kick(r);
    if (evl_add(b->loop, fd, 0, on_kick, r) != VMM_OK) {
        close(fd);
        return VMM_ERR_SYS;
    }
    r->kick_fd = fd;
    return ring_update(b, qi);
}

static void get_vring_base(struct vhost_user_backend *b, unsigned qi, struct vhost_user_msg *m)
{
    struct virtio_queue *q = &b->vd->queues[qi];

    m->state.num = q->enabled ? vq_split_next_avail(&q->vq) : 0;
    virtio_queue_disable(b->vd, qi);
    drop_kick(&b->ring[qi]);
    replace_fd(&b->ring[qi].call_fd, -1);
    memory_trim(b);
    vmm_dbg("vhost-user: ring %u stopped at index %u", qi, m->state.num);
}

/* ------------------------------------------------------------------ */
/* 消息                                                                */
/* ------------------------------------------------------------------ */

static int set_features(struct vhost_user_backend *b, uint64_t f)
{
    struct virtio_dev *vd = b->vd;
    uint64_t dev = f & ~BIT(VHOST_USER_F_PROTOCOL_FEATURES);
    unsigned qi;

    if (any_running(b)) {
        if (f == b->features)
            return VMM_OK;
        vmm_err("vhost-user: features cannot change while a ring is running");
        return VMM_ERR_INVAL;
    }
    virtio_reset(vd);
    virtio_set_driver_features(vd, 0, (uint32_t)dev);
    virtio_set_driver_features(vd, 1, (uint32_t)(dev >> 32));
    virtio_set_status(vd, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                          VIRTIO_CONFIG_S_FEATURES_OK);
    if (!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK))
        return VMM_ERR_INVAL;       /* 原因已由 virtio 层记下 */
    virtio_set_status(vd, vd->status | VIRTIO_CONFIG_S_DRIVER_OK);
    b->features = f;
    /* 没有确认 PROTOCOL_FEATURES 的 front end 不发 SET_VRING_ENABLE */
    if (!(f & BIT(VHOST_USER_F_PROTOCOL_FEATURES)))
        for (qi = 0; qi < vd->nr_queues; qi++)
            b->ring[qi].enabled = true;
    return VMM_OK;
}

static void get_config(struct vhost_user_backend *b, struct vhost_user_msg *m)
{
    struct vhost_user_config *c = &m->config;

    /* 协议用空的 payload 表示这一段给不出来 */
    if (c->offset > VHOST_USER_MAX_CONFIG || c->size > VHOST_USER_MAX_CONFIG - c->offset) {
        m->hdr.size = 0;
        return;
    }
    /* 超出设备配置空间的部分是 0：front end 的头文件可能比这里的新 */
    virtio_config_read(b->vd, c->offset, c->size, c->data);
    m->hdr.size = (uint32_t)offsetof(struct vhost_user_config, data) + c->size;
}

/* 收到的 payload 必须正好是这个请求的长度，否则后面会用到对方没给的字段 */
static bool payload_ok(const struct vhost_user_msg *m)
{
    switch (m->hdr.request) {
    case VHOST_USER_GET_FEATURES:
    case VHOST_USER_GET_PROTOCOL_FEATURES:
    case VHOST_USER_GET_QUEUE_NUM:
    case VHOST_USER_SET_OWNER:
        return m->hdr.size == 0;
    case VHOST_USER_SET_VRING_NUM:
    case VHOST_USER_SET_VRING_BASE:
    case VHOST_USER_GET_VRING_BASE:
    case VHOST_USER_SET_VRING_ENABLE:
        return m->hdr.size == sizeof(m->state);
    case VHOST_USER_SET_VRING_ADDR:
        return m->hdr.size == sizeof(m->addr);
    case VHOST_USER_SET_MEM_TABLE:
        return m->memory.nr <= VHOST_USER_MAX_REGIONS &&
               m->hdr.size == offsetof(struct vhost_user_memory, region) +
                              m->memory.nr * sizeof(m->memory.region[0]);
    case VHOST_USER_GET_CONFIG:
        return m->hdr.size >= offsetof(struct vhost_user_config, data);
    case VHOST_USER_SET_FEATURES:
    case VHOST_USER_SET_PROTOCOL_FEATURES:
    case VHOST_USER_SET_VRING_KICK:
    case VHOST_USER_SET_VRING_CALL:
    case VHOST_USER_SET_VRING_ERR:
        return m->hdr.size == sizeof(m->u64);
    }
    /* 不认识的请求，由 handle 报告 */
    return true;
}

/* 涉及一个环的请求 */
static int handle_vring(struct vhost_user_backend *b, struct vhost_user_msg *m)
{
    uint32_t req = m->hdr.request;
    bool has_fd = req == VHOST_USER_SET_VRING_KICK || req == VHOST_USER_SET_VRING_CALL ||
                  req == VHOST_USER_SET_VRING_ERR;
    /* state 和 addr 的第一个字段都是环号 */
    unsigned qi = has_fd ? (unsigned)(m->u64 & VHOST_USER_VRING_INDEX) : m->state.index;

    if (qi >= b->vd->nr_queues) {
        vmm_err("vhost-user: %s for ring %u, there are %u", vhost_user_request_str(req), qi,
                b->vd->nr_queues);
        return VMM_ERR_INVAL;
    }
    switch (req) {
    case VHOST_USER_SET_VRING_NUM:  return set_vring_num(b, qi, m->state.num);
    case VHOST_USER_SET_VRING_BASE: return set_vring_base(qi, m->state.num);
    case VHOST_USER_SET_VRING_ADDR: return set_vring_addr(b, &m->addr);
    case VHOST_USER_SET_VRING_KICK: return set_vring_kick(b, qi, m);
    case VHOST_USER_SET_VRING_CALL:
        replace_fd(&b->ring[qi].call_fd, take_fd(m));
        return VMM_OK;
    case VHOST_USER_SET_VRING_ERR:
        replace_fd(&b->ring[qi].err_fd, take_fd(m));
        return VMM_OK;
    case VHOST_USER_SET_VRING_ENABLE:
        b->ring[qi].enabled = m->state.num;
        return ring_update(b, qi);
    case VHOST_USER_GET_VRING_BASE:
        get_vring_base(b, qi, m);
        return VMM_OK;
    }
    return VMM_ERR_UNSUPPORTED;
}

static bool is_get(uint32_t req)
{
    return req == VHOST_USER_GET_FEATURES || req == VHOST_USER_GET_PROTOCOL_FEATURES ||
           req == VHOST_USER_GET_QUEUE_NUM || req == VHOST_USER_GET_CONFIG ||
           req == VHOST_USER_GET_VRING_BASE;
}

/* 处理一条消息；GET_* 的回答写回 *m（payload 和 hdr.size） */
static int handle(struct vhost_user_backend *b, struct vhost_user_msg *m)
{
    struct virtio_dev *vd = b->vd;

    switch (m->hdr.request) {
    case VHOST_USER_GET_FEATURES:
        m->u64 = (uint64_t)virtio_get_device_features(vd, 1) << 32 |
                 virtio_get_device_features(vd, 0) | BIT(VHOST_USER_F_PROTOCOL_FEATURES);
        m->hdr.size = sizeof(m->u64);
        return VMM_OK;
    case VHOST_USER_GET_PROTOCOL_FEATURES:
        m->u64 = PROTOCOL_FEATURES;
        m->hdr.size = sizeof(m->u64);
        return VMM_OK;
    case VHOST_USER_GET_QUEUE_NUM:
        m->u64 = vd->nr_queues;
        m->hdr.size = sizeof(m->u64);
        return VMM_OK;
    case VHOST_USER_GET_CONFIG:
        get_config(b, m);
        return VMM_OK;
    case VHOST_USER_SET_OWNER:
        return VMM_OK;
    case VHOST_USER_SET_FEATURES:
        return set_features(b, m->u64);
    case VHOST_USER_SET_PROTOCOL_FEATURES:
        if (m->u64 & ~PROTOCOL_FEATURES) {
            vmm_err("vhost-user: protocol features 0x%llx were not offered",
                    (unsigned long long)(m->u64 & ~PROTOCOL_FEATURES));
            return VMM_ERR_INVAL;
        }
        b->protocol = m->u64;
        return VMM_OK;
    case VHOST_USER_SET_MEM_TABLE:
        return set_mem_table(b, m);
    case VHOST_USER_SET_VRING_NUM:
    case VHOST_USER_SET_VRING_ADDR:
    case VHOST_USER_SET_VRING_BASE:
    case VHOST_USER_GET_VRING_BASE:
    case VHOST_USER_SET_VRING_KICK:
    case VHOST_USER_SET_VRING_CALL:
    case VHOST_USER_SET_VRING_ERR:
    case VHOST_USER_SET_VRING_ENABLE:
        return handle_vring(b, m);
    }
    vmm_err("vhost-user: request %u is not supported", m->hdr.request);
    return VMM_ERR_UNSUPPORTED;
}

static void finish(struct vhost_user_backend *b, int result)
{
    evl_del(b->loop, b->sock);
    b->result = result;
    sem_post(&b->done);
}

static void on_message(void *opaque, int fd, uint32_t events)
{
    struct vhost_user_backend *b = opaque;
    struct vhost_user_msg m;
    uint32_t req;
    bool ack;
    int r;

    (void)events;
    r = vhost_user_recv(fd, &m, NULL, NULL);
    if (r != VMM_OK) {
        if (r != VMM_ERR_EXIT)
            vmm_err("vhost-user: cannot read a message: %s",
                    r == VMM_ERR_SYS ? strerror(errno) : "malformed header");
        finish(b, r == VMM_ERR_EXIT ? VMM_OK : r);
        return;
    }
    req = m.hdr.request;
    ack = (m.hdr.flags & VHOST_USER_NEED_REPLY) &&
          (b->protocol & BIT(VHOST_USER_PROTOCOL_F_REPLY_ACK));
    if (payload_ok(&m)) {
        pthread_mutex_lock(&b->vm.io_lock);
        r = handle(b, &m);
        pthread_mutex_unlock(&b->vm.io_lock);
    } else {
        vmm_err("vhost-user: %s (%u) with a payload of %u bytes", vhost_user_request_str(req),
                req, m.hdr.size);
        r = VMM_ERR_INVAL;
    }
    /* 剩下的都是没用上的 fd；回复不带 fd */
    vhost_user_close_fds(&m);
    if (r == VMM_OK && is_get(req)) {
        m.hdr.flags = VHOST_USER_REPLY;
        r = vhost_user_send(fd, &m);
    } else if (ack && !is_get(req)) {
        m.hdr.flags = VHOST_USER_REPLY;
        m.hdr.size = sizeof(m.u64);
        m.u64 = r != VMM_OK;
        r = vhost_user_send(fd, &m);
    }
    if (r != VMM_OK)
        finish(b, r == VMM_ERR_EXIT ? VMM_OK : r);
}

/* ------------------------------------------------------------------ */

int vhost_user_backend_init(struct vhost_user_backend *b, struct virtio_dev *vd, int sock,
                            struct event_loop *loop)
{
    unsigned qi;
    int r;

    b->vd   = vd;
    b->loop = loop;
    b->sock = sock;
    io_lock_init(&b->vm);
    sem_init(&b->done, 0, 0);
    for (qi = 0; qi < VIRTIO_MAX_QUEUES; qi++)
        b->ring[qi] = (struct vub_ring){ .b = b, .kick_fd = -1, .call_fd = -1, .err_fd = -1 };
    vd->transport      = &vub_transport;
    vd->transport_data = b;
    vd->mem            = (struct vq_mem){ .map = map_gpa, .opaque = b };
    r = virtio_init(vd, &b->vm, loop);
    return r != VMM_OK ? r : evl_add(loop, sock, EPOLLIN, on_message, b);
}

int vhost_user_backend_wait(struct vhost_user_backend *b)
{
    while (sem_wait(&b->done) != 0 && errno == EINTR)
        ;
    return b->result;
}

void vhost_user_backend_close(struct vhost_user_backend *b)
{
    unsigned qi;

    virtio_reset(b->vd);
    for (qi = 0; qi < VIRTIO_MAX_QUEUES; qi++) {
        replace_fd(&b->ring[qi].kick_fd, -1);
        replace_fd(&b->ring[qi].call_fd, -1);
        replace_fd(&b->ring[qi].err_fd, -1);
    }
    memory_free(b->mem);
    b->mem = NULL;
}
