/* tests/unit/vhost_net_test.c — 收发队列交给 vhost-net 的网卡
 *
 * 链接真实的 vhost/net.c、vhost/vhost.c、virtio/net.c 和 virtio.c。ioctl 由本
 * 文件提供，网络后端是替身，两边的动作按发生的次序记进同一份日志，次序就是
 * 判据：什么时候停接收、什么时候动 TAP。
 *
 * 记法：BE0.1:+ 是实例 0 的 vring 1（发送）设上 TAP，BE0.1:- 是停下；TAPQ:n、
 * OFFLOAD:n、DRAIN、FILTER:... 是对 TAP 的操作。
 *
 * 判据来源：
 *   - vhost 的调用要求：linux drivers/vhost/net.c 和 vhost.c。SET_OWNER 在先；
 *     vring 的 NUM、BASE 在设了后端时返回 EBUSY；后端设成 -1 返回之后内核不再
 *     访问环。
 *   - OASIS VirtIO 1.4 的 Network Device：Multiqueue RSS/VQ_PAIRS_SET 命令归还
 *     之后不能再往多出来的接收队列放包；没有协商 VIRTIO_NET_F_MQ 时控制队列是
 *     2 号；Setting MAC Address Filtering。
 *
 * 最后一组用例用真的 /dev/vhost-net 和自己 net namespace 里的 TAP，验证替身
 * 证明不了的事：内核真的按交出去的地址收发，环坏了真的会写 VRING_ERR。打不开
 * /dev/vhost-net 或建不了 namespace 时打印 SKIP。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "lock.h"
#include "memory.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "vhost/net.h"
#include "vhost/user_net.h"
#include "vhost/vdpa.h"
#include "virtio/bind.h"
#include "virtio/net.h"
#include "harness.h"
#include "fake_mem.h"

#define F(b)     (1ULL << (b))
#define PAIRS    2
#define WAIT_MS  5000       /* 只兜“事件永远不来”，正常是毫秒级 */

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

/* 动作日志，项之间一个空格 */
static char g_log[4096];

static void __attribute__((format(printf, 1, 2))) act(const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    if (n && n + 1 < sizeof(g_log))
        g_log[n++] = ' ';
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
}

#define CHECK_LOG(want, what)                                                 \
    CHECK(!strcmp(g_log, (want)), "%s\n       got  \"%s\"\n       want \"%s\"", what, g_log, want)

/* ------------------------------------------------------------------ */
/* guest 内存和 transport                                              */
/* ------------------------------------------------------------------ */

#define RAM_SIZE 0x100000u
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));
static struct vmm_mem_slot g_slots[9] = {
    { .gpa = 0, .size = RAM_SIZE / 2, .hva = g_ram },
    { .gpa = RAM_SIZE / 2, .size = RAM_SIZE / 2, .hva = g_ram + RAM_SIZE / 2 },
};
static unsigned g_nr_slots = 2;

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

static unsigned g_notify[VIRTIO_MAX_QUEUES], g_notify_config;
static int g_irqfd = -1;            /* transport 给所有队列的 irqfd */
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; g_notify_config++; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static int  t_irqfd(struct virtio_dev *vd, unsigned qi) { (void)vd; (void)qi; return g_irqfd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .reset = t_reset, .queue_irqfd = t_irqfd,
};

/* --device 胶水引用的符号，本测试不经过胶水 */
int  virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx)
{ (void)b; (void)vd; (void)ctx; abort(); }
void virtio_bind_reset(struct virtio_bind *b) { (void)b; abort(); }
int  virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                          const struct opts *o)
{ (void)b; (void)kind; (void)name; (void)o; abort(); }
int  vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id,
                   const char *name, struct vmm_vm *vm, struct event_loop *loop)
{ (void)v; (void)path; (void)device_id; (void)name; (void)vm; (void)loop; abort(); }

/* ------------------------------------------------------------------ */
/* 事件循环                                                            */
/* ------------------------------------------------------------------ */

static struct { int fd; uint32_t events; evl_handler_fn fn; void *opaque; } g_evl[64];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].events = events;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

static uint32_t *evl_events(int fd)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            return &g_evl[i].events;
    printf("fd %d is not registered\n", fd);
    exit(2);
}

int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop;
    *evl_events(fd) = events;
    return VMM_OK;
}

/* 登记了事件的 fd 各派发一次，直到没有就绪的；第一轮最多等 ms 毫秒 */
static void io_run(int ms)
{
    struct pollfd p[64];
    unsigned i;

    for (;; ms = 0) {
        for (i = 0; i < g_nr_evl; i++)
            p[i] = (struct pollfd){ .fd = g_evl[i].events ? g_evl[i].fd : -1, .events = POLLIN };
        if (poll(p, g_nr_evl, ms) <= 0)
            return;
        for (i = 0; i < g_nr_evl; i++)
            if (p[i].revents)
                g_evl[i].fn(g_evl[i].opaque, g_evl[i].fd, EPOLLIN);
    }
}

/* ------------------------------------------------------------------ */
/* 网络后端替身                                                        */
/* ------------------------------------------------------------------ */

