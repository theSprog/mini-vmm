/* tests/unit/vhost_user_net_test.c — 收发队列交给 vhost-user 后端进程的网卡
 *
 * 链接真实的 virtio/net.c、virtio.c、vhost/user_net.c、user.c 和 net/ 的命令行解析。后端、transport 和
 * 事件循环是桩，消息日志的记法见 vhost_user_peer.h。控制队列的命令真的放进环里，由本进程处理。
 *
 * 判据来源：
 *   - QEMU docs/interop/vhost-user.rst 的 Ring states：停用的接收环不交付新的帧，停用的发送环丢掉
 *     帧；GET_VRING_BASE 停下环。
 *   - OASIS VirtIO 1.3 第 5.1 节：控制队列的位置；复位后只用第一对；VQ_PAIRS_SET 归还之后不再往多出
 *     来的接收队列放帧，驱动在命令之前放进发送队列的帧是正常交出的；配置空间的 status 表示链路。
 *   - 两种后端提供的 feature 抄自 passt 和 DPDK 的 net_vhost 对 GET_FEATURES 的回答。
 * 真实后端上的行为由 e2e 的 vhost-user-net 套件测。
 */
#define _GNU_SOURCE
#include <endian.h>
#include <linux/virtio_config.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>

#include "lock.h"
#include "net/netdev.h"
#include "vhost/user_net.h"
#include "vhost/vdpa.h"
#include "virtio/bind.h"
#include "virtio/net.h"
#include "vhost_user_peer.h"

#define F(b) (1ULL << (b))

/* 这里直接接上 transport 的桩，不经过 --device 的胶水。真的 transport 会带进来 PCI 和 guest 内存 */
int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{ (void)b; (void)kind; (void)name; (void)o; abort(); }
int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{ (void)b; (void)vd; (void)ctx; abort(); }
void virtio_bind_reset(struct virtio_bind *b) { (void)b; abort(); }
int vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id, const char *name,
                  struct vmm_vm *vm, struct event_loop *loop)
{ (void)v; (void)path; (void)device_id; (void)name; (void)vm; (void)loop; abort(); }

static const uint8_t MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };

#define PASST (F(VIRTIO_F_VERSION_1) | F(W_F_PROTOCOL) | F(26) | F(VIRTIO_NET_F_GUEST_CSUM) |    \
               F(VIRTIO_NET_F_MRG_RXBUF))
#define DPDK  0xd7c66e7cbull

static struct virtio_net     g_n;
static struct vhost_user_net g_un;
static struct netdev        *g_nd;
#define VD (&g_n.vd)
#define VU (&g_un.vu)

static void teardown(void)
{
    unsigned i;

    if (!g_peer_on)
        return;
    vhost_user_disconnect(VU);
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd >= 0)
            close(g_evl[i].fd);
    free(VU->path);
    free(g_nd);
    peer_join();
}

/* 还没有打开的网卡，后端提供 features */
static void fresh(uint64_t features)
{
    teardown();
    peer_init(features, W_P_REPLY_ACK | (features & F(VIRTIO_NET_F_MQ) ? W_P_MQ : 0));
    memset(&g_n, 0, sizeof(g_n));
    memset(&g_un, 0, sizeof(g_un));
}

static int open_net(const char *opts)
{
    static const struct netdev_frontend fe = { .receive = virtio_net_receive, .outside = true,
                                               .vnet_hdr = true };
    int r;

    if (netdev_parse(opts, &g_nd) != VMM_OK)
        exit(2);
    netdev_set_frontend(g_nd, &fe, &g_n);
    virtio_net_init(&g_n, "net", g_nd, MAC);
    g_connect_to = connect_peer();
    r = vhost_user_net_open(&g_un, netdev_vhost_user_path(g_nd), &g_n, &g_vm, NULL);
    if (r != VMM_OK)
        return r;
    g_n.handler = &g_un.h;
    VD->transport = &t_ops;
    VD->mem.map = map;
    return virtio_init(VD, &g_vm, NULL);
}

