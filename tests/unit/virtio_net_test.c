/* tests/unit/virtio_net_test.c — virtio 网卡的收发、控制队列和 offload
 *
 * 链接真实的 net.c、virtio.c、virtqueue.c，transport 和事件循环换成桩（同
 * virtio_blk_test），网络后端换成替身：netdev_send 记下发出去的帧，
 * netdev_set_offload 记下 TAP 的 offload 设置并且可以假装失败。接收方向由用例
 * 直接调用 virtio_net_receive 和 virtio_net_rx_batch_end，扮演后端。
 *
 * 判据取自 OASIS VirtIO 1.3 第 5.1 节（Network Device）：feature 依赖（5.1.3.1）、
 * 网络头在两个方向上的规则（5.1.6.2、5.1.6.4）、num_buffers 和接收 buffer 的
 * 用法（5.1.6.3、5.1.6.4.1）、控制队列命令（5.1.6.5）。TAP 的 offload 标志和
 * 要求取自 linux drivers/net/tun.c 的 set_offload。补算出的校验和用测试自己的
 * RFC 1071 实现核对。
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/if_tun.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "lock.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "virtio/net.h"
#include "virtio/bind.h"
#include "vhost/net.h"
#include "vhost/user_net.h"
#include "vhost/vdpa.h"
#include "net/rss.h"
#include "harness.h"
#include "rss_frames.h"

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

/* ------------------------------------------------------------------ */
/* 桩和替身                                                            */
/* ------------------------------------------------------------------ */

#define RAM_SIZE   0x800000u
#define QSZ        VIRTIO_NET_QUEUE_SIZE
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

static struct { struct event_loop *loop; int fd; evl_handler_fn fn; void *opaque; } g_evl[16];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)events;
    g_evl[g_nr_evl].loop = loop;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

/* 没有队列交给进程外处理，不该有人来改 kick 的事件 */
int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    abort();
}

static unsigned io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++) {
        struct pollfd p = { .fd = g_evl[i].fd, .events = POLLIN };

        if (poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, POLLIN);
            n++;
        }
    }
    return n;
}

/* 直到没有事可做。上限兜的是设备不停地叫醒自己，正常时远远到不了 */
static void io_drain(void)
{
    unsigned rounds = 0;

    while (io_run() && ++rounds < 10000)
        ;
    CHECK(rounds < 10000, "the device never comes to rest");
}

/* 设备的 --device 胶水经 virtio/bind.h 挂到 transport 上，这里不经过 transport。
 * attach 用例只看 attach 在挂载之前的检查，走到这里说明检查放过了，返回一个
 * 用例不会接受的错误 */
int  virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx)
{
    (void)b; (void)vd; (void)ctx;
    return VMM_ERR_SYS;
}
void virtio_bind_reset(struct virtio_bind *b) { (void)b; abort(); }
int  vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id,
                   const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    (void)v; (void)path; (void)device_id; (void)name; (void)vm; (void)loop;
    abort();
}
/* attach 用例只看 attach 在打开 vhost-net 之前的检查，返回一个用例不会接受的错误 */
int  vhost_net_open(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                    struct vmm_vm *vm, struct event_loop *loop)
{
    (void)vn; (void)vd; (void)nd; (void)vm; (void)loop;
    return VMM_ERR_SYS;
}
/* 收发都在本进程处理（vhost=off），下面这些不该被调用 */
bool netdev_is_outside(const struct netdev *nd) { return nd->vhost; }
const char *netdev_vhost_user_path(const struct netdev *nd) { (void)nd; abort(); }
int  vhost_user_net_open(struct vhost_user_net *u, const char *path, struct virtio_net *n,
                         struct vmm_vm *vm, struct event_loop *loop)
{
    (void)u; (void)path; (void)n; (void)vm; (void)loop;
    abort();
}
int  netdev_rx_drain(struct netdev *nd) { (void)nd; abort(); }
int  netdev_set_rx_filter(struct netdev *nd, bool allmulti, const uint8_t (*addrs)[6],
                          unsigned n)
{
    (void)nd; (void)allmulti; (void)addrs; (void)n;
    abort();
}

/* create 会调它；transport 属性的解析由 virtio_pci_test、virtio_mmio_test 覆盖 */
static bool g_packed;
int  virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                          const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    b->packed = g_packed;
    return VMM_OK;
}

static unsigned g_notify[VIRTIO_MAX_QUEUES];
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .reset = t_reset,
};

/* 后端替身。发出去的帧只留前 8 帧的内容，其余只计数 */
#define TX_KEEP 8
static uint8_t  g_tx[TX_KEEP][70000];
static size_t   g_tx_len[TX_KEEP];
static unsigned g_ntx;
static unsigned g_tx_ends;          /* netdev_send_end 被调用了几次 */
static unsigned g_tx_ended;         /* 上一次调用时的 g_ntx */
static unsigned g_tun_flags = ~0u;  /* 最后一次 TUNSETOFFLOAD 的值 */
static unsigned g_offload_calls;
static bool     g_offload_fail;
static unsigned g_tx_room = ~0u;    /* 后端还收得下几帧 */
static unsigned g_tx_full;          /* 因此退回了几次 */
static unsigned g_resumes;
static unsigned g_resumed_q;        /* 最后一次 netdev_rx_resume 的队列 */
static unsigned g_tx_q[TX_KEEP];    /* 每一帧从哪个 TAP 队列发出 */
static unsigned g_tap_queues;       /* 最后一次 netdev_set_queues 的值 */
static unsigned g_setq_calls;
static bool     g_setq_fail;
static struct rss_config g_steer;   /* 最后一次 netdev_set_rss 的规则 */
static bool     g_steer_on;         /* 它不是 NULL */
static bool     g_steer_fail;
static unsigned g_steer_calls;
static unsigned g_steer_lost;       /* 两次后端调用之间，规则选得出没挂着的队列的次数 */

static void check_steer(void)
{
    unsigned i, last = g_steer.unclassified;

    if (!g_steer_on)
        return;
    for (i = 0; i <= g_steer.table_mask; i++)
        if (g_steer.table[i] > last)
            last = g_steer.table[i];
    g_steer_lost += last >= g_tap_queues;
}

int netdev_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt)
{
    size_t off = 0;
    int i;

    (void)nd;
    if (!g_tx_room) {
        g_tx_full++;
        return NETDEV_TX_FULL;
    }
    g_tx_room--;
    if (g_ntx < TX_KEEP)
        g_tx_q[g_ntx] = qi;
    for (i = 0; i < iovcnt; i++) {
        if (g_ntx < TX_KEEP && off + iov[i].iov_len <= sizeof(g_tx[0]))
            memcpy(g_tx[g_ntx] + off, iov[i].iov_base, iov[i].iov_len);
        off += iov[i].iov_len;
    }
    if (g_ntx < TX_KEEP)
        g_tx_len[g_ntx] = off;
    g_ntx++;
    return VMM_OK;
}

void netdev_send_end(struct netdev *nd, unsigned qi)
{
    (void)nd; (void)qi;
    g_tx_ends++;
    g_tx_ended = g_ntx;
}

/* 改设备状态的命令执行时，各对收发队列都不能在收发：本线程要拿着全部的锁 */
static unsigned g_unlocked;
static void check_paused(void);

static bool g_has_offload = true;

bool netdev_has_offload(const struct netdev *nd) { (void)nd; return g_has_offload; }

int netdev_set_offload(struct netdev *nd, unsigned tun_flags)
{
    (void)nd;
    check_paused();
    g_offload_calls++;
    if (g_offload_fail)
        return VMM_ERR_SYS;
    g_tun_flags = tun_flags;
    return VMM_OK;
}

void netdev_rx_resume(struct netdev *nd, unsigned qi)
{
    (void)nd;
    g_resumes++;
    g_resumed_q = qi;
}

int netdev_set_queues(struct netdev *nd, unsigned n)
{
    (void)nd;
    check_paused();
    g_setq_calls++;
    if (g_setq_fail)
        return VMM_ERR_SYS;
    g_tap_queues = n;
    check_steer();
    return VMM_OK;
}

int netdev_rss_open(struct netdev *nd) { (void)nd; return VMM_OK; }

int netdev_set_rss(struct netdev *nd, const struct rss_config *cfg)
{
    (void)nd;
    check_paused();
    g_steer_calls++;
    if (g_steer_fail && cfg)
        return VMM_ERR_SYS;
    g_steer_on = cfg != NULL;
    if (cfg)
        g_steer = *cfg;
    check_steer();
    return VMM_OK;
}

static struct event_loop *const *g_tap_loops;
static unsigned g_nr_tap_loops;
void netdev_set_loops(struct netdev *nd, struct event_loop *const *loops, unsigned nr)
{
    (void)nd;
    g_tap_loops = loops;
    g_nr_tap_loops = nr;
}
void netdev_set_frontend(struct netdev *nd, const struct netdev_frontend *fe, void *opaque)
{
    (void)nd; (void)fe; (void)opaque;
}

/* ------------------------------------------------------------------ */
/* 驱动视角                                                            */
/* ------------------------------------------------------------------ */

#define F(b)        (1ULL << (b))
#define RXQ         VIRTIO_NET_RXQ
#define TXQ         VIRTIO_NET_TXQ
#define CTRLQ       g_ctrlq
/* 每个队列的三块环各占 4 KiB 之后的一段：描述符表 4 KiB，avail 和 used 各 4 KiB */
#define RING(qi, p) (0x4000u * (qi) + 0x1000u * (p) + 0x1000u)
#define BUF         RING(VIRTIO_MAX_QUEUES, 0)
#define HDR         12

static const uint8_t MAC[6]   = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };
static const uint8_t OTHER[6] = { 0x52, 0x54, 0x00, 0x99, 0x99, 0x99 };
static const uint8_t BCAST[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t MCAST[6] = { 0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb };

/* Linux 驱动会接受的全部 feature */
#define F_ALL  (F(VIRTIO_NET_F_CSUM) | F(VIRTIO_NET_F_GUEST_CSUM) |                \
                F(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS) | F(VIRTIO_NET_F_MAC) |       \
                F(VIRTIO_NET_F_GUEST_TSO4) | F(VIRTIO_NET_F_GUEST_TSO6) |         \
                F(VIRTIO_NET_F_HOST_TSO4) | F(VIRTIO_NET_F_HOST_TSO6) |           \
                F(VIRTIO_NET_F_MRG_RXBUF) | F(VIRTIO_NET_F_STATUS) |              \
                F(VIRTIO_NET_F_CTRL_VQ) | F(VIRTIO_NET_F_CTRL_RX) |               \
                F(VIRTIO_NET_F_CTRL_MAC_ADDR))
#define F_NOMRG (F_ALL & ~F(VIRTIO_NET_F_MRG_RXBUF))

static struct vmm_vm     g_vm;
static struct virtio_net g_n;
static struct netdev     g_nd;
static unsigned          g_pairs = 1;           /* 下一次 device() 的 netdev 队列数 */
static bool              g_offer_rss, g_offer_hash;     /* 下一次 device() 的 rss=、hash= */
static unsigned          g_ctrlq = VIRTIO_NET_CTRLQ;    /* 这次协商下控制队列的位置 */
static uint32_t          g_buf;                 /* 下一个 buffer 的 GPA */
static unsigned          g_desc[VIRTIO_MAX_QUEUES];     /* 每个队列下一个空闲描述符 */
static unsigned          g_qsz[VIRTIO_MAX_QUEUES];      /* 每个队列的 Queue Size */
static bool              g_have_spare;          /* rx_one 留下的 buffer 还在环里 */