static bool g_setq_fail, g_offload_fail, g_drain_fail;
static unsigned long g_fail_req;    /* 这个请求在实例 g_fail_inst 上返回 EFAULT */
static unsigned g_fail_inst;
static bool g_no_resume;            /* TAP 失败之后 vhost 也不肯再接上 */

int netdev_set_queues(struct netdev *nd, unsigned n)
{
    (void)nd;
    act("TAPQ:%u", n);
    if (g_no_resume) {
        g_fail_req = VHOST_NET_SET_BACKEND;
        g_fail_inst = 1;
    }
    return g_setq_fail ? VMM_ERR_SYS : VMM_OK;
}

bool netdev_has_offload(const struct netdev *nd) { (void)nd; return true; }

int netdev_set_offload(struct netdev *nd, unsigned tun_flags)
{
    (void)nd;
    act("OFFLOAD:%x", tun_flags);
    return g_offload_fail ? VMM_ERR_SYS : VMM_OK;
}

int netdev_rx_drain(struct netdev *nd)
{
    (void)nd;
    act("DRAIN");
    return g_drain_fail ? VMM_ERR_SYS : VMM_OK;
}

/* 地址只记最后一个字节，广播是 ff */
int netdev_set_rx_filter(struct netdev *nd, bool allmulti, const uint8_t (*addrs)[6], unsigned n)
{
    char s[256] = "";
    unsigned i;

    (void)nd;
    for (i = 0; i < n; i++)
        snprintf(s + strlen(s), sizeof(s) - strlen(s), "%s%02x", i ? "," : "", addrs[i][5]);
    act("FILTER:%s%s", allmulti ? "allmulti/" : "", s);
    return VMM_OK;
}

/* 帧不经过本进程：下面两个被调用就是没交出去 */
int netdev_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt)
{ (void)nd; (void)qi; (void)iov; (void)iovcnt; CHECK(false, "a frame is sent by this process"); return 0; }
void netdev_send_end(struct netdev *nd, unsigned qi) { (void)nd; (void)qi; }
void netdev_rx_resume(struct netdev *nd, unsigned qi)
{ (void)nd; (void)qi; CHECK(false, "this process receives from the TAP"); }
void netdev_set_loops(struct netdev *nd, struct event_loop *const *loops, unsigned nr)
{
    (void)nd; (void)loops; (void)nr;
}
void netdev_set_frontend(struct netdev *nd, const struct netdev_frontend *fe, void *opaque)
{ (void)nd; (void)fe; (void)opaque; }
bool netdev_is_outside(const struct netdev *nd) { return nd->vhost; }
const char *netdev_vhost_user_path(const struct netdev *nd) { (void)nd; abort(); }
int vhost_user_net_open(struct vhost_user_net *u, const char *path, struct virtio_net *n,
                        struct vmm_vm *vm, struct event_loop *loop)
{
    (void)u; (void)path; (void)n; (void)vm; (void)loop;
    abort();
}
int netdev_rss_open(struct netdev *nd) { (void)nd; return VMM_OK; }
int netdev_set_rss(struct netdev *nd, const struct rss_config *cfg)
{ (void)nd; (void)cfg; return VMM_OK; }

/* ------------------------------------------------------------------ */
/* 假的 vhost-net                                                      */
/* ------------------------------------------------------------------ */

#define VHOST_FEATURES (F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_INDIRECT_DESC) |        \
                        F(VIRTIO_RING_F_EVENT_IDX) | F(VIRTIO_NET_F_MRG_RXBUF) |        \
                        F(VHOST_NET_F_VIRTIO_NET_HDR))

static bool g_real;             /* ioctl 直接交给内核 */
static struct inst {
    int      fd;
    bool     owned;
    uint64_t features;          /* SET_FEATURES 的值 */
    int      kick[2], call[2], err[2], backend[2];
    unsigned num[2], nr_call;
    struct vhost_vring_addr addr[2];
    uint32_t nregions;
    struct vhost_memory_region region[8];
} g_in[PAIRS];
static uint64_t g_vhost_features = VHOST_FEATURES;
static uint32_t g_max_regions = 8;  /* 内核的 max_mem_regions */

static int refuse(int err)
{
    act("REFUSED");
    errno = err;
    return -1;
}

static int fake_vring(struct inst *in, unsigned p, unsigned long req, void *arg)
{
    const struct vhost_vring_state *st = arg;
    const struct vhost_vring_file *f = arg;
    struct vhost_vring_state *base = arg;

    switch (req) {
    case VHOST_SET_VRING_NUM:
    case VHOST_SET_VRING_BASE:
        if (in->backend[st->index] >= 0)
            return refuse(EBUSY);
        if (req == VHOST_SET_VRING_NUM)
            in->num[st->index] = st->num;
        return 0;
    case VHOST_GET_VRING_BASE: base->num = 0; return 0;
    case VHOST_SET_VRING_ADDR:
        in->addr[((struct vhost_vring_addr *)arg)->index] = *(struct vhost_vring_addr *)arg;
        return 0;
    case VHOST_SET_VRING_KICK: in->kick[f->index] = f->fd; return 0;
    case VHOST_SET_VRING_ERR:  in->err[f->index] = f->fd; return 0;
    case VHOST_SET_VRING_CALL:
        in->call[f->index] = f->fd;
        in->nr_call++;
        return 0;
    case VHOST_NET_SET_BACKEND:
        in->backend[f->index] = f->fd;
        act("BE%u.%u:%c", p, f->index, f->fd < 0 ? '-' : '+');
        return 0;
    default:
        return refuse(ENOTTY);
    }
}

