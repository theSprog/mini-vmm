/* tests/unit/netdev_af_xdp_test.c — --netdev af-xdp 在真的内核和一对 veth 上收发（src/net/af_xdp.c、
 * src/net/xdp_prog.c）
 *
 * 判据来源：linux Documentation/networking/af_xdp.rst 和 net/xdp/xsk.c，include/net/netdev.h 的约定。
 * 网线另一头是 packet socket，帧的内容由它直接读写。
 *
 * 装载 XDP 程序要初始 user namespace 里的 CAP_BPF 和 CAP_NET_ADMIN，所以先装好再进自己的 namespace。
 * 没有权限时，如果 tools/setup_privileges.sh 装过 minivmm-xdp-load，就经它重新执行自己；也没有它
 * 时，只剩下打不开的用例。
 */
#define _GNU_SOURCE
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <sys/syscall.h>

#include "net/xdp_prog.h"
#include "net/xsk.h"
#include "netdev_socket_harness.h"

#define LOADER "/usr/local/libexec/minivmm-xdp-load"
#define ARG    "af-xdp,id=n0,ifname=vx0,fds="

static int g_prog = -1, g_map = -1, g_link = -1, g_peer = -1;
static char g_arg[128];
static unsigned g_refuse;               /* 接下来几次叫内核发送没有任何进展 */

ssize_t sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *sa,
               socklen_t salen)
{
    if (__atomic_load_n(&g_refuse, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&g_refuse, 1, __ATOMIC_SEQ_CST);
        errno = EAGAIN;
        return -1;
    }
    return syscall(SYS_sendto, fd, buf, len, flags, sa, salen);
}

static void sh(const char *cmd)
{
    if (system(cmd) != 0) {
        printf("failed: %s\n", cmd);
        exit(2);
    }
}

static unsigned g_busy;                 /* AF_XDP socket 接下来几次绑定时，队列还没有放开 */

int bind(int fd, const struct sockaddr *sa, socklen_t len)
{
    if (sa->sa_family == AF_XDP && g_busy) {
        g_busy--;
        errno = EBUSY;
        return -1;
    }
    return (int)syscall(SYS_bind, fd, sa, len);
}

/* 直接读写一个接口上的帧 */
static int tap_on(const char *ifname)
{
    struct sockaddr_ll sa = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL),
                              .sll_ifindex = (int)if_nametoindex(ifname) };
    int s = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    const int on = 1;

    /* 网线接通之后，内核过一会儿才换回真正的 qdisc，之前发的帧都被它悄悄丢掉。绕过它 */
    if (s < 0 || setsockopt(s, SOL_PACKET, PACKET_QDISC_BYPASS, &on, sizeof(on)) < 0 ||
        bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        printf("packet socket: %s\n", strerror(errno));
        exit(2);
    }
    return s;
}

/* 一对 veth：vx0 归 VMM，vx1 是网线另一头。关掉 IPv6，免得内核自己往上面发帧 */
static void make_wire(void)
{
    sh("ip link add vx0 type veth peer name vx1 && "
       "for i in vx0 vx1; do echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6; done && "
       "ip link set vx1 up && ip link set vx0 up");
    if (g_prog >= 0) {
        g_link = xdp_prog_attach(g_prog, if_nametoindex("vx0"));
        CHECK(g_link >= 0, "attach the program: %s", strerror(errno));
    }
    g_peer = tap_on("vx1");
}

static void cut_wire(void)
{
    close(g_peer);
    if (g_link >= 0)
        close(g_link);
    g_link = -1;
    if (if_nametoindex("vx0"))
        sh("ip link del vx0");
}

/* 每次打开都要一个新的 socket，绑过的不能再绑 */
static const char *arg(const char *more)
{
    const int s = socket(AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0);
    int map = g_map >= 0 ? fcntl(g_map, F_DUPFD_CLOEXEC, 0) : -1;

    CHECK(s >= 0, "socket(AF_XDP): %s", strerror(errno));
    if (map < 0)
        map = open("/dev/null", O_RDONLY | O_CLOEXEC);
    snprintf(g_arg, sizeof(g_arg), ARG "%d:%d%s", s, map, more);
    return g_arg;
}

/* ---- 网线另一头 ---- */

/* harness 的帧内容全由编号决定，正好也占着地址的位置。veth 不看目的地址，EtherType 也只有协议栈
 * 看，而 vx1 上没有地址 */
static void peer_send(size_t len, uint32_t tag)
{
    static uint8_t f[FRAME_MAX];

    fill_frame(f, len, tag);
    CHECK(send(g_peer, f, len, 0) == (ssize_t)len, "peer sends %zu bytes: %s", len, strerror(errno));
}

static void expect_on(int s, size_t len, uint32_t tag)
{
    static uint8_t f[FRAME_MAX];
    struct sockaddr_ll from;
    socklen_t sl;
    ssize_t n;

    do {
        CHECK(ready(s, POLLIN), "frame %u did not arrive", tag);
        sl = sizeof(from);
        n = recvfrom(s, f, sizeof(f), 0, (struct sockaddr *)&from, &sl);
    } while (n >= 0 && from.sll_pkttype == PACKET_OUTGOING);
    CHECK(n == (ssize_t)len && frame_ok(f, len, tag), "frame %u: %zd bytes, expected %zu", tag, n,
          len);
}

