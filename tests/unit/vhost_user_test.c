/* tests/unit/vhost_user_test.c — 队列交给 vhost-user 后端进程的 virtio 设备
 *
 * 链接真实的 vhost/user.c、user_dev.c、user_blk.c、user_fs.c、user_msg.c、vhost.c 和 virtio.c。后端、
 * transport 和事件循环是桩，消息日志的记法见 vhost_user_peer.h。
 *
 * 判据来源：
 *   - QEMU docs/interop/vhost-user.rst：编号和布局（vhost_user_wire.h）；协商了
 *     PROTOCOL_FEATURES 时环要 SET_VRING_ENABLE；收到 SET_VRING_KICK 环就启动，所
 *     以参数要先交；启动之后要 kick 一次；带 NEED_REPLY 的消息以 0 表示成功；
 *     GET_CONFIG 失败时回空的 payload。
 *   - OASIS VirtIO 1.3 第 2.1、2.4 节：协商失败时 FEATURES_OK 读回 0；驱动复位
 *     返回之后设备不再访问队列；设备出错时置 NEEDS_RESET 并发配置变更通知。
 * 真实后端上的行为由 e2e 的 vhost-user-blk 套件测。
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "lock.h"
#include "memory.h"
#include "io/event_loop.h"
#include "vhost/user.h"
#include "vhost/user_blk.h"
#include "vhost/user_fs.h"
#include "vhost/user_msg.h"
#include "virtio/blk.h"
#include "vhost_user_peer.h"

#define F(b) (1ULL << (b))

/* ------------------------------------------------------------------ */
/* 设备和驱动                                                          */
/* ------------------------------------------------------------------ */

/* 被测的设备，一次测一种。两种的第一个成员都是 dev */
static union {
    struct vhost_user_blk b;
    struct vhost_user_fs  f;
} g_u;
#define g_b g_u.b
#define g_f g_u.f
#define VU (&g_b.dev.vu)
#define VD (&g_b.dev.vd)

/* 上一个后端线程随连接关闭而结束 */
static void peer_stop(void)
{
    unsigned i;

    if (!g_peer_on)
        return;
    if (g_b.dev.vu.sock > 0)
        close(g_b.dev.vu.sock);
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd != g_b.dev.vu.sock)
            close(g_evl[i].fd);
    for (i = 0; i < VD->nr_queues; i++)
        close(VD->queues[i].kick_fd);
    free(g_b.dev.vu.path);
    peer_join();
}

#define OFFERED (F(VIRTIO_F_VERSION_1) | F(W_F_PROTOCOL) | F(VIRTIO_RING_F_EVENT_IDX) |     \
                 F(VIRTIO_RING_F_INDIRECT_DESC) | F(VIRTIO_F_RING_PACKED) |                 \
                 F(VIRTIO_F_ACCESS_PLATFORM) | F(VIRTIO_F_NOTIFICATION_DATA) | F(26) |      \
                 F(VIRTIO_BLK_F_SEG_MAX) | F(VIRTIO_BLK_F_FLUSH) | F(VIRTIO_BLK_F_MQ) |     \
                 F(VIRTIO_BLK_F_CONFIG_WCE) | F(VIRTIO_BLK_F_ZONED))

/* 默认的后端，用例在 connect_peer 之前改 */
static void peer_fresh(void)
{
    struct virtio_blk_config *c = (void *)g_p.config;

    peer_stop();
    peer_init(OFFERED, W_P_MQ | W_P_REPLY_ACK | W_P_CONFIG | 1u << 5 | 1u << 15);
    c->capacity = 2048;
    c->seg_max = 126;
    c->num_queues = 4;
    memset(&g_u, 0, sizeof(g_u));
    g_vm.nr_vcpus = 2;
}

/* 打开之后挂到 transport 上 */
static int attach(void)
{
    VD->transport = &t_ops;
    VD->mem.map = map;
    return virtio_init(VD, &g_vm, NULL);
}

static int opened(int r)
{
    if (r != VMM_OK) {
        g_b.dev.vu.sock = -1;           /* 失败时连接已经关掉 */
        VD->nr_queues = 0;          /* 队列还没有初始化 */
        return r;
    }
    return attach();
}

static int open_blk(unsigned queues)
{
    g_connect_to = connect_peer();
    return opened(vhost_user_blk_open(&g_b, "/run/disk.sock", queues, "blk", &g_vm, NULL));
}

