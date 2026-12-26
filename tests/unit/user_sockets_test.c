/* tests/unit/user_sockets_test.c — 用户态协议栈在 host 上的 socket（src/net/user_sockets.c）和
 * host 的 DNS 服务器（src/net/resolver.c）
 *
 * socket 的用例对 IPv4 和 IPv6 各跑一遍，两者的差别都在 struct family 里。
 *
 * 另一端是测试自己的 socket，内核在中间，所以查的是内核真正收到的：TTL、有没有分片、差错消息的
 * 来源。协议栈是替身，只记下交给它的东西；测试定义的 usernet_* 代替库里的。
 *
 * 判据来源：ip(7) 的 IP_TTL、IP_MTU_DISCOVER、IP_RECVERR，ipv6(7) 里和它们对应的选项，icmp(7) 的 ping_group_range，
 * resolv.conf(5)。
 *
 * 需要改 lo 的 MTU，所以整个测试在自己的 user + net namespace 里运行，不允许建的话 SKIP。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
#include <netinet/icmp6.h>
#include <linux/icmp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/resolver.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"
#include "harness.h"

#define LO_MTU  1300

static unsigned g_warnings;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)file; (void)line; (void)fmt;
    if (level <= 1)
        g_warnings++;
}

int vmm_log_level = 3;

/* ------------------------------------------------------------------ */
/* 替身：协议栈                                                        */
/* ------------------------------------------------------------------ */

#define MAX_EVENTS  8

struct event {
    bool                 is_error;
    struct usernet_flow *flow;
    struct usernet_error e;         /* 不是差错时只用 about */
    uint8_t              data[2048];
};

static struct event g_events[MAX_EVENTS];
static unsigned g_nr_events;
static sem_t g_event;

static void record(struct usernet_flow *flow, const struct usernet_error *e, bool is_error)
{
    struct event *ev = &g_events[g_nr_events];

    if (g_nr_events < MAX_EVENTS && e->about.len <= sizeof(ev->data)) {
        *ev = (struct event){ .is_error = is_error, .flow = flow, .e = *e };
        memcpy(ev->data, e->about.data, e->about.len);
        g_nr_events++;
    }
    sem_post(&g_event);
}

void usernet_set_time(struct usernet *un, uint64_t now_ms)
{
    (void)un; (void)now_ms;
}

void usernet_flow_input(struct usernet *un, struct usernet_flow *flow,
                        const struct usernet_dgram *d)
{
    (void)un;
    record(flow, &(struct usernet_error){ .about = *d }, false);
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *flow,
                        const struct usernet_error *e)
{
    (void)un;
    record(flow, e, true);
}

/* 转发和 TCP 用不到，但是和要测的代码在一起 */
bool usernet_is_guest(struct in6_addr addr)
{
    (void)addr;
    return true;
}

struct usernet_conn *usernet_conn_accept(struct usernet *un, struct usernet_stream *s,
                                         struct in6_addr from, uint16_t from_port,
                                         struct in6_addr guest, uint16_t port)
{
    (void)un; (void)s; (void)from; (void)from_port; (void)guest; (void)port;
    return NULL;
}

void usernet_forward_input(struct usernet *un, struct usernet_socket *s, struct in6_addr guest,
                           uint16_t port, const struct usernet_dgram *d)
{
    (void)un; (void)s; (void)guest; (void)port; (void)d;
}

void usernet_forward_error(struct usernet *un, struct usernet_socket *s,
                           const struct usernet_error *e)
{
    (void)un; (void)s; (void)e;
}

void usernet_forward_closed(struct usernet *un, struct usernet_socket *s)
{
    (void)un; (void)s;
}

void usernet_conn_connected(struct usernet *un, struct usernet_conn *c, int err)
{
    (void)un; (void)c; (void)err;
}

void usernet_conn_ready(struct usernet *un, struct usernet_conn *c)
{
    (void)un; (void)c;
}

/* 上限只兜事件永远不来的情况 */
static void wait_events(unsigned n)
{
    struct timespec t;
    unsigned i;

    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 10;
    for (i = 0; i < n; i++)
        if (sem_timedwait(&g_event, &t) < 0) {
            CHECK(false, "event %u of %u did not come", i + 1, n);
            return;
        }
}

/* ------------------------------------------------------------------ */
/* 环境                                                                */
/* ------------------------------------------------------------------ */

static bool write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);

    if (fd >= 0)
        close(fd);
    return ok;
}