static int fake_vhost(unsigned p, unsigned long req, void *arg)
{
    struct inst *in = &g_in[p];

    if (req == g_fail_req && p == g_fail_inst) {
        errno = EFAULT;
        return -1;
    }
    if (req == VHOST_SET_OWNER) {
        in->owned = true;
        return 0;
    }
    if (!in->owned)
        return refuse(EPERM);
    switch (req) {
    case VHOST_GET_FEATURES: *(uint64_t *)arg = g_vhost_features; return 0;
    case VHOST_SET_FEATURES: in->features = *(uint64_t *)arg; return 0;
    case VHOST_SET_MEM_TABLE: {
        const struct vhost_memory *m = arg;

        if (m->nregions > g_max_regions) {
            errno = E2BIG;
            return -1;
        }
        in->nregions = m->nregions;
        memcpy(in->region, m->regions, m->nregions * sizeof(in->region[0]));
        return 0;
    }
    default:
        return fake_vring(in, p, req, arg);
    }
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    unsigned p;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (g_real)
        return (int)syscall(SYS_ioctl, fd, req, arg);
    for (p = 0; p < PAIRS; p++)
        if (g_in[p].fd == fd)
            return fake_vhost(p, req, arg);
    errno = ENOTTY;
    return -1;
}

/* ------------------------------------------------------------------ */
/* 驱动视角                                                            */
/* ------------------------------------------------------------------ */

#define QSZ          VIRTIO_NET_QUEUE_SIZE
#define RING(qi, p)  (0x4000u * (qi) + 0x1000u * (p) + 0x1000u)
#define BUF          0x40000u
#define HDR          12
#define F_BASE  (F(VIRTIO_NET_F_MAC) | F(VIRTIO_NET_F_STATUS) | F(VIRTIO_NET_F_MRG_RXBUF) |  \
                 F(VIRTIO_NET_F_CTRL_VQ) | F(VIRTIO_NET_F_CTRL_RX) |                         \
                 F(VIRTIO_NET_F_CTRL_MAC_ADDR) | F(VIRTIO_RING_F_EVENT_IDX))
#define F_OFFL  (F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_TSO4) |                   \
                 F(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS))
#define F_MQ    (F_BASE | F(VIRTIO_NET_F_MQ))

static const uint8_t MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };

static struct vmm_vm     g_vm;
static struct virtio_net g_n;
static struct vhost_net  g_vn;
static struct netdev    *g_nd;           /* 带 PAIRS 个队列 */
static unsigned          g_ctrlq;

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }

/* 新的一台设备，vhost 实例是 fds[0..pairs) */
static int device_on(unsigned pairs, const int *fds)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        close(g_evl[i].fd);
    g_nr_evl = 0;
    g_listeners = NULL;
    memset(&g_n, 0, sizeof(g_n));
    memset(&g_vn, 0, sizeof(g_vn));
    g_nd->nr_queues = pairs;
    g_nd->vhost = true;
    virtio_net_init(&g_n, "net", g_nd, MAC);
    g_n.vd.transport = &t_ops;
    g_n.vd.mem.map = map;
    if (vhost_net_init(&g_vn, &g_n.vd, g_nd, fds, &g_vm, NULL) != VMM_OK)
        return VMM_ERR_SYS;
    g_n.handler = &g_vn.h;
    return virtio_init(&g_n.vd, &g_vm, NULL);
}

static int device(unsigned pairs)
{
    int fds[PAIRS];
    unsigned p;

    for (p = 0; p < PAIRS; p++) {
        if (g_in[p].fd > 0)
            close(g_in[p].fd);
        memset(&g_in[p], 0, sizeof(g_in[p]));
        fds[p] = g_in[p].fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        g_in[p].backend[0] = g_in[p].backend[1] = -1;
        g_nd->q[p].fd = 1000 + (int)p;   /* TAP 队列的 fd，只比较数值 */
    }
    return device_on(pairs, fds);
}

/* 复位、协商、启用队列、DRIVER_OK。日志从复位之后开始 */
static void start(uint64_t features)
{
    struct virtio_dev *vd = &g_n.vd;
    bool mq = features & F(VIRTIO_NET_F_MQ);
    unsigned i, p, nq = mq ? 2 * g_n.max_pairs + 1 : 3;

    virtio_set_status(vd, 0);
    memset(g_ram, 0, sizeof(g_ram));
    memset(g_notify, 0, sizeof(g_notify));
    g_ctrlq = nq - 1;
    g_log[0] = 0;
    features |= F(VIRTIO_F_VERSION_1);
    virtio_set_status(vd, 3);
    virtio_set_driver_features(vd, 0, (uint32_t)features);
    virtio_set_driver_features(vd, 1, (uint32_t)(features >> 32));
    virtio_set_status(vd, 0xB);
    for (i = 0; i < nq; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, RING(i, p));
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
}

