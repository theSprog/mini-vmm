/* tests/unit/rss_steer_test.c — TAP 上的 RSS 程序：更新规则、verifier 接受它、它和 VMM 一侧算得一样、
 * 真实的 TAP 按它分流
 *
 * 判据：include/net/rss_steer.h 的约定；linux drivers/net/tun.c 的 tun_ebpf_select_queue。哈希本身
 * 由 rss_test 对照 Microsoft 的验证数据检查，这里拿 VMM 一侧的结果作对照。
 *
 * 装载程序需要 CAP_BPF。没有时，如果 tools/setup_privileges.sh 装过 minivmm-bpf，就用它重新执行自
 * 己；也没有它时，需要程序的用例打印 SKIP。
 *
 * TAP 的用例在自己的 user + net namespace 里建接口。那里面的 CAP_BPF 不算数，所以先装载程序再进去，
 * 和真实的用法（build/rss-load 装好、VMM 在 unshare -rn 里用）一样。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/bpf.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/virtio_net.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "net/rss.h"
#include "net/rss_steer.h"
#include "harness.h"
#include "rss_frames.h"

#define BPF_WRAPPER "/usr/local/libexec/minivmm-bpf"
#define NR_QUEUES   16
#define ALL         0x3Fu
#define HDR         NETDEV_VNET_HDR_LEN

int vmm_log_level = -1;
static char g_log[4096];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
}

static struct rss_config g_c;

/* 间接表的第 i 项是 i，程序的返回值就是哈希的低 7 位 */
static void identity_table(void)
{
    unsigned i;

    g_c.table_mask = RSS_TABLE_LEN - 1;
    for (i = 0; i < RSS_TABLE_LEN; i++)
        g_c.table[i] = (uint16_t)i;
}

/* 随机的一帧：地址、端口、协议、标签、选项、扩展头、分片、截断 */
static struct frame random_frame(void)
{
    static const uint8_t protos[] = { 6, 6, 6, 17, 17, 1, 59 };
    static const char *const exts[] = { "\xFF", "\xFF", "\x00\xFF", "\x2B\x3C\xFF", "\x33\xFF",
                                        "\x00\x2C\xFF", "\x3C\x3C\x3C\x3C\x3C\x3C\x3C\x3C\x3C\xFF" };
    uint8_t a[32], ports[4], proto = protos[random() % 7];
    unsigned i, vlans = random() % 8 ? random() % 2 : random() % 4;
    struct frame f;

    for (i = 0; i < sizeof(a); i++)
        a[i] = (uint8_t)random();
    for (i = 0; i < sizeof(ports); i++)
        ports[i] = (uint8_t)random();
    if (random() % 2)
        f = ipv4(vlans, proto, a, ports, random() % 4 ? 0 : random() % 11,
                 random() % 4 ? 0x4000 : (uint16_t)random());
    else
        f = ipv6(vlans, proto, a, ports, (const uint8_t *)exts[random() % 7]);
    if (random() % 8 == 0)
        f.len = ETH_HLEN + random() % (f.len - ETH_HLEN);
    return f;
}

/* 按 VMM 一侧的算法，这一帧该进哪个队列 */
static unsigned vmm_queue(const struct frame *f)
{
    uint32_t h;

    if (rss_hash_frame(&g_c, f->b, f->len, &h) == VIRTIO_NET_HASH_REPORT_NONE)
        return g_c.unclassified;
    return g_c.table[h & g_c.table_mask];
}

/* ------------------------------------------------------------------ */

/* 更新规则不需要真的 map，任何能共享映射的 fd 都行 */
static void case_update(void)
{
    struct rss_steer s = { 0 };
    int fd = memfd_create("map", MFD_CLOEXEC), dummy = open("/dev/null", O_RDONLY | O_CLOEXEC);

    T_CASE("rss_steer_update writes the half that is not in use, then switches to it");
    if (fd < 0 || dummy < 0 || ftruncate(fd, sizeof(struct rss_shared)) < 0)
        exit(2);
    CHECK_U64(rss_steer_open(&s, "t", dummy, fd), VMM_OK, "open");
    CHECK(fcntl(fd, F_GETFD) < 0, "the map fd is closed");
    rss_set_key(&g_c, ms_key, 40);
    identity_table();
    g_c.hash_types = 1;
    rss_steer_update(&s, &g_c);
    CHECK_U64(s.shared->active, 1, "active half");
    CHECK(!memcmp(&s.shared->cfg[1], &g_c, sizeof(g_c)), "all of the rules");
    CHECK_U64(s.shared->cfg[0].hash_types, 0, "the other half is untouched");
    g_c.hash_types = 2;
    rss_steer_update(&s, &g_c);
    CHECK_U64(s.shared->active, 0, "back to the first half");
    CHECK_U64(s.shared->cfg[0].hash_types, 2, "new rules");
    CHECK_U64(s.shared->cfg[1].hash_types, 1, "the old rules stay whole");
    rss_steer_close(&s);
    CHECK(fcntl(dummy, F_GETFD) < 0, "the program fd is closed");
    CHECK_PTR(s.shared, NULL, "closed");
    rss_steer_close(&s);

    T_CASE("rss_steer_open reports a map that cannot be mapped and closes both files");
    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    dummy = dup(fd);
    g_log[0] = 0;
    CHECK_U64(rss_steer_open(&s, "netdev n0", dummy, fd), VMM_ERR_SYS, "open");
    CHECK(strstr(g_log, "netdev n0"), "log: %s", g_log);
    CHECK(fcntl(fd, F_GETFD) < 0 && fcntl(dummy, F_GETFD) < 0, "closed");
}