static int open_fs(const char *tag)
{
    g_connect_to = connect_peer();
    if (virtio_fs_set_tag(&g_f.cfg, tag, "fs") != VMM_OK)
        return VMM_ERR_INVAL;
    return opened(vhost_user_fs_open(&g_f, "/run/fs.sock", "fs", &g_vm, NULL));
}

static uint64_t offered(void)
{
    return (uint64_t)virtio_get_device_features(VD, 1) << 32 | virtio_get_device_features(VD, 0);
}

/* 驱动协商，返回 FEATURES_OK 有没有被接受 */
static bool negotiate(void)
{
    uint64_t f = offered();

    virtio_set_status(VD, 0);
    virtio_set_status(VD, 3);
    virtio_set_driver_features(VD, 0, (uint32_t)f);
    virtio_set_driver_features(VD, 1, (uint32_t)(f >> 32));
    virtio_set_status(VD, 0xB);
    return VD->status & VIRTIO_CONFIG_S_FEATURES_OK;
}

/* 启用 mask 里的队列并置 DRIVER_OK */
static void driver_ok(unsigned mask)
{
    unsigned qi, p;

    for (qi = 0; qi < VD->nr_queues; qi++) {
        if (!(mask & 1u << qi))
            continue;
        virtio_queue_set_size(VD, qi, 64);
        for (p = 0; p < 3; p++) {
            memset(ring_ptr(qi, p), 0, 0x1000);
            virtio_queue_set_addr(VD, qi, (enum virtio_ring_part)p, false,
                                  (uint32_t)ring_gpa(qi, p));
            virtio_queue_set_addr(VD, qi, (enum virtio_ring_part)p, true,
                                  (uint32_t)(ring_gpa(qi, p) >> 32));
        }
        virtio_queue_enable(VD, qi);
    }
    virtio_set_status(VD, 0xF);
}

/* 默认的后端上起一台两个队列的磁盘，驱动启动 mask 里的队列，清掉日志 */
static void running(unsigned mask)
{
    unsigned qi;
    int left;

    CHECK(open_blk(0) == VMM_OK, "opened:\n%s", g_logs);
    CHECK(negotiate(), "negotiated:\n%s", g_logs);
    driver_ok(mask);
    CHECK_U64(VD->status, 0xF, "the driver is running");
    /* 等后端处理掉启动时的 kick，之后放进环的请求要有新的 kick 它才会看到 */
    for (qi = 0; qi < PEER_RINGS; qi++)
        for (left = 5000; (mask >> qi & 1) && left &&
             !__atomic_load_n(&g_p.kicks[qi], __ATOMIC_ACQUIRE); left--)
            usleep(1000);
    g_p.log[0] = 0;
    g_logs[0] = 0;
}

#define NEEDS_RESET (VD->status & VIRTIO_CONFIG_S_NEEDS_RESET)

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