static bool g_check_paused;

static void check_paused(void)
{
    unsigned i;

    if (!g_check_paused)
        return;
    g_unlocked += !lock_held(&g_vm.io_lock);
    for (i = 0; i < g_n.vd.nr_groups; i++)
        g_unlocked += !lock_held(&g_n.vd.groups[i].lock);
}

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }
static uint32_t used_id(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * (i % g_qsz[qi])];
}
static uint32_t used_len(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * (i % g_qsz[qi]) + 1];
}

static void device(void)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        close(g_evl[i].fd);
    g_nr_evl = 0;
    memset(&g_n, 0, sizeof(g_n));
    g_nd.nr_queues = g_pairs;
    virtio_net_init(&g_n, "net", &g_nd, MAC);
    virtio_net_offer_rss(&g_n, g_offer_rss, g_offer_hash);
    g_n.vd.transport = &t_ops;
    g_n.vd.mem.map = map;
    if (virtio_init(&g_n.vd, &g_vm, NULL) != VMM_OK)
        exit(1);
}

static void negotiate(uint64_t features)
{
    struct virtio_dev *vd = &g_n.vd;

    virtio_set_status(vd, 3);
    features |= F(VIRTIO_F_VERSION_1);
    virtio_set_driver_features(vd, 0, (uint32_t)features);
    virtio_set_driver_features(vd, 1, (uint32_t)(features >> 32));
    virtio_set_status(vd, 0xB);
}

/* 复位、协商、启用驱动会用的队列（接收队列大小 rxq_size），DRIVER_OK。协商了
 * MQ 或 RSS 时是全部 2N+1 个，否则是前三个（Linux virtnet_find_vqs 的做法） */
static void start_sized(uint64_t features, uint16_t rxq_size)
{
    struct virtio_dev *vd = &g_n.vd;
    bool mq = features & (F(VIRTIO_NET_F_MQ) | F(VIRTIO_NET_F_RSS));
    unsigned i, p, nq = mq ? 2 * g_pairs + 1 : 3;

    virtio_set_status(vd, 0);
    io_drain();
    memset(g_ram, 0xCC, sizeof(g_ram));
    memset(g_ram, 0, BUF);
    memset(g_notify, 0, sizeof(g_notify));
    memset(g_desc, 0, sizeof(g_desc));
    g_buf = BUF;
    g_ntx = 0;
    g_resumes = 0;
    g_have_spare = false;
    g_ctrlq = mq ? 2 * g_pairs : VIRTIO_NET_CTRLQ;
    for (i = 0; i < VIRTIO_MAX_QUEUES; i++)
        g_qsz[i] = QSZ;
    g_qsz[RXQ] = rxq_size;
    negotiate(features);
    CHECK_U64(vd->status, 0xB, "features accepted");
    virtio_queue_set_size(vd, RXQ, rxq_size);
    for (i = 0; i < nq; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, RING(i, p));
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
    CHECK_U64(vd->status, 0xF, "DRIVER_OK");
}

static void start(uint64_t features) { start_sized(features, QSZ); }

/* 一条 chain。spec 是逐段的描述："o12 o60" 表示 12 和 60 字节设备可读，"i1526"
 * 表示 1526 字节设备可写。每段的 buffer 之间留 64 字节的 0xCC 作哨兵 */
struct chain {
    unsigned head, n;
    uint8_t *p[16];
    uint32_t len[16];
    bool     in[16];
};

static struct chain chain(unsigned qi, const char *spec)
{
    struct chain c = { .head = g_desc[qi] % g_qsz[qi] };
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d;

    while (*spec) {
        c.in[c.n] = *spec == 'i';
        c.len[c.n] = (uint32_t)strtoul(spec + 1, (char **)&spec, 10);
        c.p[c.n] = g_ram + g_buf;
        spec += strspn(spec, " ");
        d.addr = g_buf;
        d.len = c.len[c.n];
        d.flags = (uint16_t)((c.in[c.n] ? 2 : 0) | (*spec ? 1 : 0));
        d.next = (uint16_t)((g_desc[qi] + 1) % g_qsz[qi]);
        memcpy(g_ram + RING(qi, 0) + 16 * (g_desc[qi]++ % g_qsz[qi]), &d, 16);
        g_buf += c.len[c.n++] + 64;
    }
    return c;
}

/* 把 len 字节依次放进设备可读的各段，从字节流的第 at 个字节开始 */
static void put(struct chain *c, uint32_t at, const void *src, uint32_t len)
{
    const uint8_t *s = src;
    unsigned i;
    uint32_t k;

    for (i = 0; i < c->n && len; i++) {
        if (c->in[i])
            continue;
        for (k = 0; k < c->len[i] && len; k++) {
            if (at) {
                at--;
                continue;
            }
            c->p[i][k] = *s++;
            len--;
        }
    }
}

/* 设备可写部分的字节流拷出来 */
static uint32_t get_in(const struct chain *c, uint8_t *dst, uint32_t max)
{
    uint32_t t = 0;
    unsigned i;

    for (i = 0; i < c->n; i++) {
        uint32_t k = c->in[i] ? c->len[i] : 0;

        if (k > max - t)
            k = max - t;
        memcpy(dst + t, c->p[i], k);
        t += k;
    }
    return t;
}

static void post(unsigned qi, const struct chain *c)
{
    uint16_t *a = avail(qi);

    a[2 + a[1] % g_qsz[qi]] = (uint16_t)c->head;
    a[1]++;
}

/* 段与段之间的哨兵都还在 */
static void check_guards(const struct chain *c, const char *what)
{
    unsigned i, k, bad = 0;

    for (i = 0; i < c->n; i++)
        for (k = 0; k < 64; k++)
            bad += c->p[i][c->len[i] + k] != 0xCC;
    CHECK_U64(bad, 0, "%s: bytes written outside the buffers", what);
}

static void kick(unsigned qi)
{
    virtio_kick(&g_n.vd, qi);
    io_drain();
}

/* 以太网帧：dst、src=OTHER、EtherType 0x88B5，其余是图样 */
static uint8_t g_frame[70000];

static size_t frame(const uint8_t *dst, size_t len)
{
    size_t i;

    memcpy(g_frame, dst, 6);
    memcpy(g_frame + 6, OTHER, 6);
    g_frame[12] = 0x88;
    g_frame[13] = 0xB5;
    for (i = 14; i < len; i++)
        g_frame[i] = (uint8_t)(i * 13 + 5);
    return len;
}

/* 后端从 TAP 队列 qi 交来的一帧：网络头 h（NULL 表示全 0）加 g_frame 的前
 * len 字节 */
static enum netdev_rx_result rx_q(unsigned qi, const struct virtio_net_hdr_v1 *h, size_t len)
{
    static uint8_t buf[sizeof(g_frame) + HDR];
    struct virtio_net_hdr_v1 zero = { 0 };

    memcpy(buf, h ? h : &zero, HDR);
    memcpy(buf + HDR, g_frame, len);
    return virtio_net_receive(&g_n, qi, buf, HDR + len);
}

static enum netdev_rx_result rx(const struct virtio_net_hdr_v1 *h, size_t len)
{
    return rx_q(0, h, len);
}

static void rx_end(void) { virtio_net_rx_batch_end(&g_n, 0); }

static uint8_t vd_status(void) { return g_n.vd.status; }

/* 控制命令：class、command、数据，一字节 ack。返回 ack */
static uint8_t ctrl(uint8_t cls, uint8_t cmd, const void *data, uint32_t len)
{
    char spec[32];
    struct chain c;
    uint8_t hdr[2] = { cls, cmd };

    snprintf(spec, sizeof(spec), len ? "o2 o%u i1" : "o2 i1", len);
    c = chain(CTRLQ, spec);
    put(&c, 0, hdr, 2);
    put(&c, 2, data, len);
    *c.p[c.n - 1] = 0xAA;
    post(CTRLQ, &c);
    kick(CTRLQ);
    return *c.p[c.n - 1];
}

#define NEEDS_CSUM  VIRTIO_NET_HDR_F_NEEDS_CSUM
#define DATA_VALID  VIRTIO_NET_HDR_F_DATA_VALID
#define NEEDS_RESET VIRTIO_CONFIG_S_NEEDS_RESET

/* RFC 1071 的反码和，和被测代码的实现无关 */
static uint16_t ones_sum(const uint8_t *p, size_t len)
{
    uint64_t s = 0;
    size_t i;

    for (i = 0; i < len; i++)
        s += i & 1 ? p[i] : (uint64_t)p[i] << 8;
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)s;
}

static uint16_t ones_add(uint16_t a, uint16_t b)
{
    uint32_t s = (uint32_t)a + b;

    return (uint16_t)((s & 0xFFFF) + (s >> 16));
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_config(void)
{
    static const struct { uint64_t f; const char *what; } bad[] = {
        { F(VIRTIO_NET_F_GUEST_TSO4), "GUEST_TSO4 without GUEST_CSUM" },
        { F(VIRTIO_NET_F_GUEST_TSO6), "GUEST_TSO6 without GUEST_CSUM" },
        { F(VIRTIO_NET_F_HOST_TSO4), "HOST_TSO4 without CSUM" },
        { F(VIRTIO_NET_F_HOST_TSO6), "HOST_TSO6 without CSUM" },
        { F(VIRTIO_NET_F_CTRL_RX), "CTRL_RX without CTRL_VQ" },
        { F(VIRTIO_NET_F_CTRL_MAC_ADDR), "CTRL_MAC_ADDR without CTRL_VQ" },
        { F(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS), "CTRL_GUEST_OFFLOADS without CTRL_VQ" },
    };
    struct virtio_dev *vd = &g_n.vd;
    const uint8_t *cfg;
    uint64_t offered;
    unsigned i;

    T_CASE("feature and config: MAC, link up, dependencies, TAP offloads follow negotiation");
    device();
    cfg = vd->config;
    CHECK_U64(vd->device_id, 1, "device id");
    CHECK_U64(vd->config_len, 8, "config ends after status");
    CHECK(!memcmp(cfg, MAC, 6), "mac");
    CHECK_U64(cfg[6] | cfg[7] << 8, VIRTIO_NET_S_LINK_UP, "status");
    offered = virtio_get_device_features(vd, 0) | (uint64_t)virtio_get_device_features(vd, 1) << 32;
    CHECK_U64(offered, F_ALL | F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_INDIRECT_DESC) |
              F(VIRTIO_RING_F_EVENT_IDX), "offered features");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        virtio_set_status(vd, 0);
        negotiate(bad[i].f);
        CHECK(!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK), "refused: %s", bad[i].what);
    }
    virtio_set_status(vd, 0);
    negotiate(F_ALL);
    CHECK_U64(vd->status, 0xB, "all features");
    CHECK_U64(g_tun_flags, TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6, "TAP offloads");
    virtio_set_status(vd, 0);
    CHECK_U64(g_tun_flags, 0, "reset turns the TAP offloads off");
    negotiate(F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_HOST_TSO4) | F(VIRTIO_NET_F_CSUM));
    CHECK_U64(g_tun_flags, TUN_F_CSUM, "only what the guest receives");
    virtio_set_status(vd, 0);
    g_offload_fail = true;
    negotiate(F_ALL);
    g_offload_fail = false;
    CHECK(!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK), "TAP refusing offloads fails negotiation");
    virtio_set_status(vd, 0);
}

