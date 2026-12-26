/* tests/unit/netdev_test.c — 网络后端（src/net/netdev.c、tap.c、user.c、pcap.c）
 *
 * 判据来源：
 *   - --netdev 的语法和 id 规则：include/opts.h、QEMU util/id.c 的
 *     id_wellformed；引用规则（id 存在、一一对应、没有前端是错误）：
 *     include/net/netdev.h 的 netdev_link 契约。
 *   - TAP 的行为：linux drivers/net/tun.c。写进 TAP 的一帧原样出现在接口
 *     上（tun_get_user），接口发出的帧原样从 fd 读出（tun_put_user）；
 *     接口没 up 时写返回 EIO；同一个单队列 TAP 第二次 TUNSETIFF 得到
 *     EBUSY，同名接口不是 TAP 得到 EINVAL（tun_set_iff / tun_attach）。
 *     接口另一侧用 AF_PACKET socket 收发，它和被测代码互相独立，所以
 *     比对的是内核真正看到的帧，而不是被测代码自己的说法。
 *   - RX 流控：include/net/netdev.h。前端返回 NETDEV_RX_FULL 后后端停止
 *     读 fd、帧不丢、顺序不变，netdev_rx_resume 之后按原顺序交付。
 *   - 多队列 TAP 的分流：drivers/net/tun.c。接口发出的帧由
 *     tun_automq_select_queue 选队列：流表里有这条流（按对称哈希，
 *     tun_flow_update 在某个 fd 写入时记下那个 fd 的队列）就进那个队列，
 *     否则按哈希散到挂着的队列；摘下的队列（TUNSETQUEUE）不再收到帧。
 *     “散到各队列”用 64 条不同端口的流判定，全部落在同一个队列的概率是
 *     2^-63；“回包进同号队列”用 8 条流、交替从两个队列发出判定，碰巧全对
 *     的概率是 2^-8，而且每次运行端口相同，结果是确定的。
 *   - pcap 文件：draft-ietf-opsawg-pcap 的格式。这里按字节读回来，和前端收发的帧逐字节比较；
 *     tcpdump 读不读得懂由 e2e 测试确认。
 *   - 后端类型 user：前端发出的 ARP 请求得到网关的回答，说明 socket 两端、网络头的增减和事件
 *     循环都接对了。协议本身由 usernet_test 验证。
 *
 * TAP 用例需要建接口，所以进程先 unshare 出自己的 user + net namespace，
 * 在里面有 CAP_NET_ADMIN，不需要 root，也不碰 host 的网络。内核禁止
 * 非特权 user namespace 时（例如部分发行版的 AppArmor 限制）这部分打印
 * SKIP，解析和引用规则的用例照常运行。
 *
 * 等待一律等事件本身（前端回调 post 信号量、对端 socket 收到帧）。每次
 * 等待有 WAIT_SEC 的上限，只用来兜底“契约被破坏、事件永远不来”的情况
 * （例如帧丢了、暂停后再也没恢复），超时时报出正在等什么然后退出，
 * 而不是挂住。只有“暂停之后前端不再被调用”这一条是在证明一件事没有
 * 发生，没有信号可等，用 200 ms 的观察窗；不暂停的实现在水平触发下会在
 * 微秒级反复回调，窗口长短不影响判定。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "harness.h"

#define HANG_GUARD_SEC  60
/* 单次等待的上限：正常情况下都是毫秒级 */
#define WAIT_SEC        5
#define TAP_NAME        "mvt0"
/* IEEE 802 本地实验用 EtherType，内核自己不会发这种帧，用来从接口上的
 * 其它流量（IPv6 邻居发现等）里认出测试帧 */
#define TEST_ETHERTYPE  0x88B5

/* vmm_log 桩：所有日志都留下来，I/O 线程也会打日志，所以加锁 */
int vmm_log_level = -1;
static char g_log[8192];
static size_t g_log_len;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    int n;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    n = snprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, "%s\n", msg);
    if (n > 0 && g_log_len + (size_t)n < sizeof(g_log))
        g_log_len += (size_t)n;
    pthread_mutex_unlock(&g_log_lock);
    if (vmm_log_level >= 0)
        fprintf(stderr, "       [log] %s\n", msg);
}

static void log_clear(void)
{
    pthread_mutex_lock(&g_log_lock);
    g_log_len = 0;
    g_log[0] = '\0';
    pthread_mutex_unlock(&g_log_lock);
}

static bool log_has(const char *s)
{
    bool r;

    pthread_mutex_lock(&g_log_lock);
    r = strstr(g_log, s) != NULL;
    pthread_mutex_unlock(&g_log_lock);
    return r;
}

static int log_count(const char *s)
{
    const char *p;
    int n = 0;

    pthread_mutex_lock(&g_log_lock);
    for (p = g_log; (p = strstr(p, s)) != NULL; p += strlen(s))
        n++;
    pthread_mutex_unlock(&g_log_lock);
    return n;
}

/* ------------------------------------------------------------------ */
/* --netdev 解析                                                       */
/* ------------------------------------------------------------------ */

static void expect_parse_fail(const char *arg, const char *msg)
{
    struct netdev *nd = NULL;

    log_clear();
    CHECK_U64(netdev_parse(arg, &nd), (uint64_t)VMM_ERR_INVAL, "parse \"%s\"", arg);
    CHECK(log_has(msg), "\"%s\": log lacks \"%s\": %s", arg, msg, g_log);
    CHECK(log_has(arg), "\"%s\": error does not quote the argument: %s", arg, g_log);
    free(nd);
}