/* 让内核用这一帧运行一次程序。内核先把头 14 字节当以太网头拿掉，再让程序看到其余的字节，所以前面
 * 垫 14 字节；挂在 TAP 上时程序从以太网头看起 */
static int run_program(int prog, const struct frame *f)
{
    uint8_t buf[ETH_HLEN + sizeof(f->b)] = { [12] = 0x88, [13] = 0xB5 };
    union bpf_attr a = { .test = { .prog_fd = (uint32_t)prog, .data_in = (uintptr_t)buf,
                                   .data_size_in = ETH_HLEN + f->len } };

    memcpy(buf + ETH_HLEN, f->b, f->len);
    if (syscall(SYS_bpf, BPF_PROG_TEST_RUN, &a, sizeof(a)) < 0) {
        printf("BPF_PROG_TEST_RUN: %s\n", strerror(errno));
        exit(2);
    }
    return (int)a.test.retval;
}

static void case_same_result(struct rss_steer *s)
{
    unsigned i, k, bad = 0, unclassified = 0;
    uint8_t key[40];

    T_CASE("the program and the VMM choose the same queue for random frames, keys and types");
    srandom(2);
    identity_table();
    g_c.unclassified = 200;
    for (i = 0; i < 100; i++) {
        for (k = 0; k < sizeof(key); k++)
            key[k] = (uint8_t)random();
        rss_set_key(&g_c, key, sizeof(key));
        g_c.hash_types = i % 2 ? ALL : random() & ALL;
        g_c.table_mask = (uint16_t)((1 << (random() % 8)) - 1);
        rss_steer_update(s, &g_c);
        for (k = 0; k < 100; k++) {
            struct frame f = random_frame();
            unsigned want = vmm_queue(&f);
            int got = run_program(s->prog_fd, &f);

            unclassified += want == 200;
            if (got != (int)want && !bad++)
                CHECK_U64(got, want, "round %u frame %u, %u bytes", i, k, f.len);
        }
    }
    CHECK_U64(bad, 0, "frames with another result");
    CHECK(unclassified > 500 && unclassified < 9000, "%u of 10000 frames had no hash",
          unclassified);
}

/* ------------------------------------------------------------------ */

static bool write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

    if (fd >= 0)
        close(fd);
    return ok;
}

static bool enter_netns(void)
{
    char uid[32], gid[32];

    snprintf(uid, sizeof(uid), "0 %u 1", (unsigned)getuid());
    snprintf(gid, sizeof(gid), "0 %u 1", (unsigned)getgid());
    return unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0 &&
           write_file("/proc/self/setgroups", "deny") && write_file("/proc/self/uid_map", uid) &&
           write_file("/proc/self/gid_map", gid);
}

static enum netdev_rx_result no_receive(void *opaque, unsigned qi, const uint8_t *f, size_t len)
{
    (void)opaque; (void)qi; (void)f; (void)len;
    abort();
}

/* 声明成 vhost 前端，事件循环就不读 TAP，由测试自己读每个队列 */
static const struct netdev_frontend fe = {
    .receive = no_receive, .outside = true, .vnet_hdr = true,
};

static struct netdev *tap_new(const char *extra)
{
    struct netdev *nd;
    char arg[128];

    snprintf(arg, sizeof(arg), "tap,id=n0,ifname=mvrss,queues=%u,vhost=on%s", NR_QUEUES, extra);
    if (netdev_parse(arg, &nd) != VMM_OK)
        exit(2);
    netdev_set_frontend(nd, &fe, NULL);
    return nd;
}

/* 从接口发帧用的 packet socket。用发送环：内核只把以太网头拷进 skb 的线性部分，其余的留在页里，和
 * 经网桥转发来的帧一样 */
struct peer {
    int      fd;
    uint8_t *ring;
    unsigned next;          /* 下一个要用的槽 */
};