static void peer_expect(size_t len, uint32_t tag)
{
    expect_on(g_peer, len, tag);
}

/* 到过 vx1 的帧数 */
static unsigned long long peer_count(void)
{
    unsigned long long bytes, packets = 0;
    FILE *f = fopen("/proc/net/dev", "r");
    char line[512];

    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, " vx1: %llu %llu", &bytes, &packets) == 2)
            break;
    if (f)
        fclose(f);
    return packets;
}

static void peer_wait_count(unsigned long long want, const char *what)
{
    int i;

    /* 计数变了没有事件，只能隔一会儿再看，5 秒兜底 */
    for (i = 0; i < 5000 && peer_count() < want; i++)
        usleep(1000);
    CHECK_U64(peer_count(), want, "%s", what);
}

static bool peer_silent(void)
{
    uint8_t f[64];

    return recv(g_peer, f, sizeof(f), 0) < 0 && errno == EAGAIN;
}

/* ------------------------------------------------------------------ */

static const size_t g_sizes[] = { 60, 61, 1000, 1513, 1514 };

static void send_sizes(uint32_t tag)
{
    unsigned i;

    for (i = 0; i < 5; i++)
        CHECK_U64(nic_send(g_sizes[i], tag + i), VMM_OK, "send %zu bytes", g_sizes[i]);
    netdev_send_end(g_nic.nd, 0);
    for (i = 0; i < 5; i++)
        peer_expect(g_sizes[i], tag + i);
}

static void case_send(void)
{
    unsigned long long before;
    unsigned i;

    T_CASE("sending: a batch goes out at its end, frames are intact");
    make_wire();
    CHECK(nic_start(arg(""), true), "open: %s", g_log);
    CHECK(log_has("copy mode") && log_has("queue 0 of vx0"), "announced: %s", g_log);
    CHECK_U64(nic_send(100, 0), VMM_OK, "send");
    CHECK(peer_silent(), "a frame leaves before the end of the batch");
    netdev_send_end(g_nic.nd, 0);
    peer_expect(100, 0);
    send_sizes(1);
    CHECK_U64(nic_send(1800, 0), (uint64_t)VMM_ERR_SYS, "a frame longer than a chunk");
    CHECK(log_has("Message too long"), "why: %s", g_log);

    /* 比块多得多的帧，中间不说一批结束：用完时后端自己让内核去发，一帧也不丢 */
    before = peer_count();
    for (i = 0; i < 3 * XSK_RING; i++)
        CHECK_U64(nic_send(60 + i % 100, i), VMM_OK, "frame %u", i);
    netdev_send_end(g_nic.nd, 0);
    nic_check_idle();
    CHECK_U64(peer_count() - before, 3 * XSK_RING, "frames that reached the other end");

    /* 内核一时发不出去：剩下的等 socket 可写时再发，不用前端再来 */
    before = peer_count();
    for (i = 0; i < 500; i++)
        CHECK_U64(nic_send(100, i), VMM_OK, "frame %u", i);
    __atomic_store_n(&g_refuse, 1, __ATOMIC_SEQ_CST);
    netdev_send_end(g_nic.nd, 0);
    peer_wait_count(before + 500, "frames sent after the kernel was busy");
    nic_check_idle();
    nic_stop();
    cut_wire();

    T_CASE("sending without virtio net headers");
    make_wire();
    CHECK(nic_start(arg(""), false), "open: %s", g_log);
    send_sizes(20);
    nic_stop();
    cut_wire();
}

static void receive_sizes(void)
{
    unsigned i;

    for (i = 0; i < 5; i++)
        peer_send(g_sizes[i], 40 + i);
    for (i = 0; i < 5; i++)
        nic_expect(i, g_sizes[i], 40 + i);
}

static void receive_more(unsigned from)
{
    unsigned i;

    for (i = 0; i < 100; i++)
        peer_send(200, i);
    for (i = 0; i < 100; i++)
        nic_expect(from + i, 200, i);
}

static void case_receive(void)
{
    const unsigned extra = 300;
    unsigned i;
    int host;

    T_CASE("receiving: frames are intact and in order, with and without virtio net headers");
    make_wire();
    CHECK(nic_start(arg(""), false), "open: %s", g_log);
    receive_sizes();
    nic_stop();
    /* 上一个 socket 关掉之后，内核过一会儿才放开队列。它有时放得很快，所以前几次由这里拒绝 */
    g_busy = 3;
    CHECK(nic_start(arg(""), true) && !g_busy, "open again at once: %s", g_log);
    receive_sizes();

    T_CASE("receiving: while the guest has no buffers, frames wait in the UMEM, then the kernel "
           "drops and counts");
    nic_set_full(true);
    for (i = 0; i < XSK_RING + extra; i++)
        peer_send(60 + i % 1000, 1000 + i);
    nic_wait_refused();
    nic_check_idle();
    CHECK_U64(nic_received(), 5, "frames received so far");
    nic_set_full(false);
    for (i = 0; i < XSK_RING; i++)
        nic_expect(5 + i, 60 + i % 1000, 1000 + i);
    nic_barrier();
    CHECK_U64(nic_received(), 5 + XSK_RING, "frames that had a place to wait");
    receive_more(5 + XSK_RING);
    log_clear();
    nic_stop();
    CHECK(log_has("dropped 300 received frames"), "counted: %s", g_log);

    T_CASE("a queue nobody uses is left to the host");
    host = tap_on("vx0");
    peer_send(100, 9);
    expect_on(host, 100, 9);
    close(host);
    cut_wire();
}