/* 发一条 chain，返回发出去的帧数 */
static unsigned tx_send(const char *spec, const struct virtio_net_hdr_v1 *h, size_t len)
{
    struct chain c = chain(TXQ, spec);
    unsigned before = g_ntx;
    uint16_t u = used(TXQ)[1];

    put(&c, 0, h, HDR);
    put(&c, HDR, g_frame, (uint32_t)len);
    post(TXQ, &c);
    kick(TXQ);
    CHECK_U64(used(TXQ)[1], (uint16_t)(u + 1), "%s: returned", spec);
    CHECK_U64(used_len(TXQ, u), 0, "%s: used len", spec);
    return g_ntx - before;
}

/* 后端不会补校验和也不会分段时（--netdev user），提供了任何一个 offload 都会让 guest 发出
 * 后端处理不了的帧 */
static void case_no_offload_backend(void)
{
    struct virtio_dev *vd = &g_n.vd;
    uint64_t offered;

    T_CASE("a back end without offloads: none is offered, the rest stays");
    g_has_offload = false;
    device();
    offered = virtio_get_device_features(vd, 0) | (uint64_t)virtio_get_device_features(vd, 1) << 32;
    CHECK_U64(offered, F(VIRTIO_NET_F_MAC) | F(VIRTIO_NET_F_MRG_RXBUF) |
              F(VIRTIO_NET_F_STATUS) | F(VIRTIO_NET_F_CTRL_VQ) | F(VIRTIO_NET_F_CTRL_RX) |
              F(VIRTIO_NET_F_CTRL_MAC_ADDR) | F(VIRTIO_F_VERSION_1) |
              F(VIRTIO_RING_F_INDIRECT_DESC) | F(VIRTIO_RING_F_EVENT_IDX), "offered features");
    g_has_offload = true;
}

static void case_tx(void)
{
    static const char *const specs[] = { "o3012", "o5 o7 o3000", "o11 o1 o100 o2900",
                                         "o12 o1 o1 o1 o2997" };
    struct virtio_net_hdr_v1 h = { .flags = NEEDS_CSUM | DATA_VALID,
                                   .gso_type = VIRTIO_NET_HDR_GSO_TCPV4,
                                   .hdr_len = 54, .gso_size = 1448, .csum_start = 34,
                                   .csum_offset = 16, .num_buffers = 7 };
    struct virtio_net_hdr_v1 want = h;
    unsigned i;

    T_CASE("transmit: any split of header and frame, the TAP gets the checked header");
    device();
    start(F_ALL);
    frame(OTHER, 3000);
    want.flags = NEEDS_CSUM;
    want.num_buffers = 0;
    for (i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        g_ntx = 0;
        CHECK_U64(tx_send(specs[i], &h, 3000), 1, "%s: sent", specs[i]);
        CHECK_U64(g_tx_len[0], HDR + 3000, "%s: length", specs[i]);
        CHECK(!memcmp(g_tx[0], &want, HDR), "%s: header (DATA_VALID and num_buffers cleared)",
              specs[i]);
        CHECK(!memcmp(g_tx[0] + HDR, g_frame, 3000), "%s: frame", specs[i]);
    }
    CHECK_U64(g_notify[TXQ] > 0, 1, "completions are notified");
    CHECK_U64(vd_status(), 0xF, "device still running");
}

static void case_tx_refused(void)
{
    struct virtio_net_hdr_v1 csum = { .flags = NEEDS_CSUM, .csum_start = 34, .csum_offset = 16 };
    struct virtio_net_hdr_v1 g = { .flags = NEEDS_CSUM, .hdr_len = 54, .gso_size = 1448,
                                   .csum_start = 34, .csum_offset = 16 };

    T_CASE("transmit: offloads that were not negotiated are dropped, the buffer is returned");
    device();
    start(F_NOMRG & ~(F(VIRTIO_NET_F_CSUM) | F(VIRTIO_NET_F_HOST_TSO4) |
                      F(VIRTIO_NET_F_HOST_TSO6)));
    frame(OTHER, 3000);
    CHECK_U64(tx_send("o112", &csum, 100), 0, "NEEDS_CSUM without CSUM");
    CHECK_U64(g_n.pair[0].tx_dropped, 1, "counted");

    start(F_ALL & ~F(VIRTIO_NET_F_HOST_TSO6));
    g.gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
    CHECK_U64(tx_send("o3012", &g, 3000), 0, "TCPV6 without HOST_TSO6");
    g.gso_type = VIRTIO_NET_HDR_GSO_UDP;
    CHECK_U64(tx_send("o3012", &g, 3000), 0, "UFO is never offered");
    g.gso_type = VIRTIO_NET_HDR_GSO_UDP_L4;
    CHECK_U64(tx_send("o3012", &g, 3000), 0, "USO is never offered");
    g.gso_type = VIRTIO_NET_HDR_GSO_TCPV4 | VIRTIO_NET_HDR_GSO_ECN;
    CHECK_U64(tx_send("o3012", &g, 3000), 0, "ECN is never offered");
    g.gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
    g.flags = 0;
    CHECK_U64(tx_send("o3012", &g, 3000), 0, "GSO without NEEDS_CSUM");
    g.flags = NEEDS_CSUM;
    CHECK_U64(tx_send("o3012", &g, 3000), 1, "TCPV4 with HOST_TSO4");
    CHECK_U64(vd_status(), 0xF, "dropping is not a device error");
}

static void case_tx_broken(void)
{
    struct virtio_net_hdr_v1 h = { 0 };
    struct chain c;

    T_CASE("transmit: a writable descriptor or a missing header breaks the queue");
    device();
    start(F_ALL);
    frame(OTHER, 60);
    c = chain(TXQ, "o72 i4");
    put(&c, 0, &h, HDR);
    post(TXQ, &c);
    kick(TXQ);
    CHECK(vd_status() & NEEDS_RESET, "device-writable descriptor");
    CHECK_U64(g_ntx, 0, "nothing sent");

    start(F_ALL);
    c = chain(TXQ, "o11");
    post(TXQ, &c);
    kick(TXQ);
    CHECK(vd_status() & NEEDS_RESET, "11 bytes cannot hold the header");

    start(F_ALL);
    CHECK_U64(tx_send("o72", &h, 60), 1, "recovers after reset");
}

static void case_tx_batch(void)
{
    struct virtio_net_hdr_v1 h = { 0 };
    struct chain c;
    unsigned i;

    T_CASE("transmit: 64 frames per batch, one notification per batch, the rest without a kick");
    device();
    start(F_ALL);
    frame(OTHER, 60);
    for (i = 0; i < 70; i++) {
        c = chain(TXQ, "o72");
        put(&c, 0, &h, HDR);
        put(&c, HDR, g_frame, 60);
        post(TXQ, &c);
    }
    g_tx_ends = 0;
    virtio_kick(&g_n.vd, TXQ);
    io_run();
    CHECK_U64(g_ntx, VIRTIO_NET_TX_BATCH, "one batch");
    CHECK_U64(g_tx_ends, 1, "ends of a batch");
    CHECK_U64(g_tx_ended, VIRTIO_NET_TX_BATCH, "frames before the end of the batch");
    CHECK_U64(used(TXQ)[1], VIRTIO_NET_TX_BATCH, "published");
    CHECK_U64(g_notify[TXQ], 1, "one notification");
    io_drain();
    CHECK_U64(g_ntx, 70, "the rest");
    CHECK_U64(g_tx_ended, 70, "frames before the end of the last batch");
    CHECK_U64(g_notify[TXQ], 2, "and its notification");
}

/* 后端每次只收得下几帧，其余的必须原样留在环里 */
static void case_tx_full(void)
{
    struct virtio_net_hdr_v1 h = { 0 };
    struct chain c;
    unsigned i;

    T_CASE("transmit: frames the back end cannot take stay in the ring, in order, until it can");
    device();
    start(F_ALL);
    g_ntx = g_tx_full = 0;
    g_tx_room = 3;
    for (i = 0; i < 8; i++) {
        c = chain(TXQ, i & 1 ? "o12 o100" : "o112");
        put(&c, 0, &h, HDR);
        frame(OTHER, 100);
        g_frame[14] = (uint8_t)i;
        put(&c, HDR, g_frame, 100);
        post(TXQ, &c);
    }
    kick(TXQ);
    CHECK_U64(g_ntx, 3, "frames taken");
    CHECK_U64(g_tx_full, 1, "attempts after the back end was full");
    CHECK_U64(g_tx_ended, 3, "frames before the end of the batch");
    CHECK_U64(used(TXQ)[1], 3, "buffers returned");
    CHECK(g_notify[TXQ] > 0, "the driver is told about the frames that were sent");

    g_tx_room = 1;
    virtio_net_tx_ready(&g_n, 0);
    io_drain();
    CHECK_U64(used(TXQ)[1], 4, "buffers returned after room for one more");
    g_tx_room = ~0u;
    virtio_net_tx_ready(&g_n, 0);
    io_drain();
    CHECK_U64(g_ntx, 8, "frames taken in the end");
    CHECK_U64(used(TXQ)[1], 8, "buffers returned in the end");
    for (i = 0; i < 8; i++)
        CHECK(g_tx_len[i] == HDR + 100 && g_tx[i][HDR + 14] == i, "position %u: %zu bytes, frame %u",
              i, g_tx_len[i], g_tx[i][HDR + 14]);

    /* 后端只通知一次，这时清掉 Bus Master 的话，重新置位之后没有别的事件会再来 */
    T_CASE("transmit: the back end has room again while Bus Master is off");
    g_tx_room = 0;
    c = chain(TXQ, "o72");
    put(&c, 0, &h, HDR);
    post(TXQ, &c);
    kick(TXQ);
    CHECK_U64(g_ntx, 8, "frames taken");
    virtio_set_dma(&g_n.vd, false);
    g_tx_room = ~0u;
    virtio_net_tx_ready(&g_n, 0);
    io_drain();
    CHECK_U64(g_ntx, 8, "frames taken without Bus Master");
    virtio_set_dma(&g_n.vd, true);
    io_drain();
    CHECK_U64(g_ntx, 9, "frames taken after Bus Master is on again");
    CHECK_U64(used(TXQ)[1], 9, "buffers returned");

    T_CASE("transmit: a reset while the back end is full");
    g_tx_room = 0;
    c = chain(TXQ, "o72");
    put(&c, 0, &h, HDR);
    post(TXQ, &c);
    kick(TXQ);
    CHECK_U64(g_ntx, 9, "frames taken");
    virtio_set_status(&g_n.vd, 0);
    g_tx_room = ~0u;
    virtio_net_tx_ready(&g_n, 0);
    io_drain();
    CHECK_U64(g_ntx, 9, "a frame of the old driver was sent after the reset");
}

static struct chain rx_post(const char *spec)
{
    struct chain c = chain(RXQ, spec);

    post(RXQ, &c);
    return c;
}