static void test_open(void)
{
    const uint64_t *r = g_p.mem.u64 + 1;
    struct stat st;

    T_CASE("opening negotiates, reads the config space and shares guest RAM");
    peer_fresh();
    CHECK(open_blk(0) == VMM_OK, "opened:\n%s", g_logs);
    CHECK(!strcmp(g_connect_path, "/run/disk.sock"), "connected to %s", g_connect_path);
    CHECK_PEER("GETF GETP SETP OWNER QNUM CFG:0:60:72 MEM:2/2", "message order");
    CHECK_U64(g_p.set_protocol, W_P_MQ | W_P_REPLY_ACK | W_P_CONFIG, "protocol features");
    CHECK_U64(g_p.unacked, 1, "every message but SET_PROTOCOL_FEATURES asks for a reply");
    CHECK_U64(offered(), F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_EVENT_IDX) |
              F(VIRTIO_RING_F_INDIRECT_DESC) | F(VIRTIO_BLK_F_SEG_MAX) |
              F(VIRTIO_BLK_F_FLUSH) | F(VIRTIO_BLK_F_MQ), "features for the guest");
    CHECK_U64(VD->device_id, VIRTIO_ID_BLOCK, "device type");
    CHECK_U64(VD->nr_queues, 2, "a queue per vCPU");
    CHECK_U64(g_b.cfg.capacity, 2048, "capacity comes from the back end");
    CHECK_U64(g_b.cfg.num_queues, 2, "num_queues is what the transport has");

    CHECK_U64(r[0], 0, "region 0: GPA");
    CHECK_U64(r[1], PART, "region 0: size");
    CHECK_U64(r[2], (uintptr_t)g_ram, "region 0: address in this process");
    CHECK_U64(r[3], 0, "region 0: file offset");
    CHECK_U64(r[4], HIGH_GPA, "region 1: GPA");
    CHECK_U64(r[6], (uintptr_t)g_ram + PART, "region 1: address in this process");
    CHECK_U64(r[7], PART, "region 1: file offset");
    fstat(g_vm.mem.ram_fd, &st);
    CHECK(g_p.mem_ino[0] == st.st_ino && g_p.mem_ino[1] == st.st_ino, "both fds are guest RAM");
    CHECK(g_shared_with && !strcmp(g_shared_with, "blk"), "layout given to %s", g_shared_with);

    T_CASE("memory a device added is a region with its own file");
    peer_fresh();
    g_slots[2] = (struct vmm_mem_slot){ .gpa = 2 * HIGH_GPA, .size = 0x1000, .hva = g_ram + 0x3000,
                                        .fd = memfd_create("dev", MFD_CLOEXEC), .fd_offset = 0 };
    g_nr_slots = 3;
    CHECK(open_blk(0) == VMM_OK && strstr(g_p.log, "MEM:3/3"), "three regions: %s", g_p.log);
    CHECK_U64(r[8], 2 * HIGH_GPA, "region 2: GPA");
    CHECK_U64(r[10], (uintptr_t)g_ram + 0x3000, "region 2: address in this process");
    CHECK_U64(r[11], 0, "region 2: offset in its own file");
    fstat(g_slots[2].fd, &st);
    CHECK(g_p.mem_ino[2] == st.st_ino && g_p.mem_ino[0] != st.st_ino, "and its own fd");
    close(g_slots[2].fd);
    g_nr_slots = 2;

    T_CASE("the number of queues");
    peer_fresh();
    g_vm.nr_vcpus = 16;
    CHECK(open_blk(0) == VMM_OK && VD->nr_queues == 4, "limited by the back end: %u",
          VD->nr_queues);
    peer_fresh();
    g_p.queues = 1000;
    g_vm.nr_vcpus = 100;
    CHECK(open_blk(0) == VMM_OK && VD->nr_queues == VIRTIO_MAX_QUEUES, "limited by us: %u",
          VD->nr_queues);
    peer_fresh();
    CHECK(open_blk(3) == VMM_OK && VD->nr_queues == 3, "num-queues= wins: %u", VD->nr_queues);
    peer_fresh();
    g_p.protocol &= ~W_P_MQ;
    CHECK(open_blk(0) == VMM_OK && VD->nr_queues == 1, "one without MQ: %u", VD->nr_queues);
    CHECK(!strstr(g_p.log, "QNUM"), "GET_QUEUE_NUM needs MQ: %s", g_p.log);
    CHECK_U64(g_p.set_protocol, W_P_REPLY_ACK | W_P_CONFIG, "only offered bits are acknowledged");
}

/* 每一项改一处，应当打开失败并说出原因 */
static void test_open_refused(void)
{
    T_CASE("a back end or a VM that does not fit is refused with the reason");
#define REFUSED(setup, queues, why) do {                                      \
        peer_fresh();                                                         \
        setup;                                                                \
        CHECK(open_blk(queues) != VMM_OK, "must fail: %s", why);              \
        CHECK_SAID(why);                                                      \
    } while (0)
    REFUSED(g_p.features &= ~F(VIRTIO_F_VERSION_1), 0, "VERSION_1 and PROTOCOL_FEATURES");
    REFUSED(g_p.features &= ~F(W_F_PROTOCOL), 0, "VERSION_1 and PROTOCOL_FEATURES");
    REFUSED(g_p.protocol &= ~W_P_REPLY_ACK, 0, "(REPLY_ACK, CONFIG) are required");
    REFUSED(g_p.protocol &= ~W_P_CONFIG, 0, "(REPLY_ACK, CONFIG) are required");
    REFUSED((void)0, 5, "5 queues requested, the vhost-user back end /run/disk.sock has 4");
    REFUSED(g_p.queues = 0, 0, "has 0");
    REFUSED((g_p.bad_request = W_GET_CONFIG, g_p.bad = EMPTY), 0,
            "answered GET_CONFIG with 0 bytes, expected 72");
    REFUSED((g_p.bad_request = W_SET_MEM_TABLE, g_p.bad = REFUSE), 0, "refused SET_MEM_TABLE (1)");
    REFUSED((g_p.bad_request = W_SET_OWNER, g_p.bad = CLOSE), 0,
            "closed the connection during SET_OWNER");