/* 在队列 qi 上放一个单描述符的 buffer（GPA addr），不 kick */
static void post(unsigned qi, uint64_t addr, uint32_t len, bool in)
{
    uint16_t *a = avail(qi), id = a[1] % QSZ;
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d = {
        addr, len, (uint16_t)(in ? VRING_DESC_F_WRITE : 0), 0,
    };

    memcpy(g_ram + RING(qi, 0) + 16u * id, &d, sizeof(d));
    a[2 + id] = id;
    __atomic_store_n(&a[1], (uint16_t)(a[1] + 1), __ATOMIC_SEQ_CST);
}

/* 控制命令：头和数据一个描述符，ack 一个。返回 ack */
static uint8_t ctrl(uint8_t cls, uint8_t cmd, const void *data, uint32_t len)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d[2] = {
        { BUF, 2 + len, VRING_DESC_F_NEXT, 1 }, { BUF + 0x1000, 1, VRING_DESC_F_WRITE, 0 },
    };
    uint16_t *a = avail(g_ctrlq);

    g_ram[BUF] = cls;
    g_ram[BUF + 1] = cmd;
    memcpy(g_ram + BUF + 2, data, len);
    g_ram[BUF + 0x1000] = 0xEE;
    memcpy(g_ram + RING(g_ctrlq, 0), d, sizeof(d));
    a[2 + a[1] % QSZ] = 0;
    a[1]++;
    g_log[0] = 0;
    virtio_kick(&g_n.vd, g_ctrlq);
    io_run(0);
    return g_ram[BUF + 0x1000];
}

static uint8_t pairs_set(uint16_t n)
{
    return ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET, &n, 2);
}

