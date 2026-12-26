/* tests/unit/netdev_dgram_test.c — --netdev dgram：一个数据报一帧，对方可以不在（src/net/dgram.c）
 *
 * 判据来源：QEMU qapi/net.json 的 NetdevDgramOptions 和 net/dgram.c（数据报就是帧，不带长度和网络
 * 头），include/net/netdev.h 的约定。对面的进程由测试扮演。
 */
#define _GNU_SOURCE
#include "netdev_socket_harness.h"

static char g_dir[] = "/tmp/netdev_dgram_test.XXXXXX";
static char g_here[64], g_there[64], g_unix[256];

static int peer_bind(const void *a, socklen_t len, int family)
{
    int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    if (fd < 0 || bind(fd, a, len) < 0) {
        printf("cannot bind: %s\n", strerror(errno));
        exit(2);
    }
    return fd;
}

static int peer_unix(void)
{
    struct sockaddr_un a = unix_addr(g_there);

    unlink(g_there);
    return peer_bind(&a, sizeof(a), AF_UNIX);
}

static ssize_t send_to(int fd, const void *a, socklen_t alen, size_t len, uint32_t tag)
{
    static uint8_t frame[FRAME_MAX + 100];

    fill_frame(frame, len, tag);
    return sendto(fd, frame, len, 0, a, alen);
}

static ssize_t send_unix(int fd, size_t len, uint32_t tag)
{
    struct sockaddr_un a = unix_addr(g_here);

    return send_to(fd, &a, sizeof(a), len, tag);
}

static void peer_expect(int fd, size_t len, uint32_t tag)
{
    static uint8_t frame[FRAME_MAX + 1];
    ssize_t n = ready(fd, POLLIN) ? recv(fd, frame, sizeof(frame), 0) : -1;

    CHECK(n == (ssize_t)len, "frame %u: a datagram of %zd bytes, expected %zu", tag, n, len);
    if (n == (ssize_t)len)
        CHECK(frame_ok(frame, len, tag), "frame %u is damaged", tag);
}

static void expect_bad(const char *props, const char *why)
{
    struct netdev *nd = NULL;
    char arg[256];

    log_clear();
    snprintf(arg, sizeof(arg), "dgram,id=n0%s", props);
    CHECK(netdev_parse(arg, &nd) != VMM_OK && log_has(why), "'%s': expected '%s', got: %s", arg,
          why, g_log);
}

static void case_parse(void)
{
    T_CASE("parse: both ends are needed and of the same kind");
    expect_bad(",local.type=unix,local.path=/a", "remote.type= must be unix or inet");
    expect_bad(",remote.type=unix,remote.path=/a", "local.type= must be unix or inet");
    expect_bad(",local.type=unix,local.path=/a,remote.type=inet,remote.host=127.0.0.1,"
               "remote.port=1", "same kind");
    expect_bad(",local.type=inet,local.host=127.0.0.1,local.port=1,remote.type=inet,"
               "remote.host=::1,remote.port=1", "same kind");
}

static void case_frames(bool vnet_hdr)
{
    static const size_t len[] = { FRAME_MIN, 60, 1514, FRAME_MAX };
    struct stat st = { 0 };
    int fd = peer_unix();
    unsigned i;

    CHECK(nic_start(g_unix, vnet_hdr), "netdev_open: %s", g_log);
    CHECK(stat(g_here, &st) == 0 && (st.st_mode & 0777) == 0600, "mode %o", st.st_mode & 0777);
    for (i = 0; i < sizeof(len) / sizeof(len[0]); i++) {
        CHECK_U64(nic_send(len[i], 100 + i), VMM_OK, "send %zu bytes", len[i]);
        peer_expect(fd, len[i], 100 + i);
        CHECK(send_unix(fd, len[i], 200 + i) > 0, "sendto: %s", strerror(errno));
        nic_expect(i, len[i], 200 + i);
    }
    CHECK(send_unix(fd, 0, 0) == 0 && send_unix(fd, FRAME_MIN - 1, 1) > 0 &&
          send_unix(fd, FRAME_MAX + 1, 2) > 0 && send_unix(fd, 60, 3) > 0, "sendto");
    nic_expect(i, 60, 3);               /* 前三个不是帧 */
    nic_stop();
    CHECK(access(g_here, F_OK) != 0, "the socket was left behind");
    close(fd);
}