/* 驱动恰好在设备取 buffer 失败之后、打开 kick 之前补充：这次补充不会 kick，
 * 只有设备打开 kick 后的复查能看到它。单线程里排不出这个先后，所以链接时用
 * --wrap 截住 vq_kick_enable，在它生效之前补上 g_refill 描述的 buffer */
static const char *g_refill;
static struct chain g_refilled;
bool __real_vq_kick_enable(struct vq *q);

bool __wrap_vq_kick_enable(struct vq *q)
{
    if (g_refill) {
        g_refilled = rx_post(g_refill);
        g_refill = NULL;
    }
    return __real_vq_kick_enable(q);
}

/* 设备写进一个接收 buffer 的网络头 */
static struct virtio_net_hdr_v1 rx_hdr(const struct chain *c)
{
    struct virtio_net_hdr_v1 h;
    uint8_t b[HDR];

    get_in(c, b, HDR);
    memcpy(&h, b, HDR);
    return h;
}

static void case_rx_basic(void)
{
    static const size_t lens[] = { 60, 100, 1514 };
    const uint8_t *dsts[] = { MAC, BCAST, MAC };
    static uint8_t got[1600];
    struct virtio_net_hdr_v1 h, zero1 = { .num_buffers = 1 };
    struct chain c[3];
    unsigned i;

    T_CASE("receive without MRG_RXBUF: one buffer per frame, published at the batch end");
    device();
    start(F_NOMRG);
    for (i = 0; i < 3; i++)
        c[i] = rx_post("i1526");
    for (i = 0; i < 3; i++) {
        frame(dsts[i], lens[i]);
        CHECK_U64(rx(NULL, lens[i]), NETDEV_RX_DONE, "frame %u", i);
    }
    CHECK_U64(used(RXQ)[1], 0, "nothing visible before the batch ends");
    CHECK_U64(g_notify[RXQ], 0, "no interrupt yet");
    rx_end();
    CHECK_U64(used(RXQ)[1], 3, "three used entries");
    CHECK_U64(g_notify[RXQ], 1, "one interrupt for the batch");
    for (i = 0; i < 3; i++) {
        frame(dsts[i], lens[i]);
        CHECK_U64(used_id(RXQ, i), c[i].head, "frame %u: buffer", i);
        CHECK_U64(used_len(RXQ, i), HDR + lens[i], "frame %u: used len", i);
        h = rx_hdr(&c[i]);
        CHECK(!memcmp(&h, &zero1, HDR), "frame %u: header is zero except num_buffers 1", i);
        get_in(&c[i], got, sizeof(got));
        CHECK(!memcmp(got + HDR, g_frame, lens[i]), "frame %u: data", i);
        check_guards(&c[i], "rx");
    }
    rx_end();
    CHECK_U64(g_notify[RXQ], 1, "an empty batch end does not interrupt");
}

static void case_rx_mergeable(void)
{
    static uint8_t got[400];
    struct chain c[4];
    uint32_t t = 0;
    unsigned i;

    T_CASE("receive with MRG_RXBUF: a frame spans buffers, num_buffers in the first one");
    device();
    start(F_ALL);
    c[0] = rx_post("i11 i89");          /* num_buffers 的两个字节分在两段里 */
    c[1] = rx_post("i100");
    c[2] = rx_post("i30 i70");
    c[3] = rx_post("i100");
    frame(MAC, 250);
    CHECK_U64(rx(NULL, 250), NETDEV_RX_DONE, "accepted");
    rx_end();
    CHECK_U64(used(RXQ)[1], 3, "three buffers");
    CHECK_U64(used_len(RXQ, 0), 100, "first buffer full");
    CHECK_U64(used_len(RXQ, 1), 100, "second buffer full");
    CHECK_U64(used_len(RXQ, 2), 62, "rest in the third");
    for (i = 0; i < 3; i++) {
        CHECK_U64(used_id(RXQ, i), c[i].head, "buffer %u in order", i);
        t += get_in(&c[i], got + t, (uint32_t)(sizeof(got) - t));
        check_guards(&c[i], "mergeable");
    }
    CHECK_U64(rx_hdr(&c[0]).num_buffers, 3, "num_buffers");
    CHECK(!memcmp(got + HDR, g_frame, 250), "data flows across the buffers");
    frame(MAC, 60);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DONE, "next frame");
    rx_end();
    CHECK_U64(used_id(RXQ, 3), c[3].head, "uses the fourth buffer");
    CHECK_U64(rx_hdr(&c[3]).num_buffers, 1, "num_buffers 1");
}

static void case_rx_full(void)
{
    struct chain c[3];

    T_CASE("receive: not enough buffers returns FULL, gives them back and asks for a kick");
    device();
    start(F_ALL);
    c[0] = rx_post("i100");
    c[1] = rx_post("i100");
    kick(RXQ);
    CHECK_U64(g_resumes, 1, "a kick resumes the backend");
    CHECK_U64(used(RXQ)[0], VRING_USED_F_NO_NOTIFY, "then kicks are turned off");
    frame(MAC, 250);
    CHECK_U64(rx(NULL, 250), NETDEV_RX_FULL, "250 bytes do not fit in 200");
    rx_end();
    CHECK_U64(used(RXQ)[1], 0, "nothing used");
    CHECK_U64(g_notify[RXQ], 0, "no interrupt");
    CHECK_U64(used(RXQ)[0], 0, "the driver is asked to kick after refilling");
    c[2] = rx_post("i100");
    kick(RXQ);
    CHECK_U64(g_resumes, 2, "the refill resumes the backend");
    CHECK_U64(used(RXQ)[0], VRING_USED_F_NO_NOTIFY, "kicks off again");
    CHECK_U64(rx(NULL, 250), NETDEV_RX_DONE, "now it fits");
    rx_end();
    CHECK_U64(used(RXQ)[1], 3, "three buffers");
    CHECK_U64(used_id(RXQ, 0), c[0].head, "starting with the buffers given back");
    CHECK_U64(used_id(RXQ, 2), c[2].head, "and the new one");

    rx_post("i100");
    g_refill = "i200";
    CHECK_U64(rx(NULL, 250), NETDEV_RX_DONE,
              "a refill that races with turning kicks on is seen by the recheck");
    rx_end();
    CHECK_U64(used(RXQ)[1], 5, "two more buffers");
    CHECK_U64(used_id(RXQ, 4), g_refilled.head, "the second one is the racing refill");
}

/* 驱动决定要不要 kick（spec 2.7.10，Linux 的 vring_need_event）：avail idx
 * 从 old 前进到 new 时，越过了 avail_event 才 kick */
static bool need_event(uint16_t event, uint16_t new_idx, uint16_t old)
{
    return (uint16_t)(new_idx - event - 1) < (uint16_t)(new_idx - old);
}

/* Linux 驱动总会协商 EVENT_IDX，这时“请驱动 kick”写的是 used ring 末尾的
 * avail_event。环里剩下的 buffer 放不下一个帧时设备留着它们不取，请求的
 * 必须是驱动下一次补充的 kick */
static void case_rx_event_idx(void)
{
    uint16_t *a, ev;

    T_CASE("receive with EVENT_IDX: buffers left that cannot hold a frame, the refill is kicked");
    device();
    start(F_ALL | F(VIRTIO_RING_F_EVENT_IDX));
    rx_post("i100");
    frame(MAC, 250);
    CHECK_U64(rx(NULL, 250), NETDEV_RX_FULL, "250 bytes do not fit in 100");
    a = avail(RXQ);
    ev = used(RXQ)[2 + 4 * g_qsz[RXQ]];
    rx_post("i200");
    CHECK(need_event(ev, a[1], (uint16_t)(a[1] - 1)),
          "the driver kicks for the refill (avail_event %u, avail idx %u)", ev, a[1]);
    kick(RXQ);
    CHECK_U64(g_resumes, 1, "the kick resumes the backend");
    CHECK_U64(rx(NULL, 250), NETDEV_RX_DONE, "now it fits");
    rx_end();
    CHECK_U64(used(RXQ)[1], 2, "both buffers used");
}

static void case_rx_too_small(void)
{
    struct chain c;
    unsigned i;

    T_CASE("receive: a frame no buffer can hold is dropped, the buffers stay for later frames");
    device();
    start(F_NOMRG);
    c = rx_post("i100");
    frame(MAC, 200);
    CHECK_U64(rx(NULL, 200), NETDEV_RX_DROPPED, "without MRG_RXBUF one buffer must hold it");
    frame(MAC, 60);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DONE, "a small frame");
    rx_end();
    CHECK_U64(used_id(RXQ, 0), c.head, "uses the same buffer");

    start_sized(F_ALL, 8);
    for (i = 0; i < 8; i++)
        c = rx_post("i16");
    frame(MAC, 200);
    CHECK_U64(rx(NULL, 200), NETDEV_RX_DROPPED, "the whole ring holds 128 bytes");
    frame(MAC, 60);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DONE, "a small frame");
    rx_end();
    CHECK_U64(used(RXQ)[1], 5, "72 bytes in 16-byte buffers");
    CHECK_U64(vd_status(), 0xF, "device still running");
}

static void case_rx_broken(void)
{
    T_CASE("receive: readable descriptors or a mergeable buffer below 12 bytes break the queue");
    device();
    start(F_ALL);
    rx_post("o16 i100");
    frame(MAC, 60);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DROPPED, "dropped");
    CHECK(vd_status() & NEEDS_RESET, "device-readable descriptor");

    start(F_ALL);
    rx_post("i11");
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DROPPED, "dropped");
    CHECK(vd_status() & NEEDS_RESET, "mergeable buffer shorter than the header");

    start(F_NOMRG);
    rx_post("i11");
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DROPPED, "too small");
    CHECK_U64(vd_status(), 0xF, "without MRG_RXBUF a small buffer is legal");

    virtio_set_status(&g_n.vd, 0);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DROPPED, "a reset device drops");
    negotiate(F_ALL);
    CHECK_U64(rx(NULL, 60), NETDEV_RX_DROPPED, "so does one before DRIVER_OK");
}

/* 一帧拿一个 buffer 收下来，返回设备写的网络头，数据拷到 got。帧被丢弃时
 * buffer 还在环里，留给下一帧 */
static struct chain g_spare;

static enum netdev_rx_result rx_one(const struct virtio_net_hdr_v1 *h, size_t len,
                                    struct virtio_net_hdr_v1 *out, uint8_t *got)
{
    static uint8_t b[1600];
    enum netdev_rx_result r;

    if (!g_have_spare)
        g_spare = rx_post("i1600");
    g_have_spare = true;
    r = rx(h, len);
    rx_end();
    if (r != NETDEV_RX_DONE)
        return r;
    g_have_spare = false;
    get_in(&g_spare, b, sizeof(b));
    memcpy(out, b, HDR);
    memcpy(got, b + HDR, len);
    return r;
}

