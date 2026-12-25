/* tests/unit/virtio_driver.h — 设备单元测试里的 guest 一侧：内存、transport 和驱动
 *
 * 链接真实的设备、virtio.c 和 virtqueue，其余换成桩：guest 内存是一个数组，transport
 * 只给通知计数，g_drv_irqfd 是它给所有队列的 irqfd，事件循环由用例调用 drv_io_run() 手动
 * 驱动一轮。用例这样扮演驱动：
 *
 *   drv_attach(&dev->vd)          代替 transport 接上设备，只做一次
 *   drv_start(&dev->vd, feat)     复位、协商、启用全部队列。描述符从头用起
 *   c = drv_post(qi, "o56 i16")   放一条 chain，返回两个方向的 buffer
 *   drv_run(&dev->vd, qi)         kick，直到设备没有事可做
 *
 * 环和描述符表是循环使用的：设备还没有还回来的描述符，每个队列不能超过它的 Queue Size。
 */
#ifndef TEST_VIRTIO_DRIVER_H
#define TEST_VIRTIO_DRIVER_H

#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "lock.h"
#include "io/event_loop.h"
#include "virtio/virtio.h"
#include "harness.h"

#define DRV_RAM_SIZE     0x800000u
#define DRV_QSZ          1024u
#define DRV_RING(qi, p)  (0x4000u * (3 * (qi) + (p)))   /* 描述符表正好占 16 KiB */
#define DRV_BUF          0x100000u                      /* buffer 从这里开始 */
#define DRV_FILL         0xCC                           /* buffer 的初值，也是哨兵 */
#define DRV_NEEDS_RESET  0x40

static uint8_t       g_ram[DRV_RAM_SIZE] __attribute__((aligned(4096)));
static struct vmm_vm g_vm;
static uint32_t      g_buf;                     /* 下一个 buffer 的 GPA */
static unsigned      g_desc[VIRTIO_MAX_QUEUES]; /* 下一个要用的描述符，不取模 */
static unsigned      g_qsz[VIRTIO_MAX_QUEUES];  /* Queue Size，不超过 DRV_QSZ */
static unsigned      g_notify[VIRTIO_MAX_QUEUES], g_notify_config;

static int drv_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > DRV_RAM_SIZE || len > DRV_RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 事件循环和 transport 的桩                                           */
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

/* 一个登记过的 fd 此刻关心的事件 */
static uint32_t *drv_evl_events(int fd)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            return &g_evl[i].events;
    abort();
}

int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop;
    *drv_evl_events(fd) = events;
    return VMM_OK;
}

/* 事件循环的一轮：每个就绪的 fd 回调一次。返回回调的次数 */
static unsigned drv_io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++) {
        struct pollfd p = { .fd = g_evl[i].events ? g_evl[i].fd : -1, .events = POLLIN };

        if (poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, POLLIN);
            n++;
        }
    }
    return n;
}

static void drv_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void drv_notify_config(struct virtio_dev *vd) { (void)vd; g_notify_config++; }
static void drv_transport_reset(struct virtio_dev *vd) { (void)vd; }
static int g_drv_irqfd = -1;
static int drv_queue_irqfd(struct virtio_dev *vd, unsigned qi) { (void)vd; (void)qi; return g_drv_irqfd; }

static const struct virtio_transport_ops g_drv_transport = {
    .notify_queue = drv_notify_queue, .notify_config = drv_notify_config,
    .reset = drv_transport_reset, .queue_irqfd = drv_queue_irqfd,
};

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static void drv_attach(struct virtio_dev *vd)
{
    static bool once;

    if (!once)
        lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    once = true;
    vd->transport = &g_drv_transport;
    vd->mem.map = drv_map;
    if (virtio_init(vd, &g_vm, NULL) != VMM_OK)
        exit(2);
}

/* 队列共用状态的设备：全部队列在一个组里，可以交给一个线程，多给的线程被拒绝。在
 * drv_attach 之前或之后都可以调用 */
static inline void drv_check_one_group(struct virtio_dev *vd)
{
    static struct event_loop loop[2];
    struct event_loop *const loops[2] = { &loop[0], &loop[1] };
    struct event_loop *const old = vd->groups[0].loop;
    unsigned i;

    CHECK_U64(vd->nr_groups, 1, "one group");
    for (i = 0; i < vd->nr_queues; i++)
        CHECK(vd->queues[i].group == &vd->groups[0], "queue %u is in the group", i);
    CHECK_U64(virtio_spread_groups(vd, loops, 1), VMM_OK, "one thread");
    CHECK(vd->groups[0].loop == &loop[0], "the group moves to the thread");
    CHECK(virtio_spread_groups(vd, loops, 2) != VMM_OK, "a thread without work is accepted");
    vd->groups[0].loop = old;
}