static bool enter_namespace(void)
{
    struct ifreq ifr = { .ifr_name = "lo" };
    char uid[32], gid[32];
    int s;

    snprintf(uid, sizeof(uid), "0 %u 1", geteuid());
    snprintf(gid, sizeof(gid), "0 %u 1", getegid());
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0 || !write_file("/proc/self/setgroups", "deny") ||
        !write_file("/proc/self/uid_map", uid) || !write_file("/proc/self/gid_map", gid))
        return false;
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ifr.ifr_flags = IFF_UP;
    if (s < 0 || ioctl(s, SIOCSIFFLAGS, &ifr) < 0)
        return false;
    ifr.ifr_mtu = LO_MTU;
    if (ioctl(s, SIOCSIFMTU, &ifr) < 0)
        return false;
    close(s);
    return true;
}

/* 两种 IP 不一样的地方 */
struct family {
    const char     *name;
    int             af, level;
    struct in6_addr loopback;
    int             recv_ttl, ttl, recv_fragsize, fragsize;     /* 选项，和它们带来的控制消息 */
    int             ping, headers;                              /* IP 首部加 UDP 首部的长度 */
    uint8_t         unreachable, no_port, echo, reply;          /* ICMP 的类型和代码 */
};

static const struct family families[] = {
    { "IPv4", AF_INET, IPPROTO_IP,
      { .s6_addr = { [10] = 0xff, [11] = 0xff, [12] = 127, [15] = 1 } },
      IP_RECVTTL, IP_TTL, IP_RECVFRAGSIZE, IP_RECVFRAGSIZE, IPPROTO_ICMP, 28,
      ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, ICMP_ECHO, ICMP_ECHOREPLY },
    { "IPv6", AF_INET6, IPPROTO_IPV6, IN6ADDR_LOOPBACK_INIT,
      IPV6_RECVHOPLIMIT, IPV6_HOPLIMIT, IPV6_RECVFRAGSIZE, IPV6_RECVFRAGSIZE, IPPROTO_ICMPV6, 48,
      ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_NOPORT, ICMP6_ECHO_REQUEST, ICMP6_ECHO_REPLY },
};

static const struct family *g_fam;

/* 环回地址上的一个 UDP 端口。关掉它之后，那里就没有人了 */
static int make_peer(uint16_t *port)
{
    struct sockaddr_storage a;
    struct timeval limit = { .tv_sec = 10 };
    socklen_t len = user_sockaddr(&a, g_fam->loopback, 0);
    int fd = socket(g_fam->af, SOCK_DGRAM | SOCK_CLOEXEC, 0), on = 1;

    if (fd < 0 || bind(fd, (struct sockaddr *)&a, len) < 0 ||
        getsockname(fd, (struct sockaddr *)&a, &len) < 0 ||
        setsockopt(fd, g_fam->level, g_fam->recv_ttl, &on, sizeof(on)) < 0 ||
        setsockopt(fd, g_fam->level, g_fam->recv_fragsize, &on, sizeof(on)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) < 0) {
        perror("peer socket");
        exit(2);
    }
    /* 端口在两种 sockaddr 里的位置相同 */
    *port = ntohs(((struct sockaddr_in *)&a)->sin_port);
    return fd;
}

struct got {
    ssize_t                 len;
    int                     ttl, fragsize;  /* fragsize 是 0 表示没有分片 */
    struct sockaddr_storage from;
    socklen_t               from_len;
    uint8_t                 data[2048];
};

static void peer_receive(int fd, struct got *g)
{
    _Alignas(struct cmsghdr) char control[256];
    struct iovec iov = { g->data, sizeof(g->data) };
    struct msghdr msg = {
        .msg_name = &g->from, .msg_namelen = sizeof(g->from), .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control),
    };
    struct cmsghdr *c;

    g->ttl = g->fragsize = 0;
    g->len = recvmsg(fd, &msg, 0);
    g->from_len = msg.msg_namelen;
    if (g->len < 0)
        return;
    for (c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == g_fam->level && c->cmsg_type == g_fam->ttl)
            memcpy(&g->ttl, CMSG_DATA(c), sizeof(int));
        if (c->cmsg_level == g_fam->level && c->cmsg_type == g_fam->fragsize)
            memcpy(&g->fragsize, CMSG_DATA(c), sizeof(int));
    }
}

/* ------------------------------------------------------------------ */

static struct event_loop g_loop;
static struct user_sockets g_us = { .id = "n0", .loop = &g_loop };
static uint8_t g_data[2000];

static int send_to(struct usernet_socket *s, uint16_t port, size_t len, bool df, uint32_t *mtu)
{
    struct usernet_dgram d = {
        .addr = g_fam->loopback, .port = port, .ttl = 7, .dont_fragment = df,
        .data = g_data, .len = len,
    };

    *mtu = 0;
    return user_socket_send(s, &d, mtu);
}