static void case_parse(void)
{
    struct netdev *nd = NULL;

    T_CASE("--netdev parses tap,id=,ifname= and rejects malformed values");
    CHECK_U64(netdev_parse("tap,id=n0,ifname=tap0", &nd), VMM_OK, "valid");
    if (nd) {
        CHECK(!strcmp(nd->id, "n0"), "id %s", nd->id);
        CHECK(!strcmp(nd->tap.ifname, "tap0"), "ifname %s", nd->tap.ifname);
        CHECK(nd->q[0].fd == -1 && nd->q[0].wake_fd == -1, "fds open at parse time");
        CHECK_U64(nd->nr_queues, 1, "one queue by default");
        free(nd);
    }
    nd = NULL;
    CHECK_U64(netdev_parse("type=tap,ifname=t-1,id=Net_0.a", &nd), VMM_OK,
              "explicit type=, any key order, id with -._");
    free(nd);
    /* 最长的合法值正好填满定长字段 */
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=a234567890123456789012345678901,"
                           "ifname=abcdefghijklmno", &nd), VMM_OK,
              "id of 31 and ifname of 15 characters");
    free(nd);

    expect_parse_fail("bridge,id=n0", "unknown type 'bridge'");
    expect_parse_fail("id=n0,ifname=t0", "missing type");
    expect_parse_fail("tap,ifname=t0", "missing property 'id'");
    expect_parse_fail("tap,id=n0", "missing property 'ifname'");
    expect_parse_fail("tap,id=n0,ifname=t0,mac=x", "unknown property 'mac'");
    expect_parse_fail("tap,id=0n,ifname=t0", "invalid id '0n'");
    expect_parse_fail("tap,id=n/0,ifname=t0", "invalid id 'n/0'");
    expect_parse_fail("tap,id=a2345678901234567890123456789012,ifname=t0",
                      "invalid id");
    expect_parse_fail("tap,id=n0,ifname=", "ifname must be");
    expect_parse_fail("tap,id=n0,ifname=abcdefghijklmnop", "ifname must be");

    T_CASE("--netdev queues= takes 1..NETDEV_MAX_QUEUES, each queue starts closed");
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0,queues=16", &nd), VMM_OK, "queues=16");
    if (nd) {
        unsigned i, open_fds = 0;

        CHECK_U64(nd->nr_queues, 16, "nr_queues");
        CHECK_U64(nd->nr_attached, 16, "all queues attached unless the frontend says otherwise");
        for (i = 0; i < nd->nr_queues; i++)
            open_fds += nd->q[i].fd != -1 || nd->q[i].wake_fd != -1 ||
                        nd->q[i].nd != nd || nd->q[i].index != i;
        CHECK_U64(open_fds, 0, "queues not set up as closed and numbered");
        free(nd);
    }
    expect_parse_fail("tap,id=n0,ifname=t0,queues=0", "queues");
    expect_parse_fail("tap,id=n0,ifname=t0,queues=17", "queues");
    expect_parse_fail("tap,id=n0,ifname=t0,queues=two", "queues");

    T_CASE("--netdev vhost= is off by default");
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0", &nd), VMM_OK, "no vhost=");
    CHECK(nd && !nd->vhost, "vhost on by default");
    free(nd);
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0,vhost=on", &nd), VMM_OK, "vhost=on");
    CHECK(nd && nd->vhost, "vhost not set");
    free(nd);
    expect_parse_fail("tap,id=n0,ifname=t0,vhost=maybe", "vhost");

    T_CASE("--netdev user needs only an id and has one queue");
    nd = NULL;
    CHECK_U64(netdev_parse("user,id=n0", &nd), VMM_OK, "user");
    CHECK(nd && nd->nr_queues == 1, "one queue");
    CHECK(nd && !netdev_has_offload(nd), "no offloads");
    free(nd);
    expect_parse_fail("user,id=n0,queues=2", "unknown property 'queues'");
    expect_parse_fail("user,id=n0,ifname=t0", "unknown property 'ifname'");

    T_CASE("--netdev pcap= works for every type, not with vhost=on");
    nd = NULL;
    CHECK_U64(netdev_parse("user,id=n0,pcap=a.pcap", &nd), VMM_OK, "user");
    CHECK(nd && !strcmp(nd->pcap_path, "a.pcap"), "path");
    free(nd);
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0,pcap=b.pcap", &nd), VMM_OK, "tap");
    CHECK(nd && !strcmp(nd->pcap_path, "b.pcap"), "path");
    free(nd);
    expect_parse_fail("user,id=n0,pcap=", "pcap must be a path");
    expect_parse_fail("tap,id=n0,ifname=t0,vhost=on,pcap=b.pcap",
                      "pcap= does not work with vhost=on");

    T_CASE("--netdev link properties work for every type with one queue in this process");
    nd = NULL;
    CHECK_U64(netdev_parse("user,id=n0,loss=1.5,duplicate=2,corrupt=0.1,reorder=3,delay=20,"
                           "rate=10,queue=50,seed=9", &nd), VMM_OK, "user");
    CHECK(nd && nd->has_link && nd->link.loss == 15000 && nd->link.duplicate == 20000 &&
          nd->link.corrupt == 1000 && nd->link.reorder == 30000 && nd->link.delay_us == 20000 &&
          nd->link.rate == 10000000 && nd->link.queue == 50 && nd->link.seed == 9, "values");
    free(nd);
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0,loss=0", &nd), VMM_OK, "tap");
    CHECK(nd && nd->has_link && !netdev_has_offload(nd), "every frame is one of the wire");
    free(nd);
    nd = NULL;
    CHECK_U64(netdev_parse("tap,id=n0,ifname=t0", &nd), VMM_OK, "without");
    CHECK(nd && !nd->has_link && netdev_has_offload(nd), "an ordinary TAP");
    free(nd);
    expect_parse_fail("user,id=n0,loss=101", "'loss' must be a percentage");
    expect_parse_fail("user,id=n0,reorder=1", "needs delay=");
    expect_parse_fail("user,id=n0,queue=10", "needs rate=");
    expect_parse_fail("tap,id=n0,ifname=t0,queues=2,delay=1", "nor with several queues");
    expect_parse_fail("tap,id=n0,ifname=t0,vhost=on,delay=1", "neither with vhost=on");

    T_CASE("--netdev user takes a congestion control and a file for a trace");
    nd = NULL;
    CHECK_U64(netdev_parse("user,id=n0,congestion=reno,tcp-trace=t.csv", &nd), VMM_OK, "user");
    CHECK(nd && !strcmp(nd->user_opts.congestion, "reno") &&
          !strcmp(nd->user_opts.trace_path, "t.csv"), "values");
    free(nd);
    expect_parse_fail("user,id=n0,congestion=", "congestion must have 1 to 15 characters");
    expect_parse_fail("user,id=n0,congestion=abcdefghijklmnop", "must have 1 to 15 characters");
    expect_parse_fail("user,id=n0,tcp-trace=", "tcp-trace must have");

    T_CASE("--netdev user takes several forwarded ports");
    nd = NULL;
    CHECK_U64(netdev_parse("user,id=n0,hostfwd=tcp::2222-:22,hostfwd=udp:0.0.0.0:53-:5353", &nd),
              VMM_OK, "user");
    CHECK(nd && nd->user_opts.nr_forwards == 2 && nd->user_opts.forwards[0].port == 2222 &&
          nd->user_opts.forwards[1].guest_port == 5353, "forwards");
    CHECK(nd && nd->user_opts.host_loopback, "the host itself can be reached by default");
    free(nd);
    CHECK_U64(netdev_parse("user,id=n0,host-loopback=off", &nd), VMM_OK, "user");
    CHECK(nd && !nd->user_opts.host_loopback, "off");
    free(nd);
    expect_parse_fail("user,id=n0,host-loopback=maybe", "host-loopback");
    expect_parse_fail("user,id=n0,hostfwd=tcp::22", "is not (tcp|udp):");
    expect_parse_fail("user,id=n0,hostfwd=tcp::1-:1,hostfwd=tcp::2-:1,hostfwd=tcp::3-:1,"
                      "hostfwd=tcp::4-:1,hostfwd=tcp::5-:1,hostfwd=tcp::6-:1,hostfwd=tcp::7-:1,"
                      "hostfwd=tcp::8-:1,hostfwd=tcp::9-:1,hostfwd=tcp::10-:1,hostfwd=tcp::11-:1,"
                      "hostfwd=tcp::12-:1,hostfwd=tcp::13-:1,hostfwd=tcp::14-:1,hostfwd=tcp::15-:1,"
                      "hostfwd=tcp::16-:1,hostfwd=tcp::17-:1", "more than 16 hostfwd");
}