static void case_interface(void)
{
    T_CASE("the interface goes down, comes back, disappears: frames are dropped, nobody waits");
    make_wire();
    CHECK(nic_start(arg(""), true), "open: %s", g_log);
    sh("ip link set vx0 down");
    wait_log("vx0 is down");
    CHECK_U64(nic_send(100, 1), (uint64_t)VMM_ERR_SYS, "send while down");
    netdev_send_end(g_nic.nd, 0);
    sem_wait_for(&g_nic.tx_ready, "the call to send again");
    sh("ip link set vx0 up");
    wait_log("vx0 is up");
    send_sizes(2);
    peer_send(500, 77);
    nic_expect(0, 500, 77);
    sh("ip link del vx0");
    wait_log("vx0 is gone");
    CHECK_U64(nic_send(100, 1), (uint64_t)VMM_ERR_SYS, "send without an interface");
    netdev_send_end(g_nic.nd, 0);
    nic_check_idle();
    nic_stop();
    cut_wire();

    T_CASE("an interface that is down at the start works once it is up");
    make_wire();
    sh("ip link set vx0 down");
    CHECK(nic_start(arg(""), true), "open: %s", g_log);
    CHECK(log_has("vx0 is down"), "warned: %s", g_log);
    sh("ip link set vx0 up");
    wait_log("vx0 is up");
    send_sizes(2);
    nic_stop();
    cut_wire();
}

static void refused(const char *a, const char *why)
{
    CHECK(!nic_start(a, true), "%s: opened", a);
    CHECK(log_has(why), "%s: no '%s' in: %s", a, why, g_log);
}

static void parse_fails(const char *a, const char *why)
{
    struct netdev *nd = NULL;

    log_clear();
    CHECK(netdev_parse(a, &nd) != VMM_OK, "%s: accepted", a);
    CHECK(log_has(why), "%s: no '%s' in: %s", a, why, g_log);
}

/* 队列已经有人用 */
static void refuse_busy(void)
{
    struct xsk other;
    const int s = socket(AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0);

    CHECK(xsk_open(&other, "other", s, if_nametoindex("vx0"), 0, 2048) == VMM_OK, "%s", g_log);
    refused(arg(""), "another AF_XDP socket uses this queue");
    xsk_close(&other);
}

static void case_refusals(void)
{
    char a[128];
    int s;

    T_CASE("what cannot work is refused with the reason");
    parse_fails("af-xdp,id=n0,fds=3:4", "ifname");
    parse_fails("af-xdp,id=n0,ifname=vx0", "fds");
    parse_fails("af-xdp,id=n0,ifname=vx0,fds=3", "SOCKET:MAP");
    parse_fails("af-xdp,id=n0,ifname=vx0,fds=3:4x", "SOCKET:MAP");
    parse_fails("af-xdp,id=n0,ifname=vx0,fds=3:4,ifqueue=256", "ifqueue");
    parse_fails("af-xdp,id=n0,ifname=vx0,fds=3:4,loss=1", "af-xdp");
    make_wire();
    s = open("/dev/null", O_RDONLY | O_CLOEXEC);
    snprintf(a, sizeof(a), ARG "%d:%d", s, fcntl(s, F_DUPFD_CLOEXEC, 0));
    refused(a, "non-socket");
    refused(arg(",ifqueue=7"), "does the interface have this queue");
    refuse_busy();
    cut_wire();
    refused(arg(""), "interface vx0");
    sh("ip link add vx0 mtu 9000 type veth peer name vx1");
    refused(arg(""), "MTU of 9000");
    sh("ip link del vx0");
}

int main(int argc, char **argv)
{
    const char *fds = getenv("XDP_FDS");

    T_MAIN_BEGIN();
    if (fds) {
        if (sscanf(fds, "%d:%d", &g_prog, &g_map) != 2)
            return 2;
    } else if (xdp_prog_load(&g_prog, &g_map) != VMM_OK) {
        if (access(LOADER, X_OK) == 0)
            execl(LOADER, LOADER, "prog", argv[0], (char *)NULL);
        printf("  SKIP the traffic: loading the program needs CAP_BPF and CAP_NET_ADMIN, see "
               "tools/setup_privileges.sh\n");
    }
    T_HANG_GUARD(100);
    if (!enter_netns()) {
        printf("  SKIP everything: no network namespace: %s\n", strerror(errno));
        return t_finish();
    }
    case_refusals();
    if (g_prog >= 0) {
        case_send();
        case_receive();
        case_interface();
    }
    return t_finish();
}