static uint64_t offered(void)
{
    return (uint64_t)virtio_get_device_features(VD, 1) << 32 | virtio_get_device_features(VD, 0);
}

/* 接受 mask 以外的全部 feature */
static bool negotiate(uint64_t mask)
{
    uint64_t f = offered() & ~mask;

    virtio_set_status(VD, 0);
    virtio_set_status(VD, 3);
    virtio_set_driver_features(VD, 0, (uint32_t)f);
    virtio_set_driver_features(VD, 1, (uint32_t)(f >> 32));
    virtio_set_status(VD, 0xB);
    return VD->status & VIRTIO_CONFIG_S_FEATURES_OK;
}

static void driver_ok(unsigned queues)
{
    unsigned qi, p;

    for (qi = 0; qi < queues; qi++) {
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

/* 等后端处理掉启动时的 kick，然后清掉日志 */
static void settle(unsigned rings)
{
    unsigned qi;
    int left;

    for (qi = 0; qi < rings; qi++)
        for (left = 5000; left && !__atomic_load_n(&g_p.kicks[qi], __ATOMIC_ACQUIRE); left--)
            usleep(1000);
    g_p.log[0] = 0;
    g_logs[0] = 0;
}

/* 两对队列的网卡，已经在运行 */
static void running(void)
{
    fresh(DPDK);
    g_p.on_kick = DO_NOTHING;
    g_p.queues = 2;
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=2") == VMM_OK, "opened:\n%s",
          g_logs);
    CHECK(negotiate(0), "negotiated:\n%s", g_logs);
    driver_ok(5);
    CHECK_U64(VD->status, 0xF, "the driver is running");
    settle(4);
}

/* 经控制队列 qi 执行一条命令，返回 ack；队列没有被处理时是 0xEE */
static uint8_t command(unsigned qi, uint8_t cls, uint8_t cmd, const void *data, uint32_t len)
{
    struct vring_desc *d = (void *)ring_ptr(qi, 0);
    uint16_t *avail = ring_ptr(qi, 1), n = avail[1];
    uint8_t *buf = g_ram + 0x30000;

    buf[0] = cls;
    buf[1] = cmd;
    memcpy(buf + 2, data, len);
    buf[0x100] = 0xEE;
    d[0] = (struct vring_desc){ 0x30000, 2 + len, VRING_DESC_F_NEXT, 1 };
    d[1] = (struct vring_desc){ 0x30100, 1, VRING_DESC_F_WRITE, 0 };
    avail[2 + n % 64] = 0;
    avail[1] = (uint16_t)(n + 1);
    virtio_kick(VD, qi);
    io_run(100);
    return buf[0x100];
}

static uint8_t set_pairs(uint16_t pairs)
{
    return command(4, VIRTIO_NET_CTRL_MQ, VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET, &pairs, sizeof(pairs));
}

#define NEEDS_RESET (VD->status & VIRTIO_CONFIG_S_NEEDS_RESET)
#define LINK_UP     (le16toh(g_n.cfg.status) & VIRTIO_NET_S_LINK_UP)

/* ------------------------------------------------------------------ */
/* 打开和协商                                                          */
/* ------------------------------------------------------------------ */

#define OWN (F(VIRTIO_F_VERSION_1) | F(VIRTIO_NET_F_MAC) | F(VIRTIO_NET_F_STATUS) |          \
             F(VIRTIO_NET_F_CTRL_VQ) | F(VIRTIO_NET_F_CTRL_RX) | F(VIRTIO_NET_F_CTRL_MAC_ADDR))