/* ------------------------------------------------------------------ */
/* netdev= 引用                                                        */
/* ------------------------------------------------------------------ */

static struct netdev *mk_netdev(const char *arg)
{
    struct netdev *nd = NULL;

    if (netdev_parse(arg, &nd) != VMM_OK) {
        printf("cannot parse %s\n", arg);
        exit(2);
    }
    return nd;
}

static void case_link(void)
{
    struct netdev *n0 = mk_netdev("tap,id=n0,ifname=t0");
    struct netdev *n1 = mk_netdev("tap,id=n1,ifname=t1");
    struct netdev *dup = mk_netdev("tap,id=n0,ifname=t2");
    struct vmm_device devs[3];
    struct netdev *nets[2];

    T_CASE("netdev= references resolve one-to-one");
    memset(devs, 0, sizeof(devs));
    /* --netdev 在 --device 之后也能解析：引用只按 id 查 */
    devs[0].arg = "nic,netdev=n1";  devs[0].netdev_id = "n1";
    devs[1].arg = "plain";          /* 没有 netdev= 的设备不参与 */
    devs[2].arg = "nic,netdev=n0";  devs[2].netdev_id = "n0";
    nets[0] = n0; nets[1] = n1;
    CHECK_U64(netdev_link(devs, 3, nets, 2), VMM_OK, "two NICs, two netdevs");
    CHECK_PTR(devs[0].net, n1, "dev0 -> n1");
    CHECK_PTR(devs[1].net, NULL, "dev1 has no netdev");
    CHECK_PTR(devs[2].net, n0, "dev2 -> n0");
    CHECK(n0->user && !strcmp(n0->user, "nic,netdev=n0"), "n0 user %s", n0->user);

    T_CASE("netdev= to an unknown id is rejected");
    n0->user = n1->user = NULL;
    memset(devs, 0, sizeof(devs));
    devs[0].arg = "nic,netdev=n9"; devs[0].netdev_id = "n9";
    nets[0] = n0;
    log_clear();
    CHECK_U64(netdev_link(devs, 1, nets, 1), (uint64_t)VMM_ERR_INVAL, "unknown");
    CHECK(log_has("--device nic,netdev=n9: no --netdev with id 'n9'"), "%s", g_log);

    T_CASE("two NICs on one netdev are rejected");
    n0->user = NULL;
    memset(devs, 0, sizeof(devs));
    devs[0].arg = "a,netdev=n0"; devs[0].netdev_id = "n0";
    devs[1].arg = "b,netdev=n0"; devs[1].netdev_id = "n0";
    log_clear();
    CHECK_U64(netdev_link(devs, 2, nets, 1), (uint64_t)VMM_ERR_INVAL, "shared");
    CHECK(log_has("--device b,netdev=n0: netdev 'n0' is already used by --device a,netdev=n0"),
          "%s", g_log);

    T_CASE("a netdev no NIC uses is rejected");
    n0->user = NULL;
    memset(devs, 0, sizeof(devs));
    devs[0].arg = "a,netdev=n0"; devs[0].netdev_id = "n0";
    nets[0] = n0; nets[1] = n1;
    log_clear();
    CHECK_U64(netdev_link(devs, 1, nets, 2), (uint64_t)VMM_ERR_INVAL, "unused n1");
    CHECK(log_has("--netdev tap,id=n1,ifname=t1: not used by any --device"),
          "%s", g_log);

    T_CASE("duplicate netdev ids are rejected");
    n0->user = n1->user = NULL;
    nets[0] = n0; nets[1] = dup;
    log_clear();
    CHECK_U64(netdev_link(devs, 1, nets, 2), (uint64_t)VMM_ERR_INVAL, "dup id");
    CHECK(log_has("duplicate id 'n0'"), "%s", g_log);

    free(n0); free(n1); free(dup);
}

/* ------------------------------------------------------------------ */
/* TAP：在自己的 user + net namespace 里                               */
/* ------------------------------------------------------------------ */

static bool write_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok;

    if (fd < 0)
        return false;
    ok = write(fd, s, strlen(s)) == (ssize_t)strlen(s);
    close(fd);
    return ok;
}

static void deadline(struct timespec *t, long sec, long nsec)
{
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_sec += sec;
    t->tv_nsec += nsec;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000L;
    }
}

/* 等不到就没法继续后面的步骤：记一次失败、打印摘要后退出 */
static void wait_for(sem_t *sem, const char *what)
{
    struct timespec t;

    deadline(&t, WAIT_SEC, 0);
    while (sem_timedwait(sem, &t) < 0) {
        if (errno == EINTR)
            continue;
        T_FAILED_("timed out after %d s waiting for %s", WAIT_SEC, what);
        exit(T_SUMMARY());
    }
}

/* 必须在任何线程创建之前调用：多线程进程 unshare(CLONE_NEWUSER) 得到 EINVAL */
static bool enter_netns(char *why, size_t len)
{
    char map[64];
    uid_t uid = getuid();
    gid_t gid = getgid();

    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0) {
        snprintf(why, len, "unshare(CLONE_NEWUSER|CLONE_NEWNET): %s", strerror(errno));
        return false;
    }
    /* 写 gid_map 之前必须先禁用 setgroups（user_namespaces(7)） */
    snprintf(map, sizeof(map), "0 %u 1", (unsigned)uid);
    if (!write_file("/proc/self/setgroups", "deny") ||
        !write_file("/proc/self/uid_map", map)) {
        snprintf(why, len, "writing uid_map: %s", strerror(errno));
        return false;
    }
    snprintf(map, sizeof(map), "0 %u 1", (unsigned)gid);
    if (!write_file("/proc/self/gid_map", map)) {
        snprintf(why, len, "writing gid_map: %s", strerror(errno));
        return false;
    }
    return true;
}

static void set_up(const char *ifname, bool up)
{
    struct ifreq ifr;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, ifname);
    if (s < 0 || ioctl(s, SIOCGIFFLAGS, &ifr) < 0) {
        printf("SIOCGIFFLAGS %s: %s\n", ifname, strerror(errno));
        exit(2);
    }
    ifr.ifr_flags = up ? (ifr.ifr_flags | IFF_UP) : (ifr.ifr_flags & ~IFF_UP);
    if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
        printf("SIOCSIFFLAGS %s: %s\n", ifname, strerror(errno));
        exit(2);
    }
    close(s);
}

/* 接口另一侧：绑在 TAP 上、只收发测试 EtherType 的 packet socket */
static int open_peer(const char *ifname, int *ifindex)
{
    struct timeval tv = { .tv_sec = WAIT_SEC };
    struct sockaddr_ll sll;
    int s = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(TEST_ETHERTYPE));

    if (s < 0) {
        printf("socket(AF_PACKET): %s\n", strerror(errno));
        exit(2);
    }
    /* 帧没出现在接口上时 recv 不至于永远阻塞，见文件头 */
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(TEST_ETHERTYPE);
    sll.sll_ifindex = (int)if_nametoindex(ifname);
    if (bind(s, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
        printf("bind(AF_PACKET %s): %s\n", ifname, strerror(errno));
        exit(2);
    }
    *ifindex = sll.sll_ifindex;
    return s;
}