#undef REFUSED

    peer_fresh();
    CHECK(vhost_user_blk_open(&g_b, "/run/none", 0, "blk", &g_vm, NULL) != VMM_OK, "no back end");
    CHECK_SAID("cannot connect to the vhost-user back end /run/none: Connection refused");
    peer_fresh();
    {
        char longpath[200];
        int fd = g_vm.mem.ram_fd;

        memset(longpath, 'a', sizeof(longpath) - 1);
        longpath[sizeof(longpath) - 1] = 0;
        CHECK(vhost_user_blk_open(&g_b, longpath, 0, "blk", &g_vm, NULL) != VMM_OK, "long path");
        CHECK_SAID("path must be 1 to 107 bytes");
        g_vm.mem.ram_fd = -1;
        CHECK(vhost_user_blk_open(&g_b, "/x", 0, "blk", &g_vm, NULL) != VMM_OK, "private RAM");
        CHECK_SAID("--mem-backend memfd");
        g_vm.mem.ram_fd = fd;
    }

    T_CASE("the memory table holds at most 8 regions");
    {
        struct vmm_mem_slot saved[2] = { g_slots[0], g_slots[1] };
        unsigned i;

        for (i = 0; i <= VHOST_USER_MAX_REGIONS; i++)
            g_slots[i] = (struct vmm_mem_slot){ .gpa = i * 0x2000ull, .size = 0x1000,
                                                .hva = g_ram + i * 0x1000,
                                                .fd = g_vm.mem.ram_fd,
                                                .fd_offset = i * 0x1000 };
        peer_fresh();
        g_nr_slots = 8;
        CHECK(open_blk(0) == VMM_OK && strstr(g_p.log, "MEM:8/8"), "8 fit: %s", g_p.log);
        peer_fresh();
        g_nr_slots = 9;
        CHECK(open_blk(0) != VMM_OK, "9 do not");
        CHECK_SAID("more than 8 regions");
        memcpy(g_slots, saved, sizeof(saved));
        g_nr_slots = 2;
    }
}

/* 协议实现不认识磁盘：换成文件系统，第一个队列有专门的用途，配置空间由本进程提供 */
static void test_fs(void)
{
    char tag[38];

    T_CASE("a file system: hiprio queue, request queues, config space from the VMM");
    peer_fresh();
    g_p.protocol &= ~W_P_CONFIG;
    g_p.features |= F(0);
    CHECK(open_fs("myfs") == VMM_OK, "opened:\n%s", g_logs);
    CHECK_PEER("GETF GETP SETP OWNER QNUM MEM:2/2", "the config space is not requested");
    CHECK_U64(VD->device_id, 26, "device type");
    CHECK_U64(offered(), F(VIRTIO_F_VERSION_1) | F(VIRTIO_RING_F_EVENT_IDX) |
              F(VIRTIO_RING_F_INDIRECT_DESC), "no notification queue, no disk features");
    CHECK_U64(VD->nr_queues, 3, "hiprio and a request queue per vCPU");
    CHECK_U64(VD->queues[2].max_size, 1024, "queue size");
    CHECK_U64(VD->config_len, 40, "config space");
    CHECK(!memcmp(VD->config, "myfs\0\0\0\0", 8), "tag, padded with zeros");
    CHECK(!memcmp((uint8_t *)VD->config + 36, "\2\0\0\0", 4), "num_request_queues without hiprio");

    T_CASE("a file system: the number of request queues");
    peer_fresh();
    g_vm.nr_vcpus = 1;
    CHECK(open_fs("a") == VMM_OK && VD->nr_queues == 2, "one vCPU: %u", VD->nr_queues);
    peer_fresh();
    g_vm.nr_vcpus = 16;
    CHECK(open_fs("a") == VMM_OK && VD->nr_queues == 4, "limited by the back end: %u",
          VD->nr_queues);
    CHECK_U64(le32toh(g_f.cfg.num_request_queues), 3, "num_request_queues");
    peer_fresh();
    g_p.queues = 1000;
    g_vm.nr_vcpus = 100;
    CHECK(open_fs("a") == VMM_OK && VD->nr_queues == VIRTIO_MAX_QUEUES, "limited by us: %u",
          VD->nr_queues);
    peer_fresh();
    g_p.queues = 1;
    CHECK(open_fs("a") != VMM_OK, "hiprio alone is not a file system");
    CHECK_SAID("/run/fs.sock has 1 queues, the device needs at least 2");

    T_CASE("a file system: the tag has 1 to 36 bytes");
    peer_fresh();
    memset(tag, 'x', sizeof(tag));
    tag[36] = 0;
    CHECK(virtio_fs_set_tag(&g_f.cfg, tag, "fs") == VMM_OK, "36 bytes");
    CHECK(!memcmp(g_f.cfg.tag, tag, 36) && !g_f.cfg.num_request_queues, "fills the field exactly");
    tag[36] = 'x';
    tag[37] = 0;
    CHECK(virtio_fs_set_tag(&g_f.cfg, tag, "fs") != VMM_OK, "37 bytes");
    CHECK_SAID("fs: tag= must be 1 to 36 bytes, got 37");
    CHECK(virtio_fs_set_tag(&g_f.cfg, "", "fs") != VMM_OK, "empty");
}