static void signal_fd(int fd)
{
    uint64_t one = 1;

    if (write(fd, &one, sizeof(one)) != sizeof(one))
        abort();
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_open(void)
{
    unsigned p, i;

    T_CASE("open: every instance gets an owner and one region per memory slot");
    CHECK_U64(device(2), VMM_OK, "init");
    for (p = 0; p < 2; p++) {
        CHECK(g_in[p].owned, "instance %u owned", p);
        CHECK_U64(g_in[p].nregions, 2, "instance %u regions", p);
        for (i = 0; i < 2; i++) {
            CHECK_U64(g_in[p].region[i].guest_phys_addr, g_slots[i].gpa, "GPA");
            CHECK_U64(g_in[p].region[i].memory_size, g_slots[i].size, "size");
            CHECK_U64(g_in[p].region[i].userspace_addr, (uintptr_t)g_slots[i].hva, "HVA");
        }
    }

    CHECK(g_shared_with && !strcmp(g_shared_with, "net"), "layout given to %s", g_shared_with);

    T_CASE("open: a vhost-net without a feature the guest is offered is refused");
    g_vhost_features = VHOST_FEATURES & ~F(VIRTIO_RING_F_EVENT_IDX);
    CHECK_U64(device(1), VMM_ERR_SYS, "init");
    CHECK(strstr(g_last_log, "lack"), "log: %s", g_last_log);
    g_vhost_features = VHOST_FEATURES;
}

/* 每个实例的内存表都是 "起点+长度 "，以 64 KiB 为单位 */
static void check_tables(const char *want, const char *what)
{
    char got[256];
    unsigned p, i, n;

    for (p = 0; p < 2; p++) {
        for (i = n = 0, got[0] = 0; i < g_in[p].nregions; i++) {
            const struct vhost_memory_region *r = &g_in[p].region[i];

            n += (unsigned)snprintf(got + n, sizeof(got) - n, "%llu+%llu ",
                                    r->guest_phys_addr >> 16, r->memory_size >> 16);
            CHECK_U64(r->userspace_addr, (uintptr_t)g_ram + r->guest_phys_addr, "HVA");
        }
        CHECK(!strcmp(got, want), "%s: instance %u has '%s', not '%s'", what, p, got, want);
    }
}

/* 前一半是 RAM，后一半是可以插拔的区域，块是 64 KiB */
static void case_hotplug(void)
{
    static const struct { unsigned gpa, len; } step[] = { { 0, 8 }, { 9, 1 }, { 11, 1 }, { 13, 2 } };
    unsigned i;

    T_CASE("memory that is plugged or unplugged later: every instance gets a new table");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    g_log[0] = 0;
    for (i = 0; i < 4; i++)
        g_ranges[i] = (struct mem_range){ .gpa = step[i].gpa << 16, .len = step[i].len << 16,
                                          .hva = g_ram + (step[i].gpa << 16) };
    g_nr_ranges = 4;
    CHECK_U64(fake_mem_changed(13 << 16, 2 << 16, 1 << 16, true), VMM_OK, "plugged");
    check_tables("0+8 9+1 11+1 13+2 ", "one region per range");
    g_nr_ranges = 2;
    CHECK_U64(fake_mem_changed(11 << 16, 4 << 16, 1 << 16, false), VMM_OK, "unplugged");
    check_tables("0+8 9+1 ", "what is gone is not in the table");
    CHECK_LOG("", "the queues keep running");

    T_CASE("more ranges than the kernel takes: one region for all of a slot, up to the last block");
    g_max_regions = 3;
    g_nr_ranges = 4;
    CHECK_U64(fake_mem_changed(13 << 16, 2 << 16, 1 << 16, true), VMM_OK, "plugged");
    check_tables("0+8 9+6 ", "the gaps are in it, the ends are not");
    g_nr_ranges = 3;
    CHECK_U64(fake_mem_changed(13 << 16, 2 << 16, 1 << 16, false), VMM_OK, "unplugged");
    check_tables("0+8 9+1 11+1 ", "exact again when it fits");

    T_CASE("a table that the kernel refuses refuses the memory");
    g_max_regions = 1;
    CHECK(fake_mem_changed(13 << 16, 2 << 16, 1 << 16, true) != VMM_OK, "still too many");
    CHECK(strstr(g_last_log, "VHOST_SET_MEM_TABLE"), "log: %s", g_last_log);
    g_max_regions = 8;
    g_fail_req = VHOST_SET_MEM_TABLE;
    g_fail_inst = 1;
    CHECK(fake_mem_changed(13 << 16, 2 << 16, 1 << 16, true) != VMM_OK, "the second instance fails");
    g_fail_req = 0;
    g_nr_ranges = 0;
}

static void check_queue(unsigned qi)
{
    const struct inst *in = &g_in[qi / 2];
    unsigned i = qi % 2;

    CHECK_U64(in->num[i], QSZ, "queue %u size", qi);
    CHECK_U64(in->addr[i].desc_user_addr, (uintptr_t)g_ram + RING(qi, 0), "queue %u desc", qi);
    CHECK_U64(in->addr[i].avail_user_addr, (uintptr_t)g_ram + RING(qi, 1), "queue %u avail", qi);
    CHECK_U64(in->addr[i].used_user_addr, (uintptr_t)g_ram + RING(qi, 2), "queue %u used", qi);
    CHECK_U64(in->kick[i], g_n.vd.queues[qi].kick_fd, "queue %u kick is the ioeventfd", qi);
    CHECK_U64(*evl_events(g_n.vd.queues[qi].kick_fd), 0, "the I/O thread leaves kick %u", qi);
}

static uint64_t eventfd_count(int fd)
{
    uint64_t n = 0;

    return read(fd, &n, sizeof(n)) == sizeof(n) ? n : 0;
}

/* guest 写了一次 kick，I/O 线程手里正好有这个 fd 的旧事件 */
static void late_event(int fd)
{
    static const uint64_t one = 1;
    unsigned i;

    eventfd_count(fd);
    CHECK(write(fd, &one, sizeof(one)) == sizeof(one), "kick");
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            g_evl[i].fn(g_evl[i].opaque, fd, EPOLLIN);
}

static void case_start_mq(void)
{
    unsigned qi, p;

    T_CASE("DRIVER_OK with MQ: all pairs are handed over, only pair 0 receives");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    CHECK_U64(g_n.vd.status, 0xF, "running");
    /* 帧先排空再开始接收：排在 TAP 里的帧是设备启动之前到的 */
    CHECK_LOG("OFFLOAD:0 DRAIN BE0.1:+ BE1.1:+ BE0.0:+", "drain, transmit on both, receive on the first");
    for (qi = 0; qi < 4; qi++)
        check_queue(qi);
    for (p = 0; p < 2; p++) {
        CHECK_U64(g_in[p].backend[1], 1000 + p, "instance %u uses TAP queue %u", p, p);
        /* 网络头由 TAP 提供：不能让 vhost 自己加（VHOST_NET_F_VIRTIO_NET_HDR） */
        CHECK_U64(g_in[p].features, F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_EVENT_IDX) |
                  F(VIRTIO_NET_F_MRG_RXBUF), "negotiated ring features only");
    }
    CHECK_U64(*evl_events(g_n.vd.queues[4].kick_fd), EPOLLIN, "the control queue stays here");

    /* 事件在交出去之前就从 epoll 里取出来了，处理它时队列已经不归这里。另一个进程用 epoll 等同
     * 一个 eventfd，醒来时重新看计数，是 0 就当作没有事 */
    T_CASE("a kick that this process reads after handing the queue over goes on to its new owner");
    late_event(g_n.vd.queues[1].kick_fd);
    CHECK_U64(eventfd_count(g_n.vd.queues[1].kick_fd), 1, "the kick is still there");

    T_CASE("reset: everything stops before the TAP changes, kicks come back");
    g_log[0] = 0;
    virtio_set_status(&g_n.vd, 0);
    CHECK_LOG("BE0.0:- BE0.1:- BE1.1:- FILTER: TAPQ:1", "stop, then reset the TAP");
    for (qi = 0; qi < 4; qi++) {
        CHECK_U64(g_in[qi / 2].kick[qi % 2], -1, "vhost lets go of kick %u", qi);
        CHECK_U64(*evl_events(g_n.vd.queues[qi].kick_fd), EPOLLIN, "kick %u polled again", qi);
    }
}