/* 广播目的地址、本地管理的源地址、测试 EtherType，再加一个标签 */
static size_t make_frame(uint8_t *f, const char *tag)
{
    static const uint8_t hdr[14] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01,
        TEST_ETHERTYPE >> 8, TEST_ETHERTYPE & 0xff,
    };
    size_t n = strlen(tag);

    memcpy(f, hdr, sizeof(hdr));
    memcpy(f + sizeof(hdr), tag, n);
    /* 补到以太网最短帧 60 字节（不含 FCS），对端 socket 收到的就是这么长 */
    memset(f + sizeof(hdr) + n, 0, 60 - sizeof(hdr) - n);
    return 60;
}

static void peer_send(int s, int ifindex, const char *tag)
{
    struct sockaddr_ll sll;
    uint8_t f[60];
    size_t n = make_frame(f, tag);

    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = ifindex;
    sll.sll_halen = 6;
    memset(sll.sll_addr, 0xff, 6);
    if (sendto(s, f, n, 0, (struct sockaddr *)&sll, sizeof(sll)) != (ssize_t)n) {
        printf("sendto: %s\n", strerror(errno));
        exit(2);
    }
}

/* 假前端：记下交付的测试帧，full 时一律回 NETDEV_RX_FULL */
struct fake_nic {
    pthread_mutex_t lock;
    bool  full;
    int   full_calls;           /* full 期间被调用的次数（任何帧） */
    int   n;                    /* 收下的测试帧 */
    char  tags[8][16];
    sem_t got;                  /* 每收下一个测试帧 post 一次 */
    sem_t refused;              /* 每回一次 FULL post 一次 */
};

static enum netdev_rx_result fake_receive(void *opaque, unsigned qi, const uint8_t *f,
                                          size_t len)
{
    struct fake_nic *nic = opaque;
    enum netdev_rx_result r = NETDEV_RX_DONE;

    (void)qi;
    pthread_mutex_lock(&nic->lock);
    if (nic->full) {
        nic->full_calls++;
        r = NETDEV_RX_FULL;
        sem_post(&nic->refused);
    } else if (len >= 20 && f[12] == (TEST_ETHERTYPE >> 8) &&
               f[13] == (TEST_ETHERTYPE & 0xff) && nic->n < 8) {
        snprintf(nic->tags[nic->n++], sizeof(nic->tags[0]), "%.6s",
                 (const char *)f + 14);
        sem_post(&nic->got);
    }
    pthread_mutex_unlock(&nic->lock);
    return r;
}

static const struct netdev_frontend plain_fe = { .receive = fake_receive };

/* ------------------------------------------------------------------ */
/* 后端类型 user 和 pcap：不需要 namespace                             */
/* ------------------------------------------------------------------ */

/* 收下一帧原样记住的前端 */
struct last_frame {
    size_t  len;
    uint8_t data[256];
    sem_t   got;
};

static enum netdev_rx_result keep_frame(void *opaque, unsigned qi, const uint8_t *f, size_t len)
{
    struct last_frame *l = opaque;

    (void)qi;
    l->len = len;
    memcpy(l->data, f, len < sizeof(l->data) ? len : sizeof(l->data));
    sem_post(&l->got);
    return NETDEV_RX_DONE;
}

/* 10.0.2.15 问 10.0.2.2 的 MAC */
static const uint8_t arp_request[42] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x52, 0x54, 0, 0x12, 0x34, 0x56, 0x08, 0x06,
    0, 1, 8, 0, 6, 4, 0, 1, 0x52, 0x54, 0, 0x12, 0x34, 0x56, 10, 0, 2, 15,
    0, 0, 0, 0, 0, 0, 10, 0, 2, 2,
};

/* 读出整个文件，返回长度 */
static size_t read_all(const char *path, uint8_t *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, cap);

    CHECK(n >= 0, "%s: %s", path, strerror(errno));
    if (fd >= 0)
        close(fd);
    return n < 0 ? 0 : (size_t)n;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

/* 文件里 off 处是一条记录，内容是 frame。返回下一条的位置 */
static size_t check_record(const uint8_t *file, size_t size, size_t off, const uint8_t *frame,
                           size_t len, const char *what)
{
    CHECK(off + 16 + len <= size, "%s: file ends at %zu", what, size);
    if (off + 16 + len > size)
        return size;
    CHECK(rd32(file + off) > 1600000000u, "%s: seconds", what);
    CHECK(rd32(file + off + 4) < 1000000000u, "%s: nanoseconds", what);
    CHECK_U64(rd32(file + off + 8), len, "%s: captured length", what);
    CHECK_U64(rd32(file + off + 12), len, "%s: original length", what);
    CHECK(!memcmp(file + off + 16, frame, len), "%s: contents", what);
    return off + 16 + len;
}

static char g_pcap[] = "/tmp/netdev_test_XXXXXX";

/* 前端带不带网络头各跑一遍：文件里的内容应该一样 */
static void check_user(bool vnet_hdr, const char *props)
{
    static const uint8_t magic[24] = {
        0x4d, 0x3c, 0xb2, 0xa1, 2, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 1, 0, 0, 0,
    };
    const struct netdev_frontend fe = { .receive = keep_frame, .vnet_hdr = vnet_hdr };
    size_t hdr = vnet_hdr ? NETDEV_VNET_HDR_LEN : 0, size, off;
    uint8_t zero[NETDEV_VNET_HDR_LEN] = { 0 }, file[1024];
    /* 网络头和帧都切开，两处边界都不在段的边界上 */
    struct iovec iov[3] = {
        { zero, hdr / 2 }, { zero, hdr - hdr / 2 }, { (void *)arp_request, sizeof(arp_request) },
    };
    struct last_frame last = { 0 };
    struct event_loop loop;
    struct netdev *nd;
    struct stat st;
    char arg[128];

    sem_init(&last.got, 0, 0);
    snprintf(arg, sizeof(arg), "user,id=n0,pcap=%s%s", g_pcap, props);
    nd = mk_netdev(arg);
    netdev_set_frontend(nd, &fe, &last);
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    CHECK_U64(netdev_send(nd, 0, iov, 3), VMM_OK, "netdev_send");
    wait_for(&last.got, "the answer of the gateway");
    evl_stop(&loop);
    CHECK_U64(last.len, hdr + 60, "length of the answer");
    CHECK(!memcmp(last.data, zero, hdr), "virtio net header is zero");
    CHECK(!memcmp(last.data + hdr, "\x52\x54\0\x12\x34\x56\x52\x55\x0a\0\x02\x02\x08\x06", 14),
          "from the gateway to the guest");
    CHECK_U64(last.data[hdr + 21], 2, "ARP reply");

    size = read_all(g_pcap, file, sizeof(file));
    CHECK(!memcmp(file, magic, sizeof(magic)), "file header");
    off = check_record(file, size, 24, arp_request, sizeof(arp_request), "request");
    off = check_record(file, size, off, last.data + hdr, 60, "answer");
    CHECK_U64(size, off, "nothing else in the file");
    CHECK(stat(g_pcap, &st) == 0 && (st.st_mode & 0777) == 0600, "mode %o", st.st_mode & 0777);

    log_clear();
    netdev_close(nd);
    CHECK(log_has("eth.rx 1 eth.tx 1 arp.rx 1"), "%s", g_log);
    CHECK(log_has("2 frames written to"), "%s", g_log);
    evl_destroy(&loop);
    free(nd);
}