static void case_rx_offloads(void)
{
    struct virtio_net_hdr_v1 h = { .flags = NEEDS_CSUM | DATA_VALID, .csum_start = 34,
                                   .csum_offset = 6 };
    struct virtio_net_hdr_v1 out, g = { .flags = NEEDS_CSUM, .gso_type = VIRTIO_NET_HDR_GSO_TCPV4,
                                        .hdr_len = 54, .gso_size = 1448, .csum_start = 34,
                                        .csum_offset = 16 };
    static uint8_t got[1600];
    uint64_t off = F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_TSO4) |
                   F(VIRTIO_NET_F_GUEST_TSO6);
    uint64_t csum4 = F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_TSO4);

    T_CASE("receive offloads: the device completes checksums and drops GSO the guest refuses");
    device();
    start(F_ALL & ~off);
    frame(MAC, 200);
    g_frame[40] = 0x12;                 /* 校验和字段里预先放好的伪首部和 */
    g_frame[41] = 0x34;
    CHECK_U64(rx_one(&h, 200, &out, got), NETDEV_RX_DONE, "partial checksum");
    CHECK_U64(out.flags, 0, "flags cleared without GUEST_CSUM");
    /* 加回伪首部的和，整个范围的反码和应当是全 1 */
    CHECK_U64(ones_add(ones_sum(got + 34, 200 - 34), 0x1234), 0xFFFF, "checksum completed");
    CHECK(!memcmp(got, g_frame, 34), "bytes before csum_start untouched");
    CHECK_U64(g_n.pair[0].rx_csum_fixed, 1, "counted");
    h.flags = DATA_VALID;
    CHECK_U64(rx_one(&h, 200, &out, got), NETDEV_RX_DONE, "validated checksum");
    CHECK_U64(out.flags, 0, "DATA_VALID cleared without GUEST_CSUM");
    CHECK(!memcmp(got, g_frame, 200), "data unchanged");
    h.flags = NEEDS_CSUM;
    h.csum_start = 190;
    h.csum_offset = 16;
    CHECK_U64(rx_one(&h, 200, &out, got), NETDEV_RX_DROPPED, "checksum field outside the frame");
    /* 反码和是全 1 时取反得 0，要写成 0xFFFF：UDP 校验和为 0 表示没有校验和 */
    memset(g_frame + 34, 0, 200 - 34);
    g_frame[34] = 0xFF;
    g_frame[35] = 0xFF;
    h.csum_start = 34;
    h.csum_offset = 6;
    CHECK_U64(rx_one(&h, 200, &out, got), NETDEV_RX_DONE, "checksum that folds to zero");
    CHECK_U64((unsigned)got[40] << 8 | got[41], 0xFFFF, "written as 0xFFFF");
    CHECK_U64(rx_one(&g, 200, &out, got), NETDEV_RX_DROPPED, "GSO without GUEST_TSO4");

    start(F_ALL);
    h = (struct virtio_net_hdr_v1){ .flags = NEEDS_CSUM | DATA_VALID | 4, .csum_start = 34,
                                    .csum_offset = 6 };
    CHECK_U64(rx_one(&h, 200, &out, got), NETDEV_RX_DONE, "partial checksum");
    CHECK_U64(out.flags, NEEDS_CSUM | DATA_VALID, "passed through, RSC_INFO stripped");
    CHECK(!memcmp(got, g_frame, 200), "left for the guest to complete");
    CHECK_U64(rx_one(&g, 200, &out, got), NETDEV_RX_DONE, "TCPV4 GSO");
    CHECK_U64(out.gso_type, VIRTIO_NET_HDR_GSO_TCPV4, "gso_type");
    CHECK_U64(out.gso_size, 1448, "gso_size");
    CHECK_U64(out.hdr_len, 54, "hdr_len");
    g.gso_type = VIRTIO_NET_HDR_GSO_UDP;
    CHECK_U64(rx_one(&g, 200, &out, got), NETDEV_RX_DROPPED, "UFO never negotiated");
    g.gso_type = VIRTIO_NET_HDR_GSO_TCPV4 | VIRTIO_NET_HDR_GSO_ECN;
    CHECK_U64(rx_one(&g, 200, &out, got), NETDEV_RX_DROPPED, "ECN never negotiated");

    g.gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET,
                   &csum4, 8), VIRTIO_NET_OK, "turn TSO6 off");
    CHECK_U64(g_tun_flags, TUN_F_CSUM | TUN_F_TSO4, "TAP follows");
    CHECK_U64(rx_one(&g, 200, &out, got), NETDEV_RX_DROPPED, "TCPV6 GSO queued before the change");
}

/* 收一帧，只关心接受还是丢弃 */
static enum netdev_rx_result rx_to(const uint8_t *dst)
{
    enum netdev_rx_result r;

    frame(dst, 60);
    r = rx(NULL, 60);
    rx_end();
    return r;
}

static void table(const uint8_t (*uni)[6], uint32_t nu, const uint8_t (*multi)[6], uint32_t nm,
                  uint8_t want)
{
    static uint8_t b[4 + 70 * 6 + 4 + 70 * 6];
    uint32_t len;

    memcpy(b, &nu, 4);
    if (nu)
        memcpy(b + 4, uni, nu * 6);
    len = 4 + nu * 6;
    memcpy(b + len, &nm, 4);
    if (nm)
        memcpy(b + len + 4, multi, nm * 6);
    len += 4 + nm * 6;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET, b, len), want,
              "TABLE_SET %u unicast %u multicast", nu, nm);
}

static void case_filter(void)
{
    static uint8_t many[65][6];
    uint8_t on = 1, off = 0;
    unsigned i;

    T_CASE("receive filter: promisc after reset, own MAC, broadcast, allmulti, MAC tables");
    device();
    start(F_ALL);
    for (i = 0; i < 40; i++)
        rx_post("i1600");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "promisc after reset");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1), VIRTIO_NET_OK,
              "promisc off");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DROPPED, "foreign unicast");
    CHECK_U64(rx_to(MAC), NETDEV_RX_DONE, "own MAC");
    CHECK_U64(rx_to(BCAST), NETDEV_RX_DONE, "broadcast");
    CHECK_U64(rx_to(MCAST), NETDEV_RX_DROPPED, "multicast not in the table");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_ALLMULTI, &on, 1), VIRTIO_NET_OK,
              "allmulti on");
    CHECK_U64(rx_to(MCAST), NETDEV_RX_DONE, "allmulti");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DROPPED, "allmulti is not promisc");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_ALLMULTI, &off, 1), VIRTIO_NET_OK,
              "allmulti off");
    table(&OTHER, 1, &MCAST, 1, VIRTIO_NET_OK);
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "unicast table");
    CHECK_U64(rx_to(MCAST), NETDEV_RX_DONE, "multicast table");
    for (i = 0; i < 65; i++)
        memcpy(many[i], (const uint8_t[6]){ 0x02, 0, 0, 0, 1, (uint8_t)i }, 6);
    table(many, 65, NULL, 0, VIRTIO_NET_OK);
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "an overflowing unicast table accepts all unicast");
    CHECK_U64(rx_to(MCAST), NETDEV_RX_DROPPED, "but not multicast");
    table(NULL, 0, many, 65, VIRTIO_NET_OK);
    CHECK_U64(rx_to(MCAST), NETDEV_RX_DONE, "an overflowing multicast table");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DROPPED, "unicast table now empty");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &on, 1), VIRTIO_NET_OK,
              "promisc on");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "promisc");
    CHECK_U64(vd_status(), 0xF, "device still running");
}

static void case_mac_addr(void)
{
    const uint8_t *cfg = g_n.vd.config;
    uint8_t off = 0, gen;

    T_CASE("MAC_ADDR_SET: changes the filter and the config space, reset restores mac=");
    device();
    start(F_ALL);
    rx_post("i1600");
    rx_post("i1600");
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1);
    gen = g_n.vd.config_generation;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_ADDR_SET, OTHER, 6), VIRTIO_NET_OK,
              "set");
    CHECK(!memcmp(cfg, OTHER, 6), "config space mac");
    CHECK(g_n.vd.config_generation != gen, "config generation changed");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "new address accepted");
    CHECK_U64(rx_to(MAC), NETDEV_RX_DROPPED, "old address no longer");
    start(F_ALL);
    CHECK(!memcmp(cfg, MAC, 6), "reset restores the address from mac=");

    start(F_ALL & ~(F(VIRTIO_NET_F_CTRL_RX) | F(VIRTIO_NET_F_CTRL_MAC_ADDR)));
    rx_post("i1600");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "without CTRL_RX nothing is filtered");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1), VIRTIO_NET_ERR,
              "RX class needs CTRL_RX");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_ADDR_SET, OTHER, 6), VIRTIO_NET_ERR,
              "MAC class needs CTRL_RX");
    start(F_ALL & ~F(VIRTIO_NET_F_CTRL_MAC_ADDR));
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_ADDR_SET, OTHER, 6), VIRTIO_NET_ERR,
              "ADDR_SET needs CTRL_MAC_ADDR");
    CHECK(!memcmp(cfg, MAC, 6), "address unchanged");
}

/* 任意切分的控制命令：bytes 依次放进 spec 里设备可读的各段，ack 在最后一段 */
static uint8_t ctrl_raw(const char *spec, const void *bytes, uint32_t len)
{
    struct chain c = chain(CTRLQ, spec);
    uint16_t u = used(CTRLQ)[1];

    put(&c, 0, bytes, len);
    *c.p[c.n - 1] = 0xAA;
    post(CTRLQ, &c);
    kick(CTRLQ);
    CHECK_U64(used(CTRLQ)[1], (uint16_t)(u + 1), "%s: returned", spec);
    CHECK_U64(used_len(CTRLQ, u), 1, "%s: used len is the ack byte", spec);
    return *c.p[c.n - 1];
}