static struct peer peer_open(void)
{
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = 0,
                               .sll_ifindex = (int)if_nametoindex("mvrss") };
    struct tpacket_req req = { .tp_block_size = 4096, .tp_block_nr = 1, .tp_frame_size = 2048,
                               .tp_frame_nr = 2 };
    struct ifreq ifr = { .ifr_flags = 0 };
    struct peer p = { .fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0) };

    strcpy(ifr.ifr_name, "mvrss");
    if (p.fd < 0 || ioctl(p.fd, SIOCGIFFLAGS, &ifr) < 0)
        exit(2);
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(p.fd, SIOCSIFFLAGS, &ifr) < 0 ||
        setsockopt(p.fd, SOL_PACKET, PACKET_TX_RING, &req, sizeof(req)) < 0 ||
        bind(p.fd, (struct sockaddr *)&sll, sizeof(sll)) < 0)
        exit(2);
    p.ring = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, p.fd, 0);
    if (p.ring == MAP_FAILED)
        exit(2);
    return p;
}

static void peer_send(struct peer *p, const struct frame *f)
{
    uint8_t *slot = p->ring + 2048 * (p->next++ % 2);
    struct tpacket_hdr *h = (struct tpacket_hdr *)slot;

    memcpy(slot + TPACKET_HDRLEN - sizeof(struct sockaddr_ll), f->b, f->len);
    h->tp_len = f->len;
    __atomic_store_n(&h->tp_status, TP_STATUS_SEND_REQUEST, __ATOMIC_RELEASE);
    if (send(p->fd, NULL, 0, 0) < 0) {
        printf("send: %s\n", strerror(errno));
        exit(2);
    }
}

/* 这一帧此刻在哪个 TAP 队列里，没有时返回 -1，在几个队列里都有时返回 -2。send 返回之前帧已经进了
 * TAP，所以不用等。别的帧（IPv6 邻居发现等）跳过 */
static int found_in(struct netdev *nd, const struct frame *f)
{
    uint8_t b[2048];
    int q, r = -1;
    ssize_t n;

    for (q = 0; q < NR_QUEUES; q++)
        while ((n = read(nd->q[q].fd, b, sizeof(b))) > 0)
            if (n == (ssize_t)(HDR + f->len) && !memcmp(b + HDR, f->b, f->len))
                r = r == -1 ? q : -2;
    return r;
}

static void random_rules(void)
{
    unsigned i;

    rss_set_key(&g_c, ms_key, 40);
    g_c.hash_types = ALL;
    g_c.table_mask = RSS_TABLE_LEN - 1;
    g_c.unclassified = 5;
    for (i = 0; i < RSS_TABLE_LEN; i++)
        g_c.table[i] = (uint16_t)(random() % NR_QUEUES);
}