static void case_user(void)
{
    int fd = mkstemp(g_pcap);

    if (fd < 0) {
        printf("mkstemp: %s\n", strerror(errno));
        exit(2);
    }
    close(fd);
    /* 由 pcap_open 新建，权限才是它定的 */
    unlink(g_pcap);
    T_CASE("user: the gateway answers a NIC, pcap holds both frames");
    check_user(false, "");
    unlink(g_pcap);
    T_CASE("user: the same with virtio net headers, which are not in the pcap");
    check_user(true, "");
    unlink(g_pcap);
    T_CASE("user: the same through a link with a delay");
    check_user(true, ",delay=1");
}

static void case_pcap_errors(void)
{
    const struct rlimit small = { .rlim_cur = 24 + 16 + 42 + 20, .rlim_max = RLIM_INFINITY };
    struct iovec iov = { (void *)arp_request, sizeof(arp_request) };
    struct last_frame last = { 0 };
    struct rlimit old;
    struct event_loop loop;
    uint8_t file[1024];
    struct netdev *nd;
    char arg[128];
    size_t size;

    T_CASE("pcap: a file that cannot be created stops the start, with nothing left open");
    sem_init(&last.got, 0, 0);
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    nd = mk_netdev("user,id=n0,pcap=/nonexistent/a.pcap");
    netdev_set_frontend(nd, &(struct netdev_frontend){ .receive = keep_frame }, &last);
    log_clear();
    CHECK_U64(netdev_open(nd, &loop), (uint64_t)VMM_ERR_SYS, "netdev_open");
    CHECK(log_has("pcap=/nonexistent/a.pcap: No such file"), "%s", g_log);
    CHECK(nd->q[0].fd == -1 && !nd->user_stack, "back end opened");
    free(nd);
    nd = mk_netdev("user,id=n0,pcap=/dev/full");
    netdev_set_frontend(nd, &(struct netdev_frontend){ .receive = keep_frame }, &last);
    CHECK_U64(netdev_open(nd, &loop), (uint64_t)VMM_ERR_SYS, "netdev_open");
    CHECK(log_has("cannot write the file header"), "%s", g_log);
    free(nd);
    nd = mk_netdev("user,id=n0,tcp-trace=/nonexistent/t.csv");
    netdev_set_frontend(nd, &(struct netdev_frontend){ .receive = keep_frame }, &last);
    CHECK_U64(netdev_open(nd, &loop), (uint64_t)VMM_ERR_SYS, "netdev_open");
    CHECK(log_has("tcp-trace=/nonexistent/t.csv: No such file"), "%s", g_log);
    free(nd);
    nd = mk_netdev("user,id=n0,congestion=vegas");
    netdev_set_frontend(nd, &(struct netdev_frontend){ .receive = keep_frame }, &last);
    CHECK_U64(netdev_open(nd, &loop), (uint64_t)VMM_ERR_INVAL, "netdev_open");
    CHECK(log_has("unknown congestion control 'vegas'"), "%s", g_log);
    free(nd);

    /* 文件大小的上限让第二条记录只写进去一部分，和磁盘写满一样 */
    T_CASE("pcap: when the disk fills up the capture stops, the frames still flow");
    snprintf(arg, sizeof(arg), "user,id=n0,pcap=%s", g_pcap);
    nd = mk_netdev(arg);
    netdev_set_frontend(nd, &(struct netdev_frontend){ .receive = keep_frame }, &last);
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &old);
    setrlimit(RLIMIT_FSIZE, &small);
    log_clear();
    CHECK_U64(netdev_send(nd, 0, &iov, 1), VMM_OK, "first");
    CHECK_U64(netdev_send(nd, 0, &iov, 1), VMM_OK, "second");
    CHECK_U64(netdev_send(nd, 0, &iov, 1), VMM_OK, "third");
    setrlimit(RLIMIT_FSIZE, &old);
    CHECK_U64(log_count("capture stopped after 1 frames"), 1, "warned once: %s", g_log);
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    wait_for(&last.got, "the first answer");
    wait_for(&last.got, "the second answer");
    wait_for(&last.got, "the third answer");
    evl_stop(&loop);
    size = read_all(g_pcap, file, sizeof(file));
    CHECK_U64(size, 24 + 16 + 42 + 20, "nothing after the torn record");
    check_record(file, size, 24, arp_request, sizeof(arp_request), "first");
    netdev_close(nd);
    evl_destroy(&loop);
    free(nd);
    unlink(g_pcap);
}