/* ------------------------------------------------------------------ */
/* 启动、中断                                                          */
/* ------------------------------------------------------------------ */

static void test_start(void)
{
    const uint64_t *a;

    T_CASE("DRIVER_OK hands over the enabled rings, KICK last");
    peer_fresh();
    CHECK(open_blk(3) == VMM_OK, "opened");
    g_p.log[0] = 0;
    CHECK(negotiate(), "negotiated");
    CHECK_PEER("FEAT", "FEATURES_OK");
    CHECK_U64(g_p.set_features, offered() | F(W_F_PROTOCOL), "negotiated features and bit 30");
    driver_ok(1 << 0 | 1 << 2);
    CHECK_PEER("FEAT NUM0:64 BASE0:0 ADDR0 CALL0 ERR0 EN0:1 KICK0 "
               "NUM2:64 BASE2:0 ADDR2 CALL2 ERR2 EN2:1 KICK2", "queue 1 is not enabled");
    CHECK_U64(g_p.unacked, 1, "every message asked for a reply");
    a = g_p.addr[2].u64;
    CHECK_U64(g_p.addr[2].size, 40, "address message size");
    CHECK_U64(g_p.addr[2].u32[1], 0, "flags");
    CHECK_U64(a[1], (uintptr_t)ring_ptr(2, 0), "descriptor table");
    CHECK_U64(a[2], (uintptr_t)ring_ptr(2, 2), "used ring");
    CHECK_U64(a[3], (uintptr_t)ring_ptr(2, 1), "avail ring");

    T_CASE("the ring is kicked once after it started");
    /* 停环是一次往返，之前的 kick 事件后端已经处理过 */
    virtio_set_status(VD, 0);
    CHECK_U64(g_p.kicks[0], 1, "kicks on ring 0");
    CHECK_U64(g_p.kicks[2], 1, "kicks on ring 2");
}

static void test_interrupts(void)
{
    int irqfd = eventfd(0, EFD_NONBLOCK);
    struct vhost_user_ring *r = &g_b.dev.vu.ring[0];

    T_CASE("used buffer notifications go through the relay eventfd");
    peer_fresh();
    running(1);
    ring_signal(g_p.call[0]);
    CHECK_U64(io_run(0), 1, "the relay fires");
    CHECK_U64(g_notify[0], 1, "queue 0 interrupts");
    CHECK_U64(g_notify[1], 0, "queue 1 does not");

    T_CASE("the back end gets the irqfd when the transport has one");
    g_irqfd = irqfd;
    virtio_irq_routing_changed(VD);
    virtio_irq_routing_changed(VD);
    CHECK_PEER("CALL0", "sent once, only for the started ring");
    ring_signal(g_p.call[0]);
    CHECK(readable(irqfd) && !readable(r->call.relay_fd), "it writes the irqfd");
    g_irqfd = -1;
    virtio_irq_routing_changed(VD);
    CHECK_PEER("CALL0 CALL0", "back to the relay");
    ring_signal(g_p.call[0]);
    CHECK(readable(r->call.relay_fd), "it writes the relay");
    close(irqfd);
}

/* ------------------------------------------------------------------ */
/* 停止                                                                */
/* ------------------------------------------------------------------ */