static void case_start_no_mq(void)
{
    T_CASE("DRIVER_OK without MQ: queue 2 is the control queue and stays in this process");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);                    /* 2 号这次是接收队列，下一次换主人 */
    start(F_BASE);
    CHECK_LOG("OFFLOAD:0 DRAIN BE0.1:+ BE0.0:+", "only the first pair");
    check_queue(0);
    check_queue(1);
    CHECK_U64(g_in[1].kick[0], -1, "instance 1 has no kick");
    {
        uint8_t on = 1;

        CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &on, 1), VIRTIO_NET_OK,
                  "a command on queue 2 is answered");
    }
}

static void case_pairs(void)
{
    T_CASE("VQ_PAIRS_SET: fewer pairs stop receiving before the TAP queue goes, more after");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "2 pairs");
    CHECK_LOG("TAPQ:2 BE1.0:+", "attach, then receive");
    CHECK_U64(pairs_set(1), VIRTIO_NET_OK, "1 pair");
    CHECK_LOG("BE1.0:- TAPQ:1", "stop, then detach; transmit keeps running");
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "2 pairs");
    g_setq_fail = true;
    CHECK_U64(pairs_set(1), VIRTIO_NET_ERR, "the TAP refuses");
    g_setq_fail = false;
    CHECK_LOG("BE1.0:- TAPQ:1 TAPQ:2 BE1.0:+", "receiving again on the old count");
}

static void case_offloads(void)
{
    uint64_t csum = F(VIRTIO_NET_F_GUEST_CSUM), both = csum | F(VIRTIO_NET_F_GUEST_TSO4);

    T_CASE("GUEST_OFFLOADS_SET: turning one off drains the TAP while receiving is stopped");
    CHECK_U64(device(1), VMM_OK, "init");
    start(F_BASE | F_OFFL);
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &csum, 8),
              VIRTIO_NET_OK, "TSO4 off");
    CHECK_LOG("BE0.0:- OFFLOAD:1 DRAIN BE0.0:+", "stop, set, drain, receive");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &both, 8),
              VIRTIO_NET_OK, "TSO4 on");
    CHECK_LOG("OFFLOAD:3", "queued frames already suit the wider setting");
    g_offload_fail = true;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &csum, 8),
              VIRTIO_NET_ERR, "the TAP refuses");
    g_offload_fail = false;
    CHECK_LOG("BE0.0:- OFFLOAD:1 BE0.0:+", "receiving again");

    T_CASE("GUEST_OFFLOADS_SET: with old frames still queued nothing is received until a reset");
    g_drain_fail = true;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &csum, 8),
              VIRTIO_NET_ERR, "the TAP cannot be drained");
    CHECK_LOG("BE0.0:- OFFLOAD:1 DRAIN", "stays stopped");
    CHECK_U64(g_n.vd.status, 0xF | VIRTIO_CONFIG_S_NEEDS_RESET, "the driver is told");
    virtio_set_status(&g_n.vd, 0);
    g_drain_fail = false;
    start(F_BASE | F_OFFL);
    CHECK_U64(g_n.vd.status, 0xF, "the device works again after the reset");
}

static void case_rx_lost(void)
{
    T_CASE("VQ_PAIRS_SET: a queue vhost does not let go of keeps receiving");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "two pairs");
    g_fail_req = VHOST_NET_SET_BACKEND;
    g_fail_inst = 1;
    CHECK_U64(pairs_set(1), VIRTIO_NET_ERR, "one pair");
    g_fail_req = 0;
    CHECK_U64(g_n.vd.status, 0xF, "nothing changed");

    T_CASE("VQ_PAIRS_SET: receiving that cannot be resumed after a failure needs a reset");
    g_setq_fail = g_no_resume = true;
    CHECK_U64(pairs_set(1), VIRTIO_NET_ERR, "the TAP refuses, then vhost does");
    g_setq_fail = g_no_resume = false;
    g_fail_req = 0;
    CHECK_U64(g_n.vd.status, 0xF | VIRTIO_CONFIG_S_NEEDS_RESET, "the driver is told");
}