static void case_tap(void)
{
    struct fake_nic nic;
    struct event_loop loop;
    struct netdev *nd, *busy, *lo;
    struct timespec until;
    uint8_t f[60], got[128];
    struct iovec iov[2];
    int peer, ifindex, i;
    ssize_t n;

    memset(&nic, 0, sizeof(nic));
    pthread_mutex_init(&nic.lock, NULL);
    sem_init(&nic.got, 0, 0);
    sem_init(&nic.refused, 0, 0);

    T_CASE("netdev_open creates the TAP and warns while it is down");
    nd = mk_netdev("tap,id=n0,ifname=" TAP_NAME);
    netdev_set_frontend(nd, &plain_fe, &nic);
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    log_clear();
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    CHECK(if_nametoindex(TAP_NAME) != 0, "interface %s does not exist", TAP_NAME);
    CHECK(log_has("TAP " TAP_NAME " is down"), "no down warning: %s", g_log);
    /* 不关 IPv6 的话 up 之后内核会往接口上发邻居发现，测试帧靠 EtherType
     * 区分，这里关掉只是少些干扰；内核没编 IPv6 时文件不存在，无妨 */
    write_file("/proc/sys/net/ipv6/conf/" TAP_NAME "/disable_ipv6", "1");
    set_up(TAP_NAME, true);
    peer = open_peer(TAP_NAME, &ifindex);

    T_CASE("netdev_send: an iovec frame appears on the interface unchanged");
    make_frame(f, "TX-one");
    iov[0].iov_base = f;      iov[0].iov_len = 14;
    iov[1].iov_base = f + 14; iov[1].iov_len = sizeof(f) - 14;
    CHECK_U64(netdev_send(nd, 0, iov, 2), VMM_OK, "netdev_send");
    n = recv(peer, got, sizeof(got), 0);
    CHECK(n >= 0, "no test frame on the interface within %d s: %s",
          WAIT_SEC, strerror(errno));
    CHECK_U64(n, sizeof(f), "frame length on the interface");
    CHECK(n == (ssize_t)sizeof(f) && !memcmp(got, f, sizeof(f)), "frame bytes differ");
    CHECK_U64(nd->q[0].stats.tx_frames, 1, "tx_frames");
    CHECK_U64(nd->q[0].stats.tx_bytes, sizeof(f), "tx_bytes");

    T_CASE("frames sent to the interface reach the frontend on the io thread");
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    peer_send(peer, ifindex, "RX-one");
    wait_for(&nic.got, "RX-one at the frontend");
    CHECK(!strcmp(nic.tags[0], "RX-one"), "got %s", nic.tags[0]);

    T_CASE("a full frontend pauses reading; resume delivers in order");
    pthread_mutex_lock(&nic.lock);
    nic.full = true;
    pthread_mutex_unlock(&nic.lock);
    peer_send(peer, ifindex, "RX-A");
    peer_send(peer, ifindex, "RX-B");
    peer_send(peer, ifindex, "RX-C");
    /* 第一次 FULL，加上 rx_pause 置位后的那次重试 */
    wait_for(&nic.refused, "the first NETDEV_RX_FULL");
    wait_for(&nic.refused, "the retry after rx_blocked is set");
    deadline(&until, 0, 200 * 1000 * 1000);
    CHECK(sem_timedwait(&nic.refused, &until) < 0 && errno == ETIMEDOUT,
          "frontend called again while paused (io thread keeps polling)");
    pthread_mutex_lock(&nic.lock);
    CHECK_U64(nic.full_calls, 2, "calls while full");
    nic.full = false;
    pthread_mutex_unlock(&nic.lock);
    CHECK(__atomic_load_n(&nd->q[0].rx_blocked, __ATOMIC_SEQ_CST), "rx_blocked not set");
    netdev_rx_resume(nd, 0);    /* 主线程调用：任意线程都可以 */
    for (i = 0; i < 3; i++)
        wait_for(&nic.got, "RX-A, RX-B, RX-C after netdev_rx_resume");
    CHECK(!strcmp(nic.tags[1], "RX-A") && !strcmp(nic.tags[2], "RX-B") &&
          !strcmp(nic.tags[3], "RX-C"),
          "order after resume: %s %s %s", nic.tags[1], nic.tags[2], nic.tags[3]);
    /* 恢复之后读 fd 的状态也恢复了：新帧照常到达 */
    peer_send(peer, ifindex, "RX-D");
    wait_for(&nic.got, "RX-D after the TAP fd is polled again");
    CHECK(!strcmp(nic.tags[4], "RX-D"), "after resume got %s", nic.tags[4]);

    T_CASE("a second open of the same TAP reports EBUSY");
    busy = mk_netdev("tap,id=n1,ifname=" TAP_NAME);
    netdev_set_frontend(busy, &plain_fe, &nic);
    log_clear();
    CHECK_U64(netdev_open(busy, &loop), (uint64_t)VMM_ERR_SYS, "second open");
    CHECK(log_has("another process already has it open"), "%s", g_log);
    CHECK(busy->q[0].fd == -1 && busy->q[0].wake_fd == -1, "fds left open after failure");

    T_CASE("an existing non-TAP interface reports EINVAL");
    lo = mk_netdev("tap,id=n2,ifname=lo");
    netdev_set_frontend(lo, &plain_fe, &nic);
    log_clear();
    CHECK_U64(netdev_open(lo, &loop), (uint64_t)VMM_ERR_SYS, "open lo");
    CHECK(log_has("exists but is not a single-queue TAP"), "%s", g_log);

    evl_stop(&loop);
    CHECK_U64(nd->q[0].stats.rx_pauses, 1, "rx_pauses");
    CHECK(nd->q[0].stats.rx_frames >= 5, "rx_frames %llu",
          (unsigned long long)nd->q[0].stats.rx_frames);

    T_CASE("sending while the interface is down fails with EIO, warned once");
    set_up(TAP_NAME, false);
    log_clear();
    CHECK_U64(netdev_send(nd, 0, iov, 2), (uint64_t)VMM_ERR_SYS, "send while down");
    CHECK_U64(netdev_send(nd, 0, iov, 2), (uint64_t)VMM_ERR_SYS, "send while down");
    CHECK_U64(nd->q[0].stats.tx_errors, 2, "tx_errors");
    CHECK(log_has("Input/output error"), "%s", g_log);
    CHECK_U64(log_count("sending a frame failed"), 1, "failure warnings: %s", g_log);

    netdev_close(nd);
    evl_destroy(&loop);
    close(peer);
    free(nd); free(busy); free(lo);
    sem_destroy(&nic.got);
    sem_destroy(&nic.refused);
}

/* ------------------------------------------------------------------ */
/* 多队列 TAP                                                          */
/* ------------------------------------------------------------------ */

#define TAP_MQ_NAME     "mvt1"
#define MQ_FLOWS        64

/* 假前端：按 UDP 源端口记下每一帧从哪个队列来 */
struct mq_nic {
    pthread_mutex_t lock;
    int   queue_of[MQ_FLOWS];   /* 端口 1000+i 的帧来自哪个队列，-1 表示没到 */
    int   n;
    int   strays;               /* 不在线程 io-<队列号> 上交来的帧 */
    sem_t got;
};

static enum netdev_rx_result mq_receive(void *opaque, unsigned qi, const uint8_t *f, size_t len)
{
    struct mq_nic *nic = opaque;
    unsigned port;
    char name[16];

    /* 以太网头 14 + IPv4 头 20 + UDP 头 8；只认测试自己的帧（目的端口 9） */
    if (len < 42 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17 || f[36] != 0 || f[37] != 9)
        return NETDEV_RX_DONE;
    port = (unsigned)f[34] << 8 | f[35];
    pthread_getname_np(pthread_self(), name, sizeof(name));
    pthread_mutex_lock(&nic->lock);
    nic->strays += strncmp(name, "io-", 3) || (unsigned)(name[3] - '0') != qi;
    if (port >= 1000 && port < 1000 + MQ_FLOWS && nic->queue_of[port - 1000] < 0) {
        nic->queue_of[port - 1000] = (int)qi;
        nic->n++;
        sem_post(&nic->got);
    }
    pthread_mutex_unlock(&nic->lock);
    return NETDEV_RX_DONE;
}

static const struct netdev_frontend mq_fe = { .receive = mq_receive };

/* 10.0.0.<sip>:sport -> 10.0.0.<dip>:dport 的 UDP 帧，IP 头校验和填好 */
static size_t make_udp(uint8_t *f, uint8_t sip, unsigned sport, uint8_t dip, unsigned dport)
{
    static const uint8_t eth[14] = { 0x02, 0, 0, 0, 0, 0x02, 0x02, 0, 0, 0, 0, 0x01, 0x08, 0x00 };
    uint32_t sum = 0;
    int i;

    memset(f, 0, 60);
    memcpy(f, eth, 14);
    f[14] = 0x45;
    f[17] = 28;                         /* IP 总长：20 + 8 */
    f[22] = 64;
    f[23] = 17;
    f[26] = 10; f[29] = sip;
    f[30] = 10; f[33] = dip;
    for (i = 14; i < 34; i += 2)
        sum += (uint32_t)f[i] << 8 | f[i + 1];
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    f[24] = (uint8_t)(~sum >> 8);
    f[25] = (uint8_t)~sum;
    f[34] = (uint8_t)(sport >> 8); f[35] = (uint8_t)sport;
    f[36] = (uint8_t)(dport >> 8); f[37] = (uint8_t)dport;
    f[39] = 8;                          /* UDP 长度 */
    return 60;
}