/* 事件循环还没有运行，所以差错留在 socket 上，等着绊倒后面的发送 */
static void case_send(struct usernet_socket *s, int peer, uint16_t port, uint16_t closed)
{
    static struct got g;
    uint32_t mtu;

    T_CASE("send: the content, the TTL and the freedom to fragment arrive");
    CHECK_U64(send_to(s, port, 100, true, &mtu), 0, "100 bytes");
    peer_receive(peer, &g);
    CHECK(g.len == 100 && !memcmp(g.data, g_data, 100), "%zd bytes", g.len);
    CHECK_U64(g.ttl, 7, "TTL");
    CHECK_U64(send_to(s, port, 1500, false, &mtu), 0, "1500 bytes in fragments");
    peer_receive(peer, &g);
    CHECK(g.len == 1500 && !memcmp(g.data, g_data, 1500), "%zd bytes", g.len);
    CHECK(g.fragsize > 0 && g.fragsize <= LO_MTU, "largest fragment %d", g.fragsize);

    T_CASE("send: too big and not to be fragmented is refused with the MTU");
    CHECK_U64(send_to(s, port, 1500, true, &mtu), (uint64_t)-EMSGSIZE, "1500 bytes, DF");
    CHECK_U64(mtu, LO_MTU, "MTU");
    CHECK_U64(send_to(s, port, LO_MTU - (size_t)g_fam->headers, true, &mtu), 0, "the largest that fits");
    peer_receive(peer, &g);
    CHECK_U64(g.fragsize, 0, "not fragmented");

    T_CASE("send: an error caused by an earlier datagram does not cost the next one");
    CHECK_U64(send_to(s, closed, 50, true, &mtu), 0, "to a closed port");
    CHECK_U64(send_to(s, port, 60, true, &mtu), 0, "to an open one");
    peer_receive(peer, &g);
    CHECK_U64(g.len, 60, "arrived");
    CHECK(sendto(peer, "answer", 6, 0, (struct sockaddr *)&g.from, g.from_len) == 6, "answer");
}

static void case_receive(struct usernet_flow *flow, uint16_t port, uint16_t closed)
{
    T_CASE("receive: the error with its origin, then the datagram behind it");
    CHECK_U64(evl_start(&g_loop, "io"), VMM_OK, "evl_start");
    wait_events(2);
    CHECK_U64(g_nr_events, 2, "events");
    CHECK(g_events[0].is_error && g_events[0].flow == flow, "error first");
    CHECK_U64(g_events[0].e.type, g_fam->unreachable, "type");
    CHECK_U64(g_events[0].e.code, g_fam->no_port, "code");
    CHECK(addr_equal(g_events[0].e.reporter, g_fam->loopback), "reported by %s",
          ADDR_TEXT(g_events[0].e.reporter));
    CHECK(addr_equal(g_events[0].e.about.addr, g_fam->loopback), "sent to %s",
          ADDR_TEXT(g_events[0].e.about.addr));
    CHECK_U64(g_events[0].e.about.port, closed, "port");
    CHECK_U64(g_events[0].e.about.len, 50, "length quoted");
    CHECK(!memcmp(g_events[0].data, g_data, 50), "content quoted");
    CHECK(!g_events[1].is_error && g_events[1].flow == flow, "then the datagram");
    CHECK_U64(g_events[1].e.about.port, port, "sender");
    CHECK(g_events[1].e.about.len == 6 && !memcmp(g_events[1].data, "answer", 6), "content");
}

static void case_ping_refused(void)
{
    T_CASE("ping: not allowed for this user, one warning says why");
    g_warnings = 0;
    g_us.ping_warned = false;
    CHECK(!user_socket_open(&g_us, g_fam->loopback, g_fam->ping, NULL), "opened");
    CHECK(!user_socket_open(&g_us, g_fam->loopback, g_fam->ping, NULL), "opened");
    CHECK_U64(g_warnings, 1, "warnings");
}

/* 自己给自己发，回答在事件循环运行之后和别的一起到，所以这里只发 */
static struct usernet_socket *ping_send(struct usernet_flow *flow)
{
    const uint8_t echo[12] = { g_fam->echo, 0, 0, 0, 0x12, 0x34, 0, 7, 'd', 'a', 't', 'a' };
    struct usernet_dgram d = { .addr = g_fam->loopback, .ttl = 7, .data = echo, .len = 12 };
    struct usernet_socket *s;
    uint32_t mtu;