static void test_stop(void)
{
    T_CASE("reset waits for the requests in the ring before it stops the ring");
    peer_fresh();
    running(3);
    AVAIL_IDX(0) = 5;           /* 没有 kick 过 */
    virtio_set_status(VD, 0);
    CHECK_PEER("DONE0 STOP0 STOP1", "order");
    CHECK_U64(VD->status, 0, "reset done");

    T_CASE("the device starts again after a reset");
    g_p.log[0] = 0;
    g_p.kicks[0] = 0;
    CHECK(negotiate(), "negotiated");
    driver_ok(1);
    CHECK_PEER("FEAT NUM0:64 BASE0:0 ADDR0 CALL0 ERR0 EN0:1 KICK0", "everything is sent again");

    T_CASE("an idle ring is stopped without a kick");
    virtio_set_status(VD, 0);
    CHECK_U64(g_p.kicks[0], 1, "only the one from the start");

    T_CASE("the indices wrap around");
    peer_fresh();
    running(1);
    AVAIL_IDX(0) = 3;
    USED_IDX(0) = 65530;
    virtio_set_status(VD, 0);
    CHECK_PEER("DONE0 STOP0", "9 requests across the wrap");

    T_CASE("a ring with an impossible index is not waited for");
    peer_fresh();
    g_p.on_kick = DO_NOTHING;
    running(1);
    AVAIL_IDX(0) = 65;          /* 环只有 64 项 */
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0", "stopped at once");
    AVAIL_IDX(0) = 0;

    T_CASE("a stop that takes long is reported once");
    peer_fresh();
    g_p.work_ms = 100;
    running(1);
    AVAIL_IDX(0) = 1;
    g_clock_rate = 100;
    virtio_set_status(VD, 0);
    g_clock_rate = 1;
    CHECK_U64(count_of("has not finished 1 requests in 5 s, still waiting"), 1, "one warning");
    CHECK_PEER("DONE0 STOP0", "it kept waiting");
}

static void test_stop_cut_short(void)
{
    T_CASE("the back end goes away while a ring is being stopped");
    peer_fresh();
    g_p.on_kick = HANG_UP;
    running(3);
    AVAIL_IDX(0) = 2;
    virtio_set_status(VD, 0);
    CHECK_SAID("closed the connection while ring 0 was being stopped; 2 requests were outstanding");
    CHECK_PEER("", "nothing more is sent");
    CHECK_U64(VD->status, 0, "reset completes even if the drain fails");
    CHECK(!negotiate(), "FEATURES_OK is refused");

    T_CASE("disconnect during GET_VRING_BASE does not undo the reset");
    peer_fresh();
    g_p.bad_request = W_GET_BASE;
    g_p.bad = CLOSE;
    running(3);
    AVAIL_IDX(1) = 1;       /* 停第一个环时，另一个环还有请求 */
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0", "only the first ring was sent to the peer");
    CHECK_SAID("closed the connection during GET_VRING_BASE; 1 requests were outstanding");
    CHECK_U64(VD->status, 0, "the driver waits for status zero");
    CHECK_U64(g_notify_config, 0, "no config interrupt after reset");
    CHECK(!negotiate(), "the failed back end stays dead");

    T_CASE("disconnect between reset and status read keeps status zero");
    peer_fresh();
    running(1);
    virtio_set_status(VD, 0);
    shutdown(g_p.sock, SHUT_RDWR);
    CHECK_U64(io_run(1000), 1, "the event loop sees the disconnect");
    CHECK_U64(VD->status, 0, "the driver can still observe reset completion");
    CHECK(!negotiate(), "the failed back end stays dead");

    T_CASE("the back end reports an error while a ring is being stopped");
    peer_fresh();
    g_p.on_kick = REPORT_ERROR;
    running(1);
    AVAIL_IDX(0) = 2;
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0", "the ring is stopped, nothing will finish it");
    CHECK_U64(io_run(0), 0, "the error belongs to the ring that was stopped");
    CHECK_U64(VD->status, 0, "it does not break the reset device");
}

/* ------------------------------------------------------------------ */
/* 出错                                                                */
/* ------------------------------------------------------------------ */