/* features 是低 32 位里要接受的，VERSION_1 总是接受。status 是写 DRIVER_OK 之后应该读到
 * 的值 */
static void drv_start_expect(struct virtio_dev *vd, uint32_t features, uint8_t status)
{
    unsigned i, p;

    virtio_set_status(vd, 0);
    while (drv_io_run())
        ;
    memset(g_ram, 0, DRV_BUF);
    memset(g_ram + DRV_BUF, DRV_FILL, DRV_RAM_SIZE - DRV_BUF);
    memset(g_notify, 0, sizeof(g_notify));
    memset(g_desc, 0, sizeof(g_desc));
    g_notify_config = 0;
    g_buf = DRV_BUF;
    virtio_set_status(vd, 3);
    virtio_set_driver_features(vd, 0, features);
    virtio_set_driver_features(vd, 1, 1u << (VIRTIO_F_VERSION_1 - 32));
    virtio_set_status(vd, 0xB);
    CHECK_U64(vd->status, 0xB, "FEATURES_OK");
    for (i = 0; i < vd->nr_queues && DRV_RING(i + 1, 0) <= DRV_BUF; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, DRV_RING(i, p));
        g_qsz[i] = vd->queues[i].size;
        if (g_qsz[i] > DRV_QSZ)
            abort();
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
    CHECK_U64(vd->status, status, "DRIVER_OK");
}

static void drv_start(struct virtio_dev *vd, uint32_t features)
{
    drv_start_expect(vd, features, 0xF);
}

static uint16_t *drv_avail(unsigned qi) { return (uint16_t *)(g_ram + DRV_RING(qi, 1)); }

/* 设备在队列 qi 上还回来的条数，以及第 i 条的 used len */
static uint16_t drv_used(unsigned qi) { return ((uint16_t *)(g_ram + DRV_RING(qi, 2)))[1]; }
static inline uint32_t drv_used_len(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + DRV_RING(qi, 2) + 4))[2 * (i % g_qsz[qi]) + 1];
}

/* spec 是逐段的长度："o40 o4 i16 i100" 里 o 是设备可读，i 是设备可写。同一方向的段在
 * 内存里连续，用例可以当一整块读写；两个方向之间和 chain 之间至少留 64 字节哨兵 */
#define DRV_GAP(at) (((at) + 64 + 7) & ~7u)
struct chain { uint8_t *out, *in; uint32_t out_len, in_len; };

static struct chain drv_post(unsigned qi, const char *spec)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d;
    struct chain c = { .out = g_ram + g_buf };
    uint16_t *a = drv_avail(qi);

    a[2 + a[1] % g_qsz[qi]] = (uint16_t)(g_desc[qi] % g_qsz[qi]);
    while (*spec) {
        bool in = *spec == 'i';

        if (in && !c.in)
            c.in = g_ram + (g_buf = DRV_GAP(g_buf));
        d.len = (uint32_t)strtoul(spec + 1, (char **)&spec, 10);
        spec += strspn(spec, " ");
        d.addr = g_buf;
        d.flags = (uint16_t)((in ? 2 : 0) | (*spec ? 1 : 0));
        d.next = (uint16_t)((g_desc[qi] + 1) % g_qsz[qi]);
        memcpy(g_ram + DRV_RING(qi, 0) + 16 * (g_desc[qi]++ % g_qsz[qi]), &d, 16);
        g_buf += d.len;
        c.in_len += in ? d.len : 0;
        c.out_len += in ? 0 : d.len;
    }
    g_buf = DRV_GAP(g_buf);
    a[1]++;
    return c;
}

static void drv_run(struct virtio_dev *vd, unsigned qi)
{
    virtio_kick(vd, qi);
    while (drv_io_run())
        ;
}

/* chain 的可写部分从 from 起到后面的哨兵为止，被设备写过的字节数 */
static inline unsigned drv_written_after(const struct chain *c, uint32_t from)
{
    unsigned n = 0;

    for (; from < c->in_len + 64; from++)
        n += c->in[from] != DRV_FILL;
    return n;
}

#endif /* TEST_VIRTIO_DRIVER_H */