static void case_tap(int prog, int map)
{
    struct event_loop loop;
    struct netdev *nd;
    struct peer p;
    unsigned i, k, bad = 0;
    char extra[64];

    snprintf(extra, sizeof(extra), ",rss-fds=%d:%d", prog, map);
    nd = tap_new(extra);
    if (evl_init(&loop) != VMM_OK || netdev_open(nd, &loop) != VMM_OK) {
        printf("%s\n", g_log);
        exit(2);
    }
    p = peer_open();

    T_CASE("the TAP puts every frame into the queue the rules name, also after a change");
    CHECK_U64(netdev_rss_open(nd), VMM_OK, "rss-fds= from another process");
    for (i = 0; i < 4; i++) {
        random_rules();
        CHECK_U64(netdev_set_rss(nd, &g_c), VMM_OK, "rules %u", i);
        for (k = 0; k < 100; k++) {
            struct frame f = random_frame();
            int want, got;

            /* 以太网层的最短帧由发送者负责 */
            if (f.len < 60)
                f.len = 60;
            want = (int)vmm_queue(&f);
            peer_send(&p, &f);
            got = found_in(nd, &f);
            if (got != want && !bad++)
                CHECK_U64(got, want, "rules %u frame %u, %u bytes", i, k, f.len);
        }
    }
    CHECK_U64(bad, 0, "frames in another queue");

    T_CASE("without rules the TAP follows its own flow table again");
    {
        struct frame out = ipv4(0, 6, (const uint8_t *)"\x0A\0\0\x02\x0A\0\0\x01",
                                (const uint8_t *)"\x30\x39\0\x50", 0, 0);
        struct frame back = ipv4(0, 6, (const uint8_t *)"\x0A\0\0\x01\x0A\0\0\x02",
                                 (const uint8_t *)"\0\x50\x30\x39", 0, 0);
        uint8_t hdr[HDR] = { 0 };
        struct iovec iov[2] = { { hdr, HDR }, { out.b, out.len } };
        int home = (int)(vmm_queue(&back) + 1) % NR_QUEUES;

        CHECK_U64(netdev_set_rss(nd, NULL), VMM_OK, "off");
        CHECK_U64(netdev_send(nd, (unsigned)home, iov, 2), VMM_OK, "send");
        peer_send(&p, &back);
        CHECK_U64(found_in(nd, &back), home, "the reply follows the queue it was sent on");
    }

    T_CASE("opening the TAP removes the program that the previous user left");
    {
        struct frame f = ipv4(0, 6, (const uint8_t *)"\x0A\0\0\x01\x0A\0\0\x02",
                              (const uint8_t *)"\0\x50\x30\x3A", 0, 0);
        struct rss_steer s = nd->tap.steer;
        int persist = 1, keep = dup(nd->q[0].fd), on = dup(s.prog_fd);

        for (i = 0; i < RSS_TABLE_LEN; i++)
            g_c.table[i] = 9;
        CHECK_U64(netdev_set_rss(nd, &g_c), VMM_OK, "everything to queue 9");
        peer_send(&p, &f);
        CHECK_U64(found_in(nd, &f), 9, "steered");
        ioctl(keep, TUNSETPERSIST, (unsigned long)persist);
        netdev_close(nd);
        /* netdev_close 自己会取下程序；装回去，模拟被杀掉的使用者 */
        if (ioctl(keep, TUNSETSTEERINGEBPF, &on) < 0)
            exit(2);
        close(keep);
        close(on);
        free(nd);
        nd = tap_new("");
        CHECK_U64(netdev_open(nd, &loop), VMM_OK, "reopen");
        netdev_set_queues(nd, 1);
        peer_send(&p, &f);
        CHECK_U64(found_in(nd, &f), 0, "one queue attached");
        netdev_set_queues(nd, NR_QUEUES);
        {
            uint8_t hdr[HDR] = { 0 };
            struct frame out = ipv4(0, 6, (const uint8_t *)"\x0A\0\0\x02\x0A\0\0\x01",
                                    (const uint8_t *)"\x30\x3A\0\x50", 0, 0);
            struct iovec iov[2] = { { hdr, HDR }, { out.b, out.len } };

            CHECK_U64(netdev_send(nd, 3, iov, 2), VMM_OK, "send");
        }
        peer_send(&p, &f);
        CHECK_U64(found_in(nd, &f), 3, "the kernel's flow table is in use");
        ioctl(nd->q[0].fd, TUNSETPERSIST, 0UL);
        netdev_close(nd);
    }
    munmap(p.ring, 4096);
    close(p.fd);
    evl_destroy(&loop);
    free(nd);
}

static void case_parse(void)
{
    static const char *const bad[] = { "", "3", "3:", ":4", "3:4:5", "3:4x", "-1:4", "3:-1" };
    struct netdev *nd = NULL;
    char arg[64];
    unsigned i;

    T_CASE("rss-fds= takes PROG:MAP");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(arg, sizeof(arg), "tap,id=n0,ifname=t0,rss-fds=%s", bad[i]);
        CHECK_U64(netdev_parse(arg, &nd), VMM_ERR_INVAL, "%s", arg);
    }
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0,rss-fds=13:4", &nd), VMM_OK, "valid");
    CHECK(nd->tap.rss_fds[0] == 13 && nd->tap.rss_fds[1] == 4, "%d:%d", nd->tap.rss_fds[0], nd->tap.rss_fds[1]);
    free(nd);
}

int main(int argc, char **argv)
{
    static char verifier_log[1 << 20], self[4096];
    struct rss_steer s = { 0 };
    int prog, map, r;

    r = rss_steer_load(&prog, &map, verifier_log, sizeof(verifier_log));
    if (r != VMM_OK && errno == EPERM && !getenv("RSS_TEST_NO_WRAPPER") &&
        access(BPF_WRAPPER, X_OK) == 0) {
        setenv("RSS_TEST_NO_WRAPPER", "1", 1);
        if (readlink("/proc/self/exe", self, sizeof(self) - 1) > 0)
            execl(BPF_WRAPPER, BPF_WRAPPER, "--inh-caps", "+bpf", "--ambient-caps", "+bpf",
                  self, (char *)NULL);
        errno = EPERM;
    }

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    case_parse();
    case_update();
    if (r != VMM_OK && errno == EPERM) {
        printf("  SKIP the program: loading it needs CAP_BPF, see tools/setup_privileges.sh\n");
        return T_SUMMARY();
    }
    T_CASE("the verifier accepts the program with CAP_BPF alone");
    CHECK(r == VMM_OK, "%s\n%s", strerror(errno), verifier_log);
    if (r != VMM_OK)
        return T_SUMMARY();
    CHECK_U64(rss_steer_open(&s, "test", dup(prog), dup(map)), VMM_OK, "open");
    case_same_result(&s);
    rss_steer_close(&s);
    if (enter_netns())
        case_tap(prog, map);
    else
        printf("  SKIP the TAP cases: no network namespace: %s\n", strerror(errno));
    return T_SUMMARY();
}