    T_CASE("ping: goes out once the user is allowed to");
    s = user_socket_open(&g_us, g_fam->loopback, g_fam->ping, flow);
    CHECK(s, "open");
    if (s)
        CHECK_U64(user_socket_send(s, &d, &mtu), 0, "send");
    return s;
}

static void case_udp(void)
{
    /* 协议栈的类型在这里没有定义，只比较地址 */
    struct usernet_flow *udp_flow = (void *)&g_events[0];
    struct usernet_socket *udp;
    uint16_t port, closed;
    unsigned i;
    int peer;

    for (i = 0; i < sizeof(g_data); i++)
        g_data[i] = (uint8_t)(i * 7 + i / 256);
    close(make_peer(&closed));
    peer = make_peer(&port);
    g_nr_events = 0;
    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    udp = user_socket_open(&g_us, g_fam->loopback, IPPROTO_UDP, udp_flow);
    if (!udp) {
        T_CASE("open");
        CHECK(false, "no UDP socket");
        return;
    }
    case_send(udp, peer, port, closed);
    case_receive(udp_flow, port, closed);
    evl_stop(&g_loop);
    user_socket_close(udp);
    evl_destroy(&g_loop);
    close(peer);
}

static void case_ping(void)
{
    struct usernet_flow *ping_flow = (void *)&g_events[1];
    struct usernet_socket *ping;

    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    g_nr_events = 0;
    ping = ping_send(ping_flow);
    if (ping) {
        T_CASE("ping: the reply is handed over from its ICMP header on");
        CHECK_U64(evl_start(&g_loop, "io"), VMM_OK, "evl_start");
        wait_events(1);
        evl_stop(&g_loop);
        CHECK(!g_events[0].is_error && g_events[0].flow == ping_flow, "a reply");
        CHECK(addr_equal(g_events[0].e.about.addr, g_fam->loopback), "from %s",
              ADDR_TEXT(g_events[0].e.about.addr));
        CHECK_U64(g_events[0].e.about.len, 12, "length");
        CHECK(g_events[0].data[0] == g_fam->reply && !g_events[0].data[1] &&
              !memcmp(g_events[0].data + 6, "\0\7data", 6), "echo reply, sequence, data");
        user_socket_close(ping);
    }
    evl_destroy(&g_loop);
}

static void case_sockets(void)
{
    const struct family *end = families + sizeof(families) / sizeof(families[0]);

    /* 新的 net namespace 里谁都不允许 ping，见 icmp(7)；放开之后就收不回去了，所以先试不允许的 */
    for (g_fam = families; g_fam < end; g_fam++) {
        printf("  %s\n", g_fam->name);
        case_udp();
        case_ping_refused();
    }
    CHECK(write_file("/proc/sys/net/ipv4/ping_group_range", "0 0"), "ping_group_range");
    for (g_fam = families; g_fam < end; g_fam++) {
        printf("  %s\n", g_fam->name);
        case_ping();
    }
}

static void case_resolver(void)
{
    static const struct { const char *text, *want; } files[] = {
        { "nameserver 192.0.2.53\n", "192.0.2.53" },
        { "# nameserver 1.2.3.4\nsearch a b\nnameserver\t192.0.2.53 # x\nnameserver 1.1.1.1\n",
          "192.0.2.53" },
        { "nameserver fe80::1%eth0\nnameserver 192.0.2.53", "192.0.2.53" },
        { "nameserver 2001:db8::1\nnameserver 192.0.2.53", "2001:db8::1" },
        { "nameserver fe80::1%eth0\n", "::" },
        { "nameserver somewhere\n", "::" },
        { "nameservers 1.2.3.4\noptions nameserver\n", "127.0.0.1" },
        { "", "127.0.0.1" },
    };
    char path[] = "/tmp/user_sockets_test.XXXXXX";
    int fd = mkstemp(path);
    size_t i;

    T_CASE("resolver: the first usable name server of resolv.conf");
    if (fd < 0) {
        perror("mkstemp");
        exit(2);
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        CHECK(ftruncate(fd, 0) == 0 && write_file(path, files[i].text), "write");
        CHECK(!strcmp(ADDR_TEXT(resolver_address(path)), files[i].want), "file %zu: %s", i,
              ADDR_TEXT(resolver_address(path)));
    }
    close(fd);
    unlink(path);
    CHECK(!strcmp(ADDR_TEXT(resolver_address(path)), "127.0.0.1"), "no such file");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 只兜挂死，正常是毫秒级 */
    T_HANG_GUARD(60);
    sem_init(&g_event, 0, 0);
    case_resolver();
    if (enter_namespace())
        case_sockets();
    else
        printf("  SKIP sockets: no user and network namespace: %s\n", strerror(errno));
    return T_SUMMARY();
}