static void case_ctrl(void)
{
    /* TABLE_SET：1 个单播（OTHER）、0 个组播，命令头加数据共 2 + 4 + 6 + 4 字节 */
    static const uint8_t ts[] = { VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET,
                                  1, 0, 0, 0, 0x52, 0x54, 0x00, 0x99, 0x99, 0x99, 0, 0, 0, 0, 0 };
    static const uint8_t two[] = { VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET,
                                   2, 0, 0, 0, 1, 2, 3, 4, 5, 6, 0, 0, 0, 0 };
    /* 单播表合法（0 项），组播表声明 5 项却没有数据 */
    static const uint8_t half[] = { VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_TABLE_SET,
                                    0, 0, 0, 0, 5, 0, 0, 0 };
    uint64_t v;
    uint8_t b2[2] = { 0, 0 }, off = 0;

    T_CASE("control queue: any split, malformed commands get ERR and change nothing");
    device();
    start(F_ALL);
    rx_post("i1600");
    rx_post("i1600");
    ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1);
    CHECK_U64(ctrl_raw("o1 o3 o2 o5 o5 i1", ts, 16), VIRTIO_NET_OK, "TABLE_SET split anyhow");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "table applied");
    CHECK_U64(ctrl_raw("o16 i1", two, 16), VIRTIO_NET_ERR, "2 entries, data for 1");
    CHECK_U64(ctrl_raw("o17 i1", ts, 17), VIRTIO_NET_ERR, "a trailing byte");
    CHECK_U64(ctrl_raw("o10 i1", half, 10), VIRTIO_NET_ERR,
              "a valid unicast list followed by a truncated multicast list");
    CHECK_U64(rx_to(OTHER), NETDEV_RX_DONE, "the old table is still there");
    CHECK_U64(ctrl_raw("o1 i1", ts, 1), VIRTIO_NET_ERR, "shorter than class and command");
    CHECK_U64(ctrl_raw("i1", ts, 0), VIRTIO_NET_ERR, "nothing at all");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, b2, 2), VIRTIO_NET_ERR,
              "PROMISC with two bytes");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_ALLUNI, &off, 1), VIRTIO_NET_ERR,
              "ALLUNI needs CTRL_RX_EXTRA");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, 7, NULL, 0), VIRTIO_NET_ERR, "unknown MAC command");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_VLAN, VIRTIO_NET_CTRL_VLAN_ADD, b2, 2), VIRTIO_NET_ERR,
              "VLAN class not offered");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MAC, VIRTIO_NET_CTRL_MAC_ADDR_SET, OTHER, 5), VIRTIO_NET_ERR,
              "ADDR_SET with 5 bytes");

    v = F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_TSO4);
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 4),
              VIRTIO_NET_ERR, "offloads with 4 bytes");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, 1, &v, 8), VIRTIO_NET_ERR, "unknown command");
    v = F(VIRTIO_NET_F_GUEST_TSO4);
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 8),
              VIRTIO_NET_ERR, "TSO without GUEST_CSUM");
    v = F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_ECN);
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 8),
              VIRTIO_NET_ERR, "ECN was not negotiated");
    CHECK_U64(g_tun_flags, TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6, "TAP unchanged");
    v = 0;
    g_offload_fail = true;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 8),
              VIRTIO_NET_ERR, "the TAP refuses");
    g_offload_fail = false;
    CHECK_U64(g_n.guest_offloads, F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_GUEST_TSO4) |
              F(VIRTIO_NET_F_GUEST_TSO6), "guest offloads unchanged");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 8),
              VIRTIO_NET_OK, "all off");
    CHECK_U64(g_tun_flags, 0, "TAP off");
    CHECK_U64(vd_status(), 0xF, "device still running");

    start(F_ALL & ~F(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS));
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET, &v, 8),
              VIRTIO_NET_ERR, "needs CTRL_GUEST_OFFLOADS");

    start(F_ALL);
    {
        struct chain c = chain(CTRLQ, "o3");

        put(&c, 0, ts, 3);
        post(CTRLQ, &c);
        kick(CTRLQ);
    }
    CHECK(vd_status() & NEEDS_RESET, "a command without an ack byte breaks the queue");
}

/* ------------------------------------------------------------------ */
/* 多队列                                                              */
/* ------------------------------------------------------------------ */

#define F_MQ   (F_ALL | F(VIRTIO_NET_F_MQ))

static uint8_t pairs_set(uint16_t n)
{
    uint16_t v = htole16(n);

    return ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET, &v, sizeof(v));
}

static struct chain rx_post_q(unsigned pair, const char *spec)
{
    struct chain c = chain(2 * pair, spec);

    post(2 * pair, &c);
    return c;
}

static void case_mq_config(void)
{
    struct virtio_dev *vd = &g_n.vd;
    const uint8_t *cfg;
    uint64_t offered;

    T_CASE("multiqueue: N pairs offer MQ and max_virtqueue_pairs, 2N+1 queues, MQ needs CTRL_VQ");
    g_pairs = 4;
    g_setq_calls = 0;
    device();
    cfg = vd->config;
    CHECK_U64(vd->nr_queues, 9, "4 pairs and a control queue");
    CHECK_U64(vd->config_len, 10, "config ends after max_virtqueue_pairs");
    CHECK_U64(cfg[8] | cfg[9] << 8, 4, "max_virtqueue_pairs");
    offered = virtio_get_device_features(vd, 0) | (uint64_t)virtio_get_device_features(vd, 1) << 32;
    CHECK(offered & F(VIRTIO_NET_F_MQ), "MQ offered");
    CHECK_U64(g_n.pairs, 1, "one pair before the driver asks for more");
    negotiate(F(VIRTIO_NET_F_MQ));
    CHECK(!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK), "MQ without CTRL_VQ refused");
    virtio_set_status(vd, 0);
    negotiate(F_MQ);
    CHECK_U64(vd->status, 0xB, "MQ with CTRL_VQ accepted");
    virtio_set_status(vd, 0);
    g_pairs = 1;
}

static void case_mq_ctrl(void)
{
    uint8_t one = 1, off = 0;
    unsigned calls;

    T_CASE("multiqueue: the control queue moves to 2N with MQ, VQ_PAIRS_SET moves the TAP queues");
    g_pairs = 4;
    device();
    start(F_MQ);
    CHECK_U64(CTRLQ, 8, "control queue index");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1), VIRTIO_NET_OK,
              "a command on queue 8");
    CHECK_U64(pairs_set(4), VIRTIO_NET_OK, "4 pairs");
    CHECK_U64(g_n.pairs, 4, "pairs");
    CHECK_U64(g_tap_queues, 4, "TAP queues");
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "2 pairs");
    CHECK_U64(g_tap_queues, 2, "TAP queues follow");
    CHECK_U64(pairs_set(0), VIRTIO_NET_ERR, "0 pairs");
    CHECK_U64(pairs_set(5), VIRTIO_NET_ERR, "more than max_virtqueue_pairs");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET, &one, 1), VIRTIO_NET_ERR,
              "one byte of data");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_RSS_CONFIG, &one, 1), VIRTIO_NET_ERR,
              "RSS was not offered");
    CHECK_U64(g_n.pairs, 2, "refused commands change nothing");
    CHECK_U64(g_tap_queues, 2, "TAP unchanged");

    g_setq_fail = true;
    calls = g_setq_calls;
    CHECK_U64(pairs_set(3), VIRTIO_NET_ERR, "the TAP refuses");
    g_setq_fail = false;
    CHECK_U64(g_n.pairs, 2, "pairs unchanged");
    CHECK_U64(g_setq_calls - calls, 2, "the TAP is put back to the old count");
    CHECK_U64(vd_status(), 0xF, "device still running");

    virtio_set_status(&g_n.vd, 0);
    CHECK_U64(g_n.pairs, 1, "reset: one pair");
    CHECK_U64(g_tap_queues, 1, "reset: one TAP queue");

    T_CASE("multiqueue: without MQ the control queue stays at 2 and VQ_PAIRS_SET is refused");
    start(F_ALL);
    CHECK_U64(CTRLQ, 2, "control queue index");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &off, 1), VIRTIO_NET_OK,
              "a command on queue 2");
    CHECK_U64(pairs_set(2), VIRTIO_NET_ERR, "VQ_PAIRS_SET needs MQ");
    CHECK_U64(g_n.pairs, 1, "still one pair");
    g_pairs = 1;
}

static void case_mq_threads(void)
{
    static struct event_loop loop[3];
    struct event_loop *const loops[2] = { &loop[1], &loop[2] };
    const uint64_t none = 0;
    uint8_t *raw;
    unsigned i, bad;

    T_CASE("multiqueue: both queues of a pair on one thread, the pairs in turn");
    g_pairs = 4;
    memset(&g_n, 0, sizeof(g_n));
    g_nd.nr_queues = 4;
    virtio_net_init(&g_n, "net", &g_nd, MAC);
    CHECK_U64(g_n.vd.nr_groups, 4, "one group per pair");
    virtio_spread_groups(&g_n.vd, loops, 2);
    for (i = 0; i < 8; i++)
        CHECK(g_n.vd.queues[i].group == &g_n.vd.groups[i / 2] &&
              g_n.vd.queues[i].group->loop == loops[i / 2 % 2], "queue %u", i);
    CHECK(!g_n.vd.queues[8].group, "the control queue has no group");

    T_CASE("multiqueue: commands that change the device run while every pair is stopped");
    device();
    start(F_MQ);
    g_check_paused = true;
    CHECK_U64(pairs_set(4), VIRTIO_NET_OK, "VQ_PAIRS_SET");
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET,
                   &none, 8), VIRTIO_NET_OK, "offloads with MQ");
    g_check_paused = false;
    /* 没协商 MQ 时控制队列是 2 号，而它平时属于第二对 */
    start(F_ALL);
    g_check_paused = true;
    i = g_offload_calls;
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_GUEST_OFFLOADS, VIRTIO_NET_CTRL_GUEST_OFFLOADS_SET,
                   &none, 8), VIRTIO_NET_OK, "offloads without MQ");
    g_check_paused = false;
    CHECK_U64(g_offload_calls - i, 1, "the check ran");
    CHECK_U64(g_unlocked, 0, "locks that were not held");

    T_CASE("multiqueue: a pair sends and receives while another one is in use");
    start(F_MQ);
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "2 pairs");
    io_drain();
    memset(&g_n.pair[0], 0x5A, sizeof(g_n.pair[0]));
    virtio_queue_lock(&g_n.vd, 0);
    {
        struct virtio_net_hdr_v1 h = { 0 };
        struct chain t = chain(3, "o12 o60");

        rx_post_q(1, "i1600");
        frame(MAC, 60);
        put(&t, 0, &h, HDR);
        put(&t, HDR, g_frame, 60);
        post(3, &t);
        kick(3);
        CHECK_U64(used(3)[1], 1, "sent");
        CHECK_U64(rx_q(1, NULL, 60), NETDEV_RX_DONE, "received");
        virtio_net_rx_batch_end(&g_n, 1);
        CHECK_U64(used(2)[1], 1, "published");
    }
    virtio_queue_unlock(&g_n.vd, 0);
    raw = (uint8_t *)&g_n.pair[0];
    for (i = bad = 0; i < sizeof(g_n.pair[0]); i++)
        bad += raw[i] != 0x5A;
    CHECK_U64(bad, 0, "bytes of the other pair's memory changed");
    g_pairs = 1;
}

static void case_mq_datapath(void)
{
    struct chain c[4];
    unsigned k, notified;

    T_CASE("multiqueue: TX queue k leaves on TAP queue k, TAP queue k fills RX queue k");
    g_pairs = 4;
    device();
    start(F_MQ);
    for (k = 0; k < 4; k++)
        c[k] = rx_post_q(k, "i1600");
    frame(MAC, 60);
    CHECK_U64(rx_q(1, NULL, 60), NETDEV_RX_DROPPED, "after reset only the first pair receives");
    CHECK_U64(pairs_set(4), VIRTIO_NET_OK, "4 pairs");
    for (k = 0; k < 4; k++) {
        struct virtio_net_hdr_v1 h = { 0 };
        struct chain t = chain(2 * k + 1, "o12 o60");

        frame(BCAST, 60);
        put(&t, 0, &h, HDR);
        put(&t, HDR, g_frame, 60);
        post(2 * k + 1, &t);
        kick(2 * k + 1);
        CHECK_U64(g_tx_q[k], k, "frame from TX queue %u", 2 * k + 1);
        CHECK_U64(used(2 * k + 1)[1], 1, "TX queue %u returned the buffer", 2 * k + 1);
    }
    memset(g_notify, 0, sizeof(g_notify));
    frame(MAC, 60);
    CHECK_U64(rx_q(2, NULL, 60), NETDEV_RX_DONE, "a frame from TAP queue 2");
    virtio_net_rx_batch_end(&g_n, 2);
    for (k = 0, notified = 0; k < 4; k++)
        notified |= (used(2 * k)[1] ? 1u : 0u) << k | (g_notify[2 * k] ? 0x10u : 0u) << k;
    CHECK_U64(notified, 0x44, "only RX queue 4 used and notified");
    CHECK_U64(used_id(4, 0), c[2].head, "the buffer of RX queue 4");

    T_CASE("multiqueue: after VQ_PAIRS_SET frames for unused pairs are dropped, TX still drains");
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "2 pairs");
    CHECK_U64(rx_q(3, NULL, 60), NETDEV_RX_DROPPED, "TAP queue 3 is beyond the pairs in use");
    CHECK_U64(used(6)[1], 0, "RX queue 6 untouched");
    CHECK_U64(rx_q(1, NULL, 60), NETDEV_RX_DONE, "TAP queue 1 still receives");
    virtio_net_rx_batch_end(&g_n, 1);
    CHECK_U64(used(2)[1], 1, "RX queue 2 used");
    {
        struct virtio_net_hdr_v1 h = { 0 };
        struct chain t = chain(7, "o12 o60");
        unsigned before = g_ntx;

        put(&t, 0, &h, HDR);
        put(&t, HDR, g_frame, 60);
        post(7, &t);
        kick(7);
        CHECK_U64(g_ntx - before, 1, "a frame queued on TX queue 7 is still sent");
        CHECK_U64(g_tx_q[g_ntx - 1], 3, "from TAP queue 3");
    }

    T_CASE("multiqueue: a refill kick on RX queue 2k resumes TAP queue k");
    g_resumed_q = ~0u;
    kick(2);
    CHECK_U64(g_resumed_q, 1, "RX queue 2 resumes TAP queue 1");
    g_pairs = 1;
}