static void test_features(void)
{
    T_CASE("a simple back end: the device offers what the back end can do, no more");
    fresh(PASST);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock") == VMM_OK, "opened:\n%s", g_logs);
    CHECK(strstr(g_connect_path, "/run/net.sock"), "connected to %s", g_connect_path);
    CHECK_PEER("GETF GETP SETP OWNER MEM:2/2", "messages");
    CHECK_U64(offered(), OWN | F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_MRG_RXBUF),
              "no offloads, no indirect descriptors, no event index");
    CHECK(negotiate(0), "negotiated");
    CHECK_U64(g_p.set_features, F(VIRTIO_F_VERSION_1) | F(W_F_PROTOCOL) |
              F(VIRTIO_NET_F_GUEST_CSUM) | F(VIRTIO_NET_F_MRG_RXBUF),
              "the back end hears of nothing it did not offer");

    T_CASE("a rich back end: bits this process would have to help with stay hidden");
    fresh(DPDK | F(VIRTIO_NET_F_HOST_TSO4) | F(VIRTIO_NET_F_HOST_TSO6));
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=2") == VMM_OK, "opened:\n%s",
          g_logs);
    CHECK_PEER("GETF GETP SETP OWNER QNUM MEM:2/2", "messages");
    CHECK_U64(offered(), OWN | F(VIRTIO_NET_F_CSUM) | F(VIRTIO_NET_F_GUEST_CSUM) |
              F(VIRTIO_NET_F_GUEST_TSO4) | F(VIRTIO_NET_F_GUEST_TSO6) |
              F(VIRTIO_NET_F_HOST_TSO4) | F(VIRTIO_NET_F_HOST_TSO6) |
              F(VIRTIO_NET_F_MRG_RXBUF) | F(VIRTIO_NET_F_MQ) |
              F(VIRTIO_RING_F_INDIRECT_DESC) | F(VIRTIO_RING_F_EVENT_IDX),
              "CTRL_GUEST_OFFLOADS is missing, the back end would not follow");
    CHECK(negotiate(F(VIRTIO_NET_F_GUEST_TSO4)), "negotiated");
    CHECK(!(g_p.set_features & F(VIRTIO_NET_F_GUEST_TSO4)) &&
          (g_p.set_features & F(VIRTIO_NET_F_GUEST_TSO6)),
          "the back end learns what the driver takes: 0x%llx",
          (unsigned long long)g_p.set_features);
}

static void test_refused(void)
{
    T_CASE("more queue pairs than the back end has");
    fresh(DPDK);
    g_p.queues = 2;
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=3") != VMM_OK, "refused");
    CHECK_SAID("net: 3 queue pairs requested, the vhost-user back end /run/net.sock has 2");
    fresh(PASST);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=2") != VMM_OK, "refused");
    CHECK_SAID("2 queue pairs requested, the vhost-user back end /run/net.sock has 1");

    T_CASE("a back end that refuses the features fails the negotiation");
    fresh(PASST);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock") == VMM_OK, "opened");
    g_p.bad_request = W_SET_FEATURES;
    g_p.bad = REFUSE;
    CHECK(!negotiate(0), "FEATURES_OK reads 0");
}

static void test_command_line(void)
{
    static const struct { const char *arg, *why; } bad[] = {
        { "vhost-user,id=n0", "path" },
        { "vhost-user,id=n0,path=", "path must be 1 to" },
        { "vhost-user,id=n0,path=p,pcap=f", "let the back end record them" },
        { "vhost-user,id=n0,path=p,loss=1", "bad link" },
        { "vhost-user,id=n0,path=p,vhost=on", "vhost" },
    };
    struct netdev_frontend fe = { .receive = virtio_net_receive };
    struct netdev *nd = NULL;
    unsigned i;

    T_CASE("--netdev vhost-user refuses what needs the frames in this process");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_logs[0] = 0;
        CHECK(netdev_parse(bad[i].arg, &nd) != VMM_OK, "accepted: %s", bad[i].arg);
        CHECK_SAID(bad[i].why);
    }

    T_CASE("a NIC without virtqueues cannot use it");
    CHECK(netdev_parse("vhost-user,id=n0,path=p", &nd) == VMM_OK, "parsed");
    CHECK(netdev_is_outside(nd), "frames do not pass this process");
    netdev_set_frontend(nd, &fe, NULL);
    CHECK(netdev_open(nd, NULL) != VMM_OK, "refused");
    CHECK_SAID("vhost-user needs a virtio NIC");
    fe.outside = true;
    netdev_set_frontend(nd, &fe, NULL);
    CHECK(netdev_open(nd, NULL) == VMM_OK, "a virtio NIC can");
    netdev_close(nd);
    free(nd);
}