static void test_ring_error(void)
{
    T_CASE("a ring error asks the driver for a reset, once");
    peer_fresh();
    g_p.on_kick = DO_NOTHING;
    running(3);
    AVAIL_IDX(0) = AVAIL_IDX(1) = 1;
    ring_signal(g_p.err[0]);
    ring_signal(g_p.err[1]);
    io_run(0);
    CHECK(NEEDS_RESET, "status 0x%x", VD->status);
    CHECK_U64(g_notify_config, 1, "one config change notification");
    CHECK_U64(count_of("reports an error on ring"), 1, "one report");

    T_CASE("the device works again after the reset");
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0 STOP1", "failed rings are not waited for");
    CHECK(negotiate(), "negotiated");
    driver_ok(1);
    CHECK_U64(VD->status, 0xF, "running");
    g_p.on_kick = DO_REQUESTS;
    g_p.log[0] = 0;
    AVAIL_IDX(0) = 1;
    virtio_set_status(VD, 0);
    CHECK_PEER("DONE0 STOP0", "waiting works again");
}

static void test_disconnect(void)
{
    T_CASE("the back end dies while the guest is running");
    peer_fresh();
    g_p.on_kick = DO_NOTHING;
    running(3);
    AVAIL_IDX(0) = 3;
    AVAIL_IDX(1) = 1;
    shutdown(g_p.sock, SHUT_RDWR);
    CHECK_U64(io_run(1000), 1, "the socket reports it");
    CHECK(NEEDS_RESET, "status 0x%x", VD->status);
    CHECK_U64(g_notify_config, 1, "config change notification");
    CHECK_SAID("blk: lost the vhost-user back end /run/disk.sock (pid ");
    CHECK_SAID("it closed the connection; 4 requests were outstanding");
    {
        char pid[32];

        snprintf(pid, sizeof(pid), "(pid %d)", (int)getpid());
        CHECK_SAID(pid);
    }
    CHECK_U64(io_run(0), 0, "the socket is gone from the event loop");

    T_CASE("the driver cannot bring the dead device back");
    virtio_set_status(VD, 0);
    CHECK_U64(VD->status, 0, "the reset does not block");
    CHECK(!negotiate(), "FEATURES_OK is refused");
    CHECK_SAID("FEATURES_OK refused: the vhost-user back end /run/disk.sock is gone");
    CHECK_U64(count_of("lost the vhost-user back end"), 1, "reported once");
}

static void test_refused_messages(void)
{
    T_CASE("a refused SET_FEATURES fails the negotiation, not the connection");
    peer_fresh();
    CHECK(open_blk(0) == VMM_OK, "opened");
    g_p.bad_request = W_SET_FEATURES;
    g_p.bad = REFUSE;
    CHECK(!negotiate(), "FEATURES_OK reads 0");
    CHECK_SAID("refused SET_FEATURES (1)");
    g_p.bad = 0;
    CHECK(negotiate(), "the next attempt works");

    T_CASE("a refused ring message breaks the device");
    {
        static const uint32_t req[] = { W_NUM, W_BASE, W_ADDR, W_CALL, W_ERR, W_ENABLE, W_KICK };
        unsigned i;

        for (i = 0; i < sizeof(req) / sizeof(req[0]); i++) {
            peer_fresh();
            CHECK(open_blk(0) == VMM_OK && negotiate(), "opened");
            g_p.bad_request = req[i];
            g_p.bad = REFUSE;
            driver_ok(1);
            CHECK(NEEDS_RESET, "request %u: status 0x%x", req[i], VD->status);
            CHECK(!g_p.running[0] || req[i] == W_KICK, "request %u: the ring did not start",
                  req[i]);
        }
    }
}