static void case_absent(void)
{
    int fd;

    T_CASE("transmit: without a peer frames are lost, with one they arrive");
    unlink(g_there);
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    CHECK_U64(nic_send(60, 1), VMM_OK, "send");
    CHECK_U64(nic_send(60, 2), VMM_OK, "send");
    nic_barrier();
    CHECK(log_has("a frame of 60 bytes to"), "log: %s", g_log);
    fd = peer_unix();
    CHECK_U64(nic_send(60, 3), VMM_OK, "send");
    peer_expect(fd, 60, 3);
    close(fd);
    fd = peer_unix();
    CHECK_U64(nic_send(60, 4), VMM_OK, "send");
    peer_expect(fd, 60, 4);
    log_clear();
    nic_stop();
    CHECK(log_has("2 frames to"), "log: %s", g_log);
    close(fd);
}

/* 对方不读，网卡照样能发：多出来的丢掉，不会停在那里 */
static void case_slow_peer(void)
{
    int fd = peer_unix(), i;

    T_CASE("transmit: a peer that does not read never stops the NIC");
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    for (i = 0; i < 200; i++) {
        while (nic_send(30000, (uint32_t)i) != VMM_OK)
            nic_barrier();
    }
    nic_barrier();
    CHECK(log_has("was lost"), "log: %s", g_log);
    peer_expect(fd, 30000, 0);
    nic_stop();
    close(fd);
}

static void case_rx_full(void)
{
    int fd = peer_unix(), sent = 0, i;

    T_CASE("receive: a NIC without buffers makes the peer wait, frames stay in order");
    CHECK(nic_start(g_unix, true), "netdev_open: %s", g_log);
    nic_set_full(true);
    while (sent < MAX_FRAMES) {
        if (send_unix(fd, 30000, (uint32_t)sent) > 0) {
            sent++;
            continue;
        }
        nic_barrier();
        nic_barrier();
        if (send_unix(fd, 30000, (uint32_t)sent) < 0)
            break;
        sent++;
    }
    CHECK(sent > 2 && sent < MAX_FRAMES, "%d frames were taken", sent);
    CHECK_U64(nic_received(), 0, "frames given to a NIC without buffers");
    nic_set_full(false);
    for (i = 0; i < sent && !t_case_fails; i++)
        nic_expect((unsigned)i, 30000, (uint32_t)i);
    nic_stop();
    close(fd);
}

static struct sockaddr_in at(uint16_t port)
{
    return (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port),
                                 .sin_addr = { htonl(INADDR_LOOPBACK) } };
}

static void case_udp(void)
{
    struct sockaddr_in here = at(40000), there = at(40001), other = at(40002);
    int fd, stranger;

    T_CASE("udp: a peer that starts later is found, others cannot put frames into the guest");
    CHECK(nic_start("dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port=40000,"
                    "remote.type=inet,remote.host=127.0.0.1,remote.port=40001", true),
          "netdev_open: %s", g_log);
    CHECK_U64(nic_send(60, 1), VMM_OK, "send");     /* 对方的端口还没有打开，得到 ICMP 差错 */
    nic_barrier();
    nic_barrier();
    stranger = peer_bind(&other, sizeof(other), AF_INET);
    fd = peer_bind(&there, sizeof(there), AF_INET);
    send_to(stranger, &here, sizeof(here), 60, 9);
    CHECK(send_to(fd, &here, sizeof(here), 1514, 2) > 0, "sendto: %s", strerror(errno));
    nic_expect(0, 1514, 2);
    CHECK_U64(nic_send(1514, 3), VMM_OK, "send");
    peer_expect(fd, 1514, 3);
    nic_stop();
    close(fd);
    close(stranger);
}

int main(int argc, char **argv)
{
    bool netns;

    T_MAIN_BEGIN();
    /* 只兜挂死，正常一秒以内 */
    T_HANG_GUARD(60);
    netns = enter_netns();
    if (!mkdtemp(g_dir))
        exit(2);
    snprintf(g_here, sizeof(g_here), "%s/here", g_dir);
    snprintf(g_there, sizeof(g_there), "%s/there", g_dir);
    snprintf(g_unix, sizeof(g_unix), "dgram,id=n0,local.type=unix,local.path=%s,remote.type=unix,"
             "remote.path=%s", g_here, g_there);
    case_parse();
    T_CASE("frames: a datagram is a frame, both directions");
    case_frames(false);
    T_CASE("frames: the same for a NIC with virtio net headers, which stay on this side");
    case_frames(true);
    case_absent();
    case_slow_peer();
    case_rx_full();
    if (netns)
        case_udp();
    else
        printf("  SKIP UDP: no unprivileged user namespaces\n");
    unlink(g_there);
    rmdir(g_dir);
    return T_SUMMARY();
}