static void case_filter(void)
{
    static const uint8_t mac2[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x99 };
    uint8_t t[4 + 12 + 4 + 6] = { 2, 0, 0, 0,  2, 0, 0, 0, 0, 0xA1,  2, 0, 0, 0, 0, 0xA2,
                                  1, 0, 0, 0,  1, 0, 0x5e, 0, 0, 0xB1 };
    static uint8_t many[4 + 4 + 6 * (VIRTIO_NET_MAC_TABLE + 1)];
    uint8_t off = 0, on = 1;
    unsigned i;

    T_CASE("receive filter: the driver's filter becomes the TAP's, own address first");
    CHECK_U64(device(1), VMM_OK, "init");
    start(F_BASE);
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1);
    CHECK_LOG("FILTER:57,ff", "own address and broadcast");
    ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET, t, sizeof(t));
    /* 内核的精确匹配位置先给单播：多出来的单播会让整个过滤失效，组播还能哈希 */
    CHECK_LOG("FILTER:57,a1,a2,ff,b1", "unicast before multicast");
    ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_ADDR_SET, mac2, 6);
    CHECK_LOG("FILTER:99,a1,a2,ff,b1", "MAC_ADDR_SET changes the own address");
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_ALLMULTI, &on, 1);
    CHECK_LOG("FILTER:allmulti/99,a1,a2,ff,b1", "allmulti");
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_ALLMULTI, &off, 1);
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &on, 1);
    CHECK_LOG("FILTER:", "promisc: no filter");
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1);

    T_CASE("receive filter: a table that does not fit widens the filter");
    many[0] = VIRTIO_NET_MAC_TABLE + 1;
    for (i = 0; i <= VIRTIO_NET_MAC_TABLE; i++)
        many[4 + 6 * i] = 2;
    ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET, many, sizeof(many));
    CHECK_LOG("FILTER:", "too many unicast addresses: no filter");
    memset(many, 0, sizeof(many));
    many[4] = VIRTIO_NET_MAC_TABLE + 1;
    for (i = 0; i <= VIRTIO_NET_MAC_TABLE; i++)
        many[8 + 6 * i] = 1;
    ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET, many, sizeof(many));
    CHECK(!strncmp(g_log, "FILTER:allmulti/99,ff", 21), "too many multicast addresses: %s", g_log);
}

static void case_irq(void)
{
    unsigned n;

    T_CASE("interrupts: relayed without an irqfd, handed to KVM with one");
    g_irqfd = -1;
    CHECK_U64(device(1), VMM_OK, "init");
    start(F_BASE);
    CHECK_U64(g_in[0].call[0], g_vn.vq[0].q.call.relay_fd, "relay");
    signal_fd(g_in[0].call[0]);
    io_run(0);
    CHECK_U64(g_notify[0], 1, "queue 0 notified through the transport");
    g_irqfd = 900;
    virtio_irq_routing_changed(&g_n.vd);
    CHECK_U64(g_in[0].call[0], 900, "receive queue uses the irqfd");
    CHECK_U64(g_in[0].call[1], 900, "transmit queue too");
    n = g_in[0].nr_call;
    virtio_irq_routing_changed(&g_n.vd);
    CHECK_U64(g_in[0].nr_call, n, "nothing changed, nothing handed over");
    g_irqfd = -1;
    virtio_irq_routing_changed(&g_n.vd);
    CHECK_U64(g_in[0].call[0], g_vn.vq[0].q.call.relay_fd, "masked: relay again");
}

static void case_errors(void)
{
    T_CASE("VRING_ERR: all queues stop and the device needs a reset");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    g_log[0] = 0;
    g_notify_config = 0;
    CHECK_U64(g_in[1].err[1], g_vn.vq[3].q.err_fd, "every queue has its own error eventfd");
    signal_fd(g_in[1].err[1]);
    io_run(0);
    CHECK_LOG("BE0.0:- BE0.1:- BE1.1:-", "stopped");
    CHECK_U64(g_n.vd.status, 0xF | VIRTIO_CONFIG_S_NEEDS_RESET, "NEEDS_RESET");
    CHECK_U64(g_notify_config, 1, "config change notification");

    T_CASE("VRING_ERR written before a reset does not hit the restarted device");
    start(F_MQ);
    signal_fd(g_in[0].err[0]);
    start(F_MQ);
    io_run(0);
    CHECK_U64(g_n.vd.status, 0xF, "still running");

    T_CASE("a queue vhost refuses leaves nothing running and the device needs a reset");
    g_fail_req = VHOST_SET_VRING_ADDR;
    g_fail_inst = 1;
    start(F_MQ);
    g_fail_req = 0;
    CHECK_U64(g_n.vd.status, 0xF | VIRTIO_CONFIG_S_NEEDS_RESET, "NEEDS_RESET");
    CHECK_U64((unsigned)g_in[0].backend[0] & (unsigned)g_in[0].backend[1], ~0u, "no backend");
    CHECK_U64(*evl_events(g_n.vd.queues[0].kick_fd), EPOLLIN, "kicks came back");

    T_CASE("closing the netdev closes the instances");
    CHECK_U64(device(2), VMM_OK, "init");
    start(F_MQ);
    virtio_net_backend_close(&g_n);
    CHECK(fcntl(g_in[0].fd, F_GETFD) < 0 && fcntl(g_in[1].fd, F_GETFD) < 0, "vhost fds closed");
    g_in[0].fd = g_in[1].fd = 0;
}

/* ------------------------------------------------------------------ */
/* 真的 vhost-net                                                      */
/* ------------------------------------------------------------------ */

#define TAP_NAME       "mvv0"
#define TEST_ETHERTYPE 0x88B5       /* IEEE 802 本地实验用，内核自己不发 */

static void die(const char *what)
{
    printf("%s: %s\n", what, strerror(errno));
    exit(2);
}