/* ------------------------------------------------------------------ */
/* 启动和停止                                                          */
/* ------------------------------------------------------------------ */

#define RING(q, en) "NUM" q ":64 BASE" q ":0 ADDR" q " CALL" q " ERR" q " EN" q ":" en " KICK" q

static void test_start(void)
{
    uint8_t on = 1;

    T_CASE("without MQ one pair goes to the back end, the control queue follows it");
    fresh(DPDK);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=2") == VMM_OK, "opened");
    CHECK(negotiate(F(VIRTIO_NET_F_MQ)), "negotiated");
    g_p.log[0] = 0;
    driver_ok(3);
    CHECK_PEER(RING("0", "1") " " RING("1", "1"), "rings 0 and 1");
    CHECK_U64(command(2, VIRTIO_NET_CTRL_RX, VIRTIO_NET_CTRL_RX_PROMISC, &on, 1), VIRTIO_NET_OK,
              "a command on queue 2 is executed here");

    T_CASE("with MQ every pair starts, only the first one receives");
    fresh(DPDK);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock,queues=2") == VMM_OK, "opened");
    CHECK(negotiate(0), "negotiated");
    g_p.log[0] = 0;
    driver_ok(5);
    CHECK_PEER(RING("0", "1") " " RING("1", "1") " " RING("2", "0") " " RING("3", "1"),
               "ring 2 is disabled");

    T_CASE("VQ_PAIRS_SET turns receiving on and off, transmitting goes on");
    settle(4);
    CHECK_U64(set_pairs(2), VIRTIO_NET_OK, "two pairs");
    CHECK_PEER("EN2:1", "messages");
    CHECK_U64(set_pairs(1), VIRTIO_NET_OK, "one pair");
    CHECK_PEER("EN2:1 EN2:0", "nothing is sent about the send queue");
    CHECK_U64(set_pairs(1), VIRTIO_NET_OK, "the same again");
    CHECK_PEER("EN2:1 EN2:0", "nothing to change");

    T_CASE("after a reset the NIC starts with one pair");
    CHECK_U64(set_pairs(2), VIRTIO_NET_OK, "two pairs");
    virtio_set_status(VD, 0);
    CHECK(negotiate(0), "negotiated");
    g_p.log[0] = 0;
    driver_ok(5);
    CHECK_PEER(RING("0", "1") " " RING("1", "1") " " RING("2", "0") " " RING("3", "1"),
               "everything is sent again");
}

static unsigned kick_events(unsigned qi)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == VD->queues[qi].kick_fd)
            return g_evl[i].events;
    return 0xEE;
}

static void test_stop(void)
{
    T_CASE("a reset does not wait for receive buffers, they never complete");
    running();
    CHECK_U64(kick_events(0), 0, "kicks go to the back end");
    CHECK_U64(kick_events(4), EPOLLIN, "commands come here");
    AVAIL_IDX(0) = 60;
    AVAIL_IDX(1) = 1;
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0 STOP1 STOP2 STOP3", "every ring is stopped");
    CHECK_U64(kick_events(0), EPOLLIN, "the kicks are back");
    virtio_set_status(VD, 0);
    CHECK_PEER("STOP0 STOP1 STOP2 STOP3", "a second reset has nothing to stop");

    T_CASE("a ring the back end does not take: the others are stopped, the driver has to reset");
    fresh(DPDK);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock") == VMM_OK && negotiate(0), "opened");
    g_p.bad_request = W_ENABLE;
    g_p.bad = REFUSE;
    g_p.log[0] = 0;
    driver_ok(3);
    CHECK(NEEDS_RESET, "status 0x%x", VD->status);
    CHECK_U64(kick_events(0), EPOLLIN, "the kicks are back");
}