/* 接口发出的帧（进 TAP）：来自 10.0.0.2:1000+i 的流 */
static void mq_inject(int s, int ifindex, unsigned i)
{
    struct sockaddr_ll sll;
    uint8_t f[60];
    size_t n = make_udp(f, 2, 1000 + i, 1, 9);

    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = ifindex;
    sll.sll_halen = 6;
    memcpy(sll.sll_addr, f, 6);
    if (sendto(s, f, n, 0, (struct sockaddr *)&sll, sizeof(sll)) != (ssize_t)n) {
        printf("sendto: %s\n", strerror(errno));
        exit(2);
    }
}

/* 把 first..first+count-1 这些流各注入一帧，等它们全部到达前端 */
static void mq_round(struct mq_nic *nic, int s, int ifindex, unsigned first, unsigned count)
{
    unsigned i;

    pthread_mutex_lock(&nic->lock);
    for (i = 0; i < MQ_FLOWS; i++)
        nic->queue_of[i] = -1;
    nic->n = 0;
    pthread_mutex_unlock(&nic->lock);
    for (i = first; i < first + count; i++)
        mq_inject(s, ifindex, i);
    for (i = 0; i < count; i++)
        wait_for(&nic->got, "injected UDP flows at the frontend");
}

static void case_tap_mq(void)
{
    struct mq_nic nic;
    static struct event_loop loops[2];
    struct event_loop *const lp[2] = { &loops[0], &loops[1] };
    struct netdev *nd;
    struct netdev_stats sum;
    unsigned i, on[2] = { 0, 0 }, right = 0;
    int peer, ifindex;

    memset(&nic, 0, sizeof(nic));
    pthread_mutex_init(&nic.lock, NULL);
    sem_init(&nic.got, 0, 0);

    T_CASE("queues=2: the TAP opens multi-queue with only the first queue attached");
    nd = mk_netdev("tap,id=m0,ifname=" TAP_MQ_NAME ",queues=2");
    netdev_set_frontend(nd, &mq_fe, &nic);
    CHECK_U64(netdev_set_queues(nd, 1), VMM_OK, "before open: only recorded");
    CHECK(nd->q[0].fd == -1, "set_queues opened something");
    for (i = 0; i < 2; i++)
        CHECK_U64(evl_init(&loops[i]), VMM_OK, "evl_init");
    netdev_set_loops(nd, lp, 2);
    log_clear();
    CHECK_U64(netdev_open(nd, NULL), VMM_OK, "netdev_open");
    CHECK(log_has("attached with 2 queues"), "%s", g_log);
    CHECK_U64(nd->nr_attached, 1, "attached after open");
    write_file("/proc/sys/net/ipv6/conf/" TAP_MQ_NAME "/disable_ipv6", "1");
    set_up(TAP_MQ_NAME, true);
    peer = open_peer(TAP_MQ_NAME, &ifindex);
    for (i = 0; i < 2; i++)
        CHECK_U64(evl_start(&loops[i], i ? "io-1" : "io-0"), VMM_OK, "evl_start");
    mq_round(&nic, peer, ifindex, 0, MQ_FLOWS);
    for (i = 0; i < MQ_FLOWS; i++)
        on[nic.queue_of[i] == 1]++;
    CHECK_U64(on[1], 0, "frames on the detached queue (queue 0 got %u)", on[0]);

    T_CASE("netdev_set_queues: attached queues share unknown flows");
    CHECK_U64(netdev_set_queues(nd, 0), (uint64_t)VMM_ERR_INVAL, "0 queues");
    CHECK_U64(netdev_set_queues(nd, 3), (uint64_t)VMM_ERR_INVAL, "more than the TAP has");
    CHECK_U64(netdev_set_queues(nd, 2), VMM_OK, "attach queue 1");
    CHECK_U64(nd->nr_attached, 2, "attached");
    mq_round(&nic, peer, ifindex, 0, MQ_FLOWS);
    on[0] = on[1] = 0;
    for (i = 0; i < MQ_FLOWS; i++)
        on[nic.queue_of[i] == 1]++;
    CHECK(on[0] && on[1], "%d flows: queue 0 got %u, queue 1 got %u", MQ_FLOWS, on[0], on[1]);

    T_CASE("a flow sent on queue k gets its replies on queue k");
    for (i = 0; i < 8; i++) {
        uint8_t f[60];
        struct iovec iov = { .iov_base = f, .iov_len = make_udp(f, 1, 9, 2, 1000 + i) };

        CHECK_U64(netdev_send(nd, i % 2, &iov, 1), VMM_OK, "send flow %u on queue %u", i, i % 2);
    }
    mq_round(&nic, peer, ifindex, 0, 8);
    for (i = 0; i < 8; i++)
        right += nic.queue_of[i] == (int)(i % 2);
    CHECK_U64(right, 8, "replies on the queue their flow was sent from");
    CHECK_U64(nd->q[1].stats.tx_frames, 4, "tx frames counted on queue 1");

    T_CASE("netdev_set_queues: a detached queue stops receiving");
    CHECK_U64(netdev_set_queues(nd, 1), VMM_OK, "detach queue 1");
    mq_round(&nic, peer, ifindex, 0, 8);
    for (i = 0, right = 0; i < 8; i++)
        right += nic.queue_of[i] == 0;
    CHECK_U64(right, 8, "flows recorded on queue 1 now arrive on queue 0");

    T_CASE("a single-queue open of a multi-queue TAP reports EINVAL with a hint");
    {
        struct netdev *single = mk_netdev("tap,id=s0,ifname=" TAP_MQ_NAME);

        netdev_set_frontend(single, &mq_fe, &nic);
        log_clear();
        CHECK_U64(netdev_open(single, &loops[0]), (uint64_t)VMM_ERR_SYS, "open");
        CHECK(log_has("is not a single-queue TAP"), "%s", g_log);
        free(single);
    }

    T_CASE("each queue is read on its own loop, the total adds the queues up");
    for (i = 0; i < 2; i++)
        evl_stop(&loops[i]);
    CHECK_U64(nic.strays, 0, "frames delivered on the other queue's thread");
    sum = netdev_total(nd);
    CHECK(nd->q[1].stats.rx_frames > 0, "nothing on queue 1");
    CHECK_U64(sum.rx_frames, nd->q[0].stats.rx_frames + nd->q[1].stats.rx_frames, "rx total");
    CHECK_U64(sum.tx_frames, 8, "tx total");
    log_clear();
    netdev_close(nd);
    CHECK(log_has("queue 1 rx"), "per-queue counts at close: %s", g_log);
    for (i = 0; i < 2; i++)
        evl_destroy(&loops[i]);
    close(peer);
    free(nd);
    sem_destroy(&nic.got);
}

/* ------------------------------------------------------------------ */
/* vhost=on：后端不读 TAP，由用例扮演读 TAP 的一方                      */
/* ------------------------------------------------------------------ */