/* RSS_CONFIG 命令的数据。table 有 n 项，n 不是 2 的幂时设备必须拒绝 */
static uint32_t rss_cmd(uint8_t *b, uint32_t types, uint16_t unclassified, const uint16_t *table,
                        unsigned n, uint16_t max_tx, unsigned key_len)
{
    struct { uint32_t types; uint16_t mask, unclassified; } h = {
        types, (uint16_t)(n - 1), unclassified };
    uint8_t *p = b;

    memcpy(p, &h, 8);
    p += 8;
    memcpy(p, table, 2 * n);
    p += 2 * n;
    memcpy(p, &max_tx, 2);
    p += 2;
    *p++ = (uint8_t)key_len;
    memcpy(p, ms_key, key_len > 40 ? 40 : key_len);
    return (uint32_t)(p + key_len - b);
}

static uint8_t rss_config(uint32_t types, uint16_t unclassified, const uint16_t *table, unsigned n,
                          uint16_t max_tx, unsigned key_len)
{
    static uint8_t b[600];
    uint32_t len = rss_cmd(b, types, unclassified, table, n, max_tx, key_len);

    return ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_RSS_CONFIG, b, len);
}

static uint8_t hash_config(uint32_t types, unsigned key_len, uint32_t cut)
{
    /* reserved 不是 0：Linux 把队列对数写在里面 */
    uint8_t b[60] = { [4] = 4, [12] = (uint8_t)key_len };

    memcpy(b, &types, 4);
    memcpy(b + 13, ms_key, 40);
    return ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_HASH_CONFIG, b, 13 + key_len - cut);
}

#define F_RSS (F_ALL | F(VIRTIO_NET_F_MQ) | F(VIRTIO_NET_F_RSS))
#define F_HR  (F_ALL | F(VIRTIO_NET_F_HASH_REPORT))
#define ALL_TYPES 0x3Fu

static void rss_device(unsigned pairs, bool rss, bool hash)
{
    g_pairs = pairs;
    g_offer_rss = rss;
    g_offer_hash = hash;
    device();
}

static void rss_done(void)
{
    g_pairs = 1;
    g_offer_rss = g_offer_hash = false;
}

static void case_rss_offer(void)
{
    struct virtio_dev *vd = &g_n.vd;
    const uint8_t *cfg;
    uint32_t types;

    T_CASE("RSS: the config space gives key size, table length and hash types, RSS needs CTRL_VQ");
    rss_device(4, true, false);
    cfg = vd->config;
    CHECK_U64(vd->config_len, 24, "config ends after supported_hash_types");
    CHECK_U64(cfg[17], 40, "rss_max_key_size");
    CHECK_U64(cfg[18] | cfg[19] << 8, 128, "rss_max_indirection_table_length");
    memcpy(&types, cfg + 20, 4);
    CHECK_U64(types, ALL_TYPES, "supported_hash_types");
    CHECK_U64(virtio_get_device_features(vd, 1) >> (VIRTIO_NET_F_HASH_REPORT - 32) & 9, 8,
              "RSS offered, HASH_REPORT not");
    negotiate(F(VIRTIO_NET_F_RSS));
    CHECK(!(vd->status & VIRTIO_CONFIG_S_FEATURES_OK), "RSS without CTRL_VQ refused");
    virtio_set_status(vd, 0);
    rss_device(1, false, true);
    cfg = vd->config;
    CHECK_U64(vd->config_len, 24, "config with hash=on only");
    CHECK_U64(cfg[18] | cfg[19] << 8, 0, "no table without RSS");
    CHECK_U64(virtio_get_device_features(vd, 1) >> (VIRTIO_NET_F_HASH_REPORT - 32) & 9, 1,
              "HASH_REPORT offered, RSS not");
    rss_done();
}

static void case_rss_config(void)
{
    static const uint16_t table[8] = { 0, 1, 2, 1, 0, 1, 2, 1 }, low[4] = { 1, 0, 1, 0 };
    struct rss_config want = { 0 };

    T_CASE("RSS_CONFIG: the TAP gets types, table and key, the queues cover the highest entry");
    rss_device(4, true, false);
    start(F_RSS & ~F(VIRTIO_NET_F_MQ));
    CHECK_U64(CTRLQ, 8, "RSS alone puts the control queue at 2N");
    CHECK(!g_steer_on, "no rules before a command");
    g_steer_lost = 0;
    CHECK_U64(rss_config(0x12, 0, table, 8, 4, 40), VIRTIO_NET_OK, "accepted");
    CHECK(g_steer_on, "rules set");
    CHECK_U64(g_steer.hash_types, 0x12, "types");
    CHECK_U64(g_steer.table_mask, 7, "mask");
    CHECK_U64(g_steer.unclassified, 0, "unclassified");
    CHECK(!memcmp(g_steer.table, table, sizeof(table)), "table");
    rss_set_key(&want, ms_key, 40);
    CHECK(!memcmp(g_steer.toeplitz, want.toeplitz, sizeof(want.toeplitz)), "key");
    CHECK_U64(g_tap_queues, 3, "TAP queues: the table uses 0 to 2");
    CHECK_U64(g_n.pairs, 3, "pairs");
    CHECK_U64(rss_config(0x3F, 3, low, 4, 1, 40), VIRTIO_NET_OK, "frames without a hash go to 3");
    CHECK_U64(g_tap_queues, 4, "the queue for them counts too");
    CHECK_U64(rss_config(0x3F, 0, low, 4, 4, 10), VIRTIO_NET_OK, "a short key");
    memset(&want, 0, sizeof(want));
    rss_set_key(&want, ms_key, 10);
    CHECK(!memcmp(g_steer.toeplitz, want.toeplitz, sizeof(want.toeplitz)), "padded with zeros");
    CHECK_U64(g_tap_queues, 2, "fewer queues");
    CHECK_U64(rss_config(0, 0, table, 1, 4, 0), VIRTIO_NET_OK, "one entry, no types, no key");
    CHECK_U64(g_tap_queues, 1, "one queue");
    CHECK_U64(g_steer_lost, 0, "times the rules named a detached queue");
}

static void case_rss_refused(void)
{
    static const uint16_t table[256] = { 0, 1, 0, 1 }, far[4] = { 0, 1, 4, 1 };
    unsigned calls, i;
    uint8_t b[600];
    uint32_t len;

    T_CASE("RSS_CONFIG: every malformed command gets ERR and changes nothing");
    rss_device(4, true, false);
    start(F_RSS);
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 40), VIRTIO_NET_OK, "a good one first");
    calls = g_steer_calls;
    CHECK_U64(rss_config(0x40, 0, table, 4, 4, 40), VIRTIO_NET_ERR, "a type not offered");
    CHECK_U64(rss_config(0x3F, 0, table, 3, 4, 40), VIRTIO_NET_ERR, "3 entries");
    CHECK_U64(rss_config(0x3F, 0, table, 256, 4, 40), VIRTIO_NET_ERR, "256 entries");
    CHECK_U64(rss_config(0x3F, 0, far, 4, 4, 40), VIRTIO_NET_ERR, "an entry beyond the pairs");
    CHECK_U64(rss_config(0x3F, 4, table, 4, 4, 40), VIRTIO_NET_ERR, "unclassified beyond them");
    CHECK_U64(rss_config(0x3F, 0, table, 4, 0, 40), VIRTIO_NET_ERR, "no transmit queue");
    CHECK_U64(rss_config(0x3F, 0, table, 4, 5, 40), VIRTIO_NET_ERR, "5 transmit queues of 4");
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 41), VIRTIO_NET_ERR, "a key of 41 bytes");
    len = rss_cmd(b, 0x3F, 0, table, 4, 4, 40);
    for (i = 1; i < len; i++)
        if (ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_RSS_CONFIG, b, i) != VIRTIO_NET_ERR)
            break;
    CHECK_U64(i, len, "every shorter length is refused");
    CHECK_U64(g_steer_calls, calls, "the TAP was never asked");
    CHECK_U64(g_tap_queues, 2, "queues unchanged");
    /* Linux 发的命令带着结构体末尾的对齐填充 */
    CHECK_U64(ctrl(VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_RSS_CONFIG, b, len + 1), VIRTIO_NET_OK,
              "a byte of padding after the key");

    T_CASE("RSS_CONFIG: when the TAP refuses, the rules before stay in force");
    g_steer_lost = 0;
    g_setq_fail = true;
    CHECK_U64(rss_config(0x3F, 3, table, 4, 4, 40), VIRTIO_NET_ERR, "more queues refused");
    /* 减少队列时规则先换，队列后摘，所以失败时规则已经换过了 */
    CHECK_U64(rss_config(0x12, 0, table, 1, 4, 40), VIRTIO_NET_ERR, "fewer queues refused");
    CHECK_U64(g_steer.hash_types, 0x3F, "the old rules are back in the TAP");
    g_setq_fail = false;
    g_steer_fail = true;
    CHECK_U64(rss_config(0x3F, 3, table, 4, 4, 40), VIRTIO_NET_ERR, "rules refused");
    g_steer_fail = false;
    CHECK(g_n.rss_on && g_n.pairs == 2 && g_n.rss.unclassified == 0, "device state unchanged");
    CHECK(g_steer_on && g_tap_queues == 2 && g_steer.unclassified == 0, "TAP state unchanged");
    CHECK_U64(g_steer_lost, 0, "times the rules named a detached queue");
}