static void test_interrupts_and_errors(void)
{
    T_CASE("interrupt routing changes reach the back end");
    running();
    g_irqfd = eventfd(0, EFD_NONBLOCK);
    virtio_irq_routing_changed(VD);
    CHECK_PEER("CALL0", "only queue 0 has another eventfd");
    close(g_irqfd);
    g_irqfd = -1;

    T_CASE("a ring error asks for a reset, the link stays up");
    running();
    ring_signal(g_p.err[1]);
    io_run(100);
    CHECK(NEEDS_RESET, "status 0x%x", VD->status);
    CHECK(LINK_UP, "the back end is still there");

    T_CASE("a refused VQ_PAIRS_SET changes nothing");
    running();
    g_p.bad_request = W_ENABLE;
    g_p.bad = REFUSE;
    CHECK_U64(set_pairs(2), VIRTIO_NET_ERR, "the command fails");
    CHECK_U64(g_n.pairs, 1, "one pair");
    CHECK(!NEEDS_RESET, "the device goes on");
}

/* ------------------------------------------------------------------ */
/* 后端不在了                                                          */
/* ------------------------------------------------------------------ */

static void check_unplugged(const char *when)
{
    CHECK(!LINK_UP, "%s: the link is down", when);
    CHECK(!NEEDS_RESET, "%s: no reset is asked for, status 0x%x", when, VD->status);
    CHECK_U64(count_of("lost the vhost-user back end"), 1, "one report");
}

static void test_lost(void)
{
    uint8_t generation;

    T_CASE("the back end dies: the cable is unplugged");
    running();
    AVAIL_IDX(0) = 60;
    generation = VD->config_generation;
    shutdown(g_p.sock, SHUT_RDWR);
    io_run(1000);
    check_unplugged("running");
    CHECK_U64(g_notify_config, 1, "the driver is told");
    CHECK(VD->config_generation != generation, "the config space changed");
    CHECK_SAID("net: lost the vhost-user back end /run/net.sock (pid ");
    CHECK(!strstr(g_logs, "outstanding"), "receive buffers are no requests:\n%s", g_logs);

    T_CASE("the NIC without a back end can be configured and started again");
    CHECK_U64(set_pairs(2), VIRTIO_NET_OK, "a command works");
    CHECK_U64(g_n.pairs, 2, "and takes effect");
    CHECK(negotiate(0), "negotiated again:\n%s", g_logs);
    driver_ok(5);
    CHECK_U64(VD->status, 0xF, "the driver is running");
    CHECK_U64(kick_events(0), 0, "nobody here looks at the frames");
    virtio_kick(VD, 1);
    io_run(0);
    CHECK_PEER("", "nothing is sent");
    check_unplugged("restarted");

    T_CASE("the back end dies while it is told something");
    running();
    g_p.bad = CLOSE;
    g_p.bad_request = W_ENABLE;
    CHECK_U64(set_pairs(2), VIRTIO_NET_OK, "the command does not fail");
    check_unplugged("in a command");
    fresh(DPDK);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock") == VMM_OK && negotiate(0), "opened");
    g_p.bad = CLOSE;
    g_p.bad_request = W_ADDR;
    driver_ok(3);
    check_unplugged("in DRIVER_OK");
    fresh(DPDK);
    CHECK(open_net("vhost-user,id=n0,path=/run/net.sock") == VMM_OK, "opened");
    g_p.bad = CLOSE;
    g_p.bad_request = W_SET_FEATURES;
    CHECK(negotiate(0), "FEATURES_OK");
    check_unplugged("in FEATURES_OK");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 正常几秒之内结束。front end 等回复没有超时，等错了就一直等 */
    T_HANG_GUARD(30);
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");
    ram_init();
    test_features();
    test_refused();
    test_command_line();
    test_start();
    test_stop();
    test_interrupts_and_errors();
    test_lost();
    teardown();
    close(g_vm.mem.ram_fd);
    munmap(g_ram, 2 * PART);
    return T_SUMMARY();
}