#define TAP_VH_NAME     "mvt2"

static int g_vh_closed_fd = -2;     /* close 回调时队列 0 的 fd */

static void vh_close(void *opaque)
{
    g_vh_closed_fd = ((struct netdev *)opaque)->q[0].fd;
}

static enum netdev_rx_result vh_receive(void *opaque, unsigned qi, const uint8_t *f, size_t len)
{
    (void)opaque; (void)qi; (void)f; (void)len;
    abort();
}

static const struct netdev_frontend vh_fe = {
    .receive = vh_receive, .close = vh_close, .vhost = true, .vnet_hdr = true,
};

/* 目的地址 dst、标签 tag 的一帧从接口发出，进 TAP */
static void vh_send(int s, const uint8_t dst[6], const char *tag)
{
    uint8_t f[60];

    make_frame(f, tag);
    memcpy(f, dst, 6);
    if (send(s, f, sizeof(f), 0) != (ssize_t)sizeof(f)) {
        printf("send: %s\n", strerror(errno));
        exit(2);
    }
}

/* 依次读出 TAP 队列 0 里的测试帧，标签的第一个字符拼成一串。发送在 send 返回
 * 之前就进了 TAP 队列，所以读到 EAGAIN 就是全部 */
static const char *vh_tags(struct netdev *nd)
{
    static char tags[64];
    uint8_t f[256];
    size_t n = 0;

    while (read(nd->q[0].fd, f, sizeof(f)) > 0)
        if (f[NETDEV_VNET_HDR_LEN + 12] == (TEST_ETHERTYPE >> 8) && n + 1 < sizeof(tags))
            tags[n++] = (char)f[NETDEV_VNET_HDR_LEN + 14];
    tags[n] = 0;
    return tags;
}

/* 发给 自己、别人、广播、一个组播地址 各一帧，返回到达 TAP 的那些 */
static const uint8_t VH_ME[6] = { 2, 0, 0, 0, 0, 0x10 }, VH_OTHER[6] = { 2, 0, 0, 0, 0, 0x20 },
                     VH_BC[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
                     VH_MC[6] = { 1, 0, 0x5e, 0, 0, 0x30 };

static const char *vh_probe(struct netdev *nd, int s)
{
    vh_send(s, VH_ME, "m");
    vh_send(s, VH_OTHER, "o");
    vh_send(s, VH_BC, "b");
    vh_send(s, VH_MC, "c");
    return vh_tags(nd);
}

static void case_tap_vhost(void)
{
    struct event_loop loop;
    struct netdev *nd, *plain;
    uint8_t filter[2][6];
    const char *got;
    int peer, ifindex, keep, one = 1;
    unsigned i, armed = 0;

    T_CASE("vhost=on: only a frontend that hands its queues to vhost-net may use it");
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    plain = mk_netdev("tap,id=v0,ifname=" TAP_VH_NAME ",vhost=on");
    netdev_set_frontend(plain, &plain_fe, NULL);
    log_clear();
    CHECK_U64(netdev_open(plain, &loop), (uint64_t)VMM_ERR_INVAL, "open");
    CHECK(log_has("needs a virtio NIC"), "%s", g_log);
    free(plain);

    T_CASE("vhost=on: the event loop does not watch the TAP");
    nd = mk_netdev("tap,id=v0,ifname=" TAP_VH_NAME ",vhost=on");
    netdev_set_frontend(nd, &vh_fe, nd);
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "open");
    for (i = 0; i < EVL_MAX_HANDLERS; i++)
        armed += loop.slots[i].fn && loop.slots[i].fd == nd->q[0].fd;
    CHECK_U64(armed, 0, "TAP fd registered");
    write_file("/proc/sys/net/ipv6/conf/" TAP_VH_NAME "/disable_ipv6", "1");
    set_up(TAP_VH_NAME, true);
    peer = open_peer(TAP_VH_NAME, &ifindex);

    /* tun.c 的 update_filter、run_filter */
    T_CASE("netdev_set_rx_filter: the TAP drops what the filter does not list");
    memcpy(filter[0], VH_ME, 6);
    memcpy(filter[1], VH_BC, 6);
    got = vh_probe(nd, peer);
    CHECK(!strcmp(got, "mobc"), "no filter: got %s", got);
    CHECK_U64(netdev_set_rx_filter(nd, false, (const uint8_t (*)[6])filter, 2), VMM_OK, "set");
    got = vh_probe(nd, peer);
    CHECK(!strcmp(got, "mb"), "own and broadcast: got %s", got);
    CHECK_U64(netdev_set_rx_filter(nd, true, (const uint8_t (*)[6])filter, 2), VMM_OK, "set");
    got = vh_probe(nd, peer);
    CHECK(!strcmp(got, "mbc"), "allmulti: got %s", got);
    CHECK_U64(netdev_set_rx_filter(nd, false, NULL, 0), VMM_OK, "clear");
    got = vh_probe(nd, peer);
    CHECK(!strcmp(got, "mobc"), "cleared: got %s", got);

    T_CASE("netdev_rx_drain: frames queued before it are gone, later ones arrive");
    vh_send(peer, VH_ME, "1");
    vh_send(peer, VH_ME, "2");
    CHECK_U64(netdev_rx_drain(nd), VMM_OK, "drain");
    vh_send(peer, VH_ME, "3");
    got = vh_tags(nd);
    CHECK(!strcmp(got, "3"), "got %s", got);

    T_CASE("netdev_close: the frontend is told before the queue fds are closed");
    /* 让接口活过关闭，留着过滤器给下一个使用者 */
    CHECK_U64(netdev_set_rx_filter(nd, false, (const uint8_t (*)[6])filter, 2), VMM_OK, "set");
    keep = nd->q[0].fd;
    if (ioctl(keep, TUNSETPERSIST, one) < 0) {
        printf("TUNSETPERSIST: %s\n", strerror(errno));
        exit(2);
    }
    netdev_close(nd);
    CHECK_U64(g_vh_closed_fd, keep, "fd still open in the close callback");
    CHECK(nd->q[0].fd == -1, "closed afterwards");

    T_CASE("netdev_open clears a filter the previous user of the TAP left");
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "reopen");
    got = vh_probe(nd, peer);
    CHECK(!strcmp(got, "mobc"), "got %s", got);
    ioctl(nd->q[0].fd, TUNSETPERSIST, 0);
    netdev_close(nd);

    evl_destroy(&loop);
    close(peer);
    free(nd);
}

int main(int argc, char **argv)
{
    char why[256];
    bool netns;

    T_MAIN_BEGIN();
    alarm(HANG_GUARD_SEC);
    if (getenv("NETDEV_TEST_VERBOSE"))
        vmm_log_level = 3;

    /* 先于任何线程（evl_start 会建 I/O 线程） */
    netns = enter_netns(why, sizeof(why));

    case_parse();
    case_link();
    case_user();
    case_pcap_errors();
    if (netns) {
        case_tap();
        case_tap_mq();
        case_tap_vhost();
    }
    else
        printf("  SKIP TAP cases: %s\n", why);
    return T_SUMMARY();
}