static void case_rss_last_command(void)
{
    static const uint16_t table[4] = { 0, 3, 0, 3 };

    T_CASE("the last MQ command decides how frames are steered, reset goes back to one queue");
    rss_device(4, true, true);
    start(F_RSS | F(VIRTIO_NET_F_HASH_REPORT));
    g_steer_lost = 0;
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 40), VIRTIO_NET_OK, "RSS");
    CHECK_U64(pairs_set(2), VIRTIO_NET_OK, "then VQ_PAIRS_SET");
    CHECK(!g_steer_on && !g_n.rss_on, "automatic steering");
    CHECK_U64(g_tap_queues, 2, "over 2 queues");
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 40), VIRTIO_NET_OK, "RSS again");
    CHECK(g_steer_on && g_tap_queues == 4, "rules again");
    CHECK_U64(hash_config(0x3F, 40, 0), VIRTIO_NET_OK, "then HASH_CONFIG");
    CHECK(!g_steer_on && !g_n.rss_on, "automatic steering");
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 40), VIRTIO_NET_OK, "RSS again");
    virtio_set_status(&g_n.vd, 0);
    CHECK(!g_steer_on && !g_n.rss_on, "reset: no rules");
    CHECK_U64(g_tap_queues, 1, "reset: one queue");
    CHECK_U64(g_n.rss.hash_types, 0, "reset: no hash types");
    CHECK_U64(g_steer_lost, 0, "times the rules named a detached queue");

    T_CASE("RSS_CONFIG and HASH_CONFIG each need their own feature");
    start(F_MQ);
    CHECK_U64(rss_config(0x3F, 0, table, 4, 4, 40), VIRTIO_NET_ERR, "RSS_CONFIG");
    CHECK_U64(hash_config(0x3F, 40, 0), VIRTIO_NET_ERR, "HASH_CONFIG");
    start(F_RSS & ~F(VIRTIO_NET_F_MQ));
    CHECK_U64(pairs_set(2), VIRTIO_NET_ERR, "VQ_PAIRS_SET without MQ");
    CHECK(!g_steer_on && g_tap_queues == 1, "nothing changed");
    rss_done();
}

/* 收一个 rss_frames.h 的帧，返回 guest 看到的 20 字节网络头，*same 说明数据完整 */
static struct virtio_net_rx_hdr rx_hashed(const struct frame *f, bool *same)
{
    struct chain c = rx_post("i1600");
    struct virtio_net_rx_hdr h;
    static uint8_t got[1600];

    memcpy(g_frame, f->b, f->len);
    CHECK_U64(rx(NULL, f->len), NETDEV_RX_DONE, "received");
    rx_end();
    get_in(&c, got, sizeof(got));
    memcpy(&h, got, sizeof(h));
    *same = !memcmp(got + sizeof(h), f->b, f->len) &&
            used_len(RXQ, used(RXQ)[1] - 1u) == sizeof(h) + f->len;
    return h;
}

static void case_hash_report(void)
{
    static const uint8_t addrs[8] = { 66, 9, 149, 187, 161, 142, 100, 80 };
    static const uint8_t ports[4] = { 0x0A, 0xEA, 0x06, 0xE6 };     /* 2794, 1766 */
    struct frame tcp = ipv4(0, 6, addrs, ports, 0, 0), arp = ether(0x0806, 0);
    struct virtio_net_rx_hdr h;
    struct chain t;
    uint8_t zero[20] = { 0 };
    bool same;

    arp.len = 60;
    T_CASE("HASH_REPORT: the header is 20 bytes and carries the hash and its type");
    rss_device(1, false, true);
    start(F_HR);
    h = rx_hashed(&tcp, &same);
    CHECK(same, "frame after the 20 byte header");
    CHECK_U64(h.hash_report, VIRTIO_NET_HASH_REPORT_NONE, "no hash before HASH_CONFIG");
    CHECK_U64(h.hash_value, 0, "value");
    CHECK_U64(hash_config(ALL_TYPES, 40, 0), VIRTIO_NET_OK, "HASH_CONFIG");
    h = rx_hashed(&tcp, &same);
    CHECK(same, "frame after the 20 byte header");
    CHECK_U64(h.hash_report, VIRTIO_NET_HASH_REPORT_TCPv4, "type");
    CHECK_U64(h.hash_value, 0x51ccc178, "the value of the published test vector");
    CHECK_U64(h.h.num_buffers, 1, "num_buffers");
    CHECK_U64(hash_config(VIRTIO_NET_RSS_HASH_TYPE_IPv4, 40, 0), VIRTIO_NET_OK, "addresses only");
    h = rx_hashed(&tcp, &same);
    CHECK_U64(h.hash_report, VIRTIO_NET_HASH_REPORT_IPv4, "type");
    CHECK_U64(h.hash_value, 0x323e8fc2, "the value of the published test vector");
    h = rx_hashed(&arp, &same);
    CHECK_U64(h.hash_report, VIRTIO_NET_HASH_REPORT_NONE, "ARP has no hash");
    CHECK_U64(h.hash_value, 0, "value");

    T_CASE("HASH_CONFIG: a wrong length, a long key or an unknown type gets ERR");
    CHECK_U64(hash_config(ALL_TYPES, 40, 1), VIRTIO_NET_ERR, "key cut short");
    CHECK_U64(hash_config(ALL_TYPES, 41, 0), VIRTIO_NET_ERR, "key of 41 bytes");
    CHECK_U64(hash_config(0x40, 40, 0), VIRTIO_NET_ERR, "type not offered");
    h = rx_hashed(&tcp, &same);
    CHECK_U64(h.hash_report, VIRTIO_NET_HASH_REPORT_IPv4, "the configuration before stays");

    T_CASE("HASH_REPORT: the transmit header is 20 bytes too, a shorter one breaks the queue");
    frame(OTHER, 60);
    t = chain(TXQ, "o20 o60");
    put(&t, 0, zero, 20);
    put(&t, 20, g_frame, 60);
    post(TXQ, &t);
    kick(TXQ);
    CHECK_U64(g_tx_len[0], HDR + 60, "header for the TAP and the frame");
    CHECK(!memcmp(g_tx[0] + HDR, g_frame, 60), "frame");
    t = chain(TXQ, "o19");
    post(TXQ, &t);
    kick(TXQ);
    CHECK(vd_status() & VIRTIO_CONFIG_S_NEEDS_RESET, "19 bytes");
    rss_done();
}

static void case_device_opts(void)
{
    static const char *const bad[] = { "mac=52:54:00:12:34:56", "netdev=n0,mac=01:00:5e:00:00:01",
                                       "netdev=n0,mac=52:54:00:12:34" };
    struct opts o;
    void *dev = NULL;
    unsigned i;

    T_CASE("--device virtio-net-pci: netdev is required, mac is checked");
    for (i = 0; i < 3; i++) {
        CHECK_U64(opts_parse(&o, "--device", bad[i], NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_ERR_INVAL, "%s", bad[i]);
        opts_free(&o);
    }
    CHECK_U64(opts_parse(&o, "--device", "netdev=n0", NULL), VMM_OK, "parse");
    CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_OK, "defaults");
    opts_free(&o);

    T_CASE("--device virtio-net-pci: a netdev with more queues than pairs fit is refused");
    {
        static struct netdev big;
        struct vmm_device d = { .dev = dev, .net = &big };
        struct vmm_attach_ctx ctx = { .vm = &g_vm };

        strcpy(big.id, "n0");
        big.nr_queues = VIRTIO_NET_MAX_PAIRS + 1;
        CHECK_U64(virtio_net_pci_device_type.attach(&d, &ctx), VMM_ERR_INVAL, "attach");
        CHECK(strstr(g_last_log, "at most"), "log: %s", g_last_log);
    }
    free(dev);

    T_CASE("iothreads=: the TAP queues move with the pairs; refused with vhost=on and vdpa=");
    {
        static struct event_loop loop;
        struct event_loop *loops[1] = { &loop };
        static struct netdev nd = { .nr_queues = 2 };
        struct vmm_attach_ctx ctx = { .vm = &g_vm };
        struct vmm_device d = { .net = &nd, .iothreads = loops, .nr_iothreads = 1 };

        CHECK_U64(opts_parse(&o, "--device", "vdpa=d,iothreads=a", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_ERR_INVAL, "vdpa=");
        opts_free(&o);
        CHECK_U64(opts_parse(&o, "--device", "netdev=n0", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_OK, "create");
        opts_free(&o);
        d.dev = dev;
        virtio_net_pci_device_type.attach(&d, &ctx);
        CHECK(g_tap_loops == loops && g_nr_tap_loops == 1, "the TAP queues stay behind");
        nd.vhost = true;
        CHECK_U64(virtio_net_pci_device_type.attach(&d, &ctx), VMM_ERR_INVAL, "vhost=on");
        CHECK(strstr(g_last_log, "does not process the queues"), "log: %s", g_last_log);
        free(dev);
    }

    T_CASE("--device virtio-net-pci,packed=on: a vhost=on netdev is refused");
    {
        static struct netdev vh = { .nr_queues = 1, .vhost = true };
        struct vmm_attach_ctx ctx = { .vm = &g_vm };
        struct vmm_device d = { .net = &vh };

        strcpy(vh.id, "n0");
        g_packed = true;
        CHECK_U64(opts_parse(&o, "--device", "netdev=n0", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_OK, "create");
        opts_free(&o);
        g_packed = false;
        d.dev = dev;
        CHECK_U64(virtio_net_pci_device_type.attach(&d, &ctx), VMM_ERR_INVAL, "attach");
        CHECK(strstr(g_last_log, "split virtqueues"), "log: %s", g_last_log);
        free(dev);
    }

    T_CASE("rss=on needs queues=, hash=on needs vhost=off, vdpa= takes neither");
    {
        static struct netdev one = { .nr_queues = 1 }, vh = { .nr_queues = 2, .vhost = true };
        struct vmm_attach_ctx ctx = { .vm = &g_vm };
        struct vmm_device d = { .net = &one };

        CHECK_U64(opts_parse(&o, "--device", "netdev=n0,rss=on", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_OK, "create");
        opts_free(&o);
        d.dev = dev;
        CHECK_U64(virtio_net_pci_device_type.attach(&d, &ctx), VMM_ERR_INVAL, "one queue");
        CHECK(strstr(g_last_log, "more than one queue"), "log: %s", g_last_log);
        free(dev);
        CHECK_U64(opts_parse(&o, "--device", "netdev=n0,hash=on", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_OK, "create");
        opts_free(&o);
        d.dev = dev;
        d.net = &vh;
        CHECK_U64(virtio_net_pci_device_type.attach(&d, &ctx), VMM_ERR_INVAL, "vhost=on");
        CHECK(strstr(g_last_log, "does not fill in the hash"), "log: %s", g_last_log);
        free(dev);
        CHECK_U64(opts_parse(&o, "--device", "vdpa=d,rss=on", NULL), VMM_OK, "parse");
        CHECK_U64(virtio_net_pci_device_type.create(&o, &dev), VMM_ERR_INVAL, "vdpa=");
        opts_free(&o);
    }
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜处理写成死循环，正常不到一秒 */
    alarm(30);
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");

    case_config();
    case_no_offload_backend();
    case_tx();
    case_tx_refused();
    case_tx_broken();
    case_tx_batch();
    case_tx_full();
    case_rx_basic();
    case_rx_mergeable();
    case_rx_full();
    case_rx_event_idx();
    case_rx_too_small();
    case_rx_broken();
    case_rx_offloads();
    case_filter();
    case_mac_addr();
    case_ctrl();
    case_mq_config();
    case_mq_ctrl();
    case_mq_datapath();
    case_mq_threads();
    case_rss_offer();
    case_rss_config();
    case_rss_refused();
    case_rss_last_command();
    case_hash_report();
    case_device_opts();
    return T_SUMMARY();
}