static void test_bad_replies(void)
{
    static const enum bad how[] = { CLOSE, WRONG_REQUEST, NO_REPLY_FLAG, WRONG_VERSION };
    unsigned i;

    T_CASE("a reply that is not the reply ends the connection");
    for (i = 0; i < sizeof(how) / sizeof(how[0]); i++) {
        peer_fresh();
        CHECK(open_blk(0) == VMM_OK, "opened");
        g_p.bad_request = W_SET_FEATURES;
        g_p.bad = how[i];
        CHECK(!negotiate(), "case %u: FEATURES_OK reads 0", i);
        CHECK_SAID(how[i] == CLOSE ? "closed the connection during SET_FEATURES"
                                   : "bad reply to SET_FEATURES");
        g_p.bad = 0;
        g_p.log[0] = 0;
        CHECK(!negotiate(), "case %u: and again", i);
        CHECK_PEER("", "nothing is sent any more");
        CHECK(io_run(1000) == 1 && VU->sock == -1, "case %u: the socket is closed", i);
    }

    T_CASE("a reply of the wrong size is an error");
    peer_fresh();
    CHECK(open_blk(0) == VMM_OK, "opened");
    g_p.bad_request = W_SET_FEATURES;
    g_p.bad = WRONG_SIZE;
    CHECK(!negotiate(), "FEATURES_OK reads 0");
    CHECK_SAID("answered SET_FEATURES with 4 bytes, expected 8");

    T_CASE("replies may arrive in pieces and late");
    peer_fresh();
    g_p.reply_bytewise = true;
    CHECK(open_blk(0) == VMM_OK, "opened byte by byte:\n%s", g_logs);
    CHECK_U64(g_b.cfg.capacity, 2048, "config space");
    {
        struct timeval tick = { .tv_usec = 20000 };

        setsockopt(VU->sock, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick));
    }
    g_p.reply_delay_ms = 90;
    CHECK(negotiate(), "a slow back end is waited for");
    CHECK_U64(count_of("has not answered SET_FEATURES for 5 s, still waiting"), 1,
              "one warning");
}

/* ------------------------------------------------------------------ */
/* 消息的收发                                                          */
/* ------------------------------------------------------------------ */

static void test_messages(void)
{
    /* 多收的字节落在 room 里，由返回值的断言报告，不变成内存错误 */
    union { struct vhost_user_msg msg; uint8_t room[1024]; } buf;
    struct vhost_user_msg *in = &buf.msg;
    struct wire m = { .request = W_SET_MEM_TABLE, .flags = W_VERSION, .size = 8 };
    int sv[2], probe, i;

    T_CASE("malformed messages are refused");
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        exit(2);
    m.nr_fds = 8;
    for (i = 0; i < 9; i++)
        m.fds[i] = g_vm.mem.ram_fd;
    wire_send(sv[0], &m);
    CHECK_U64(vhost_user_recv(sv[1], in, NULL, NULL), VMM_OK, "8 fds");
    CHECK_U64(in->nr_fds, 8, "8 fds");
    CHECK(fcntl(in->fds[0], F_GETFD) & FD_CLOEXEC, "close-on-exec");
    probe = in->fds[0];
    vhost_user_close_fds(in);

    m.nr_fds = 9;
    wire_send(sv[0], &m);
    CHECK(vhost_user_recv(sv[1], in, NULL, NULL) == VMM_ERR_INVAL, "9 fds");
    CHECK_U64(in->nr_fds, 0, "none is left");
    CHECK(fcntl(probe, F_GETFD) < 0, "and none is open");
    close(sv[0]);
    close(sv[1]);

#define ONE(setup, want, what) do {                                           \
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)      \
            exit(2);                                                          \
        m = (struct wire){ .request = 1, .flags = W_VERSION, .size = 8 };     \
        setup;                                                                \
        close(sv[0]);                                                         \
        CHECK(vhost_user_recv(sv[1], in, NULL, NULL) == (want), what);       \
        close(sv[1]);                                                         \
    } while (0)
    ONE((m.flags = 2, wire_send(sv[0], &m)), VMM_ERR_INVAL, "version 2");
    ONE((m.size = 400, wire_send(sv[0], &m)), VMM_ERR_INVAL, "a payload larger than any message");
    ONE((void)0, VMM_ERR_EXIT, "closed between messages");
    ONE(send(sv[0], &m, 5, 0), VMM_ERR_EXIT, "closed inside the header");
    ONE((send(sv[0], &m, 12, 0), send(sv[0], m.b, 3, 0)), VMM_ERR_EXIT, "closed inside the payload");
#undef ONE
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 正常几秒之内结束。front end 等回复和等在途请求都没有超时，等错了就一直等 */
    T_HANG_GUARD(30);
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    ram_init();
    test_open();
    test_open_refused();
    test_fs();
    test_start();
    test_interrupts();
    test_stop();
    test_stop_cut_short();
    test_ring_error();
    test_disconnect();
    test_refused_messages();
    test_bad_replies();
    test_messages();
    CHECK_U64(g_nr_evl_mod, 0, "all queues are offloaded, their kicks are never registered");
    peer_stop();
    close(g_vm.mem.ram_fd);
    munmap(g_ram, 2 * PART);
    return T_SUMMARY();
}