/* 自己 net namespace 里的一个已经 up 的 TAP，和绑在它上面的 packet socket */
static int real_tap(int *peer)
{
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = htons(TEST_ETHERTYPE) };
    struct timeval tv = { .tv_sec = WAIT_MS / 1000 };
    struct ifreq ifr = { .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR };
    int hdr = HDR, s, fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int v6 = open("/proc/sys/net/ipv6/conf/default/disable_ipv6", O_WRONLY | O_CLOEXEC);

    /* 接口 up 之后内核会发邻居发现，抢在测试帧前面占掉唯一的接收 buffer。
     * 内核没编 IPv6 时文件不存在，也就没有这些帧 */
    if (v6 >= 0 && write(v6, "1", 1) != 1)
        die("disable_ipv6");
    if (v6 >= 0)
        close(v6);
    strcpy(ifr.ifr_name, TAP_NAME);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) < 0 || ioctl(fd, TUNSETVNETHDRSZ, &hdr) < 0)
        die("TAP");
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ifr.ifr_flags = IFF_UP;
    if (s < 0 || ioctl(s, SIOCSIFFLAGS, &ifr) < 0)
        die("TAP up");
    close(s);
    *peer = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(TEST_ETHERTYPE));
    sll.sll_ifindex = (int)if_nametoindex(TAP_NAME);
    if (*peer < 0 || bind(*peer, (struct sockaddr *)&sll, sizeof(sll)) < 0)
        die("packet socket");
    setsockopt(*peer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static void test_frame(uint8_t f[60], uint8_t tag)
{
    memset(f, 0, 60);
    memset(f, 0xFF, 6);
    f[6] = 2;
    f[12] = TEST_ETHERTYPE >> 8;
    f[13] = TEST_ETHERTYPE & 0xFF;
    f[14] = tag;
}

static void real_roundtrip(int peer, uint8_t tag)
{
    uint8_t f[60], got[128] = { 0 };
    unsigned before = g_notify[0];
    int left;

    test_frame(f, tag);
    memset(g_ram + BUF, 0, HDR);
    memcpy(g_ram + BUF + HDR, f, 60);
    post(1, BUF, HDR + 60, false);
    virtio_kick(&g_n.vd, 1);
    CHECK_U64(recv(peer, got, sizeof(got), 0), 60, "the frame on the interface");
    CHECK(!memcmp(got, f, 60), "transmitted bytes differ");

    post(0, BUF + 0x2000, 2048, true);
    virtio_kick(&g_n.vd, 0);
    test_frame(f, (uint8_t)(tag + 1));
    if (send(peer, f, 60, 0) != 60)
        die("send");
    for (left = 50; left && g_notify[0] == before; left--)
        io_run(WAIT_MS / 50);
    CHECK(g_notify[0] > before, "receive queue interrupt");
    CHECK_U64(__atomic_load_n(&used(0)[1], __ATOMIC_ACQUIRE), 1, "one buffer used");
    CHECK(!memcmp(g_ram + BUF + 0x2000 + HDR, f, 60), "received bytes differ");
}

static void case_real(void)
{
    int fd, peer, left;

    T_CASE("real vhost-net: frames pass between the rings and the TAP");
    g_real = true;
    fd = open("/dev/vhost-net", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        die("/dev/vhost-net");
    g_nd->q[0].fd = real_tap(&peer);
    CHECK_U64(device_on(1, &fd), VMM_OK, "init");
    start(F_BASE & ~F(VIRTIO_RING_F_EVENT_IDX));
    CHECK_U64(g_n.vd.status, 0xF, "running");
    real_roundtrip(peer, 0x10);

    T_CASE("real vhost-net: a broken avail index reports VRING_ERR, reset recovers");
    /* avail->idx 不能比设备取到的位置多出超过 Queue Size（vhost.c 的
     * vhost_get_vq_desc） */
    __atomic_store_n(&avail(1)[1], (uint16_t)(avail(1)[1] + QSZ + 1), __ATOMIC_SEQ_CST);
    virtio_kick(&g_n.vd, 1);
    for (left = 50; left && !(g_n.vd.status & VIRTIO_CONFIG_S_NEEDS_RESET); left--)
        io_run(WAIT_MS / 50);
    CHECK_U64(g_n.vd.status, 0xF | VIRTIO_CONFIG_S_NEEDS_RESET, "NEEDS_RESET");
    start(F_BASE & ~F(VIRTIO_RING_F_EVENT_IDX));
    CHECK_U64(g_n.vd.status, 0xF, "running again");
    real_roundtrip(peer, 0x20);
    virtio_net_backend_close(&g_n);
    close(g_nd->q[0].fd);
    close(peer);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜处理写成死循环 */
    alarm(60);
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    g_nd = calloc(1, sizeof(*g_nd) + PAIRS * sizeof(g_nd->q[0]));
    if (!g_nd)
        return 2;

    case_open();
    case_hotplug();
    case_start_mq();
    case_start_no_mq();
    case_pairs();
    case_offloads();
    case_rx_lost();
    case_filter();
    case_irq();
    case_errors();
    if (access("/dev/vhost-net", R_OK | W_OK) < 0)
        printf("  SKIP real vhost-net: /dev/vhost-net: %s\n", strerror(errno));
    else if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0)
        printf("  SKIP real vhost-net: unshare(CLONE_NEWUSER|CLONE_NEWNET): %s\n",
               strerror(errno));
    else
        case_real();
    return T_SUMMARY();
}
