/* tests/unit/user_forward_test.c — 用户态网络在 host 上开的端口（src/net/user_forward.c）
 *
 * 连进来的一端是测试自己的 socket，内核在中间。协议栈是替身，测试定义的 usernet_* 代替库里的，记下
 * 交给它的东西。
 *
 * 判据来源：include/net/user_forward.h 的规则写法；include/usernet/usernet.h 对 usernet_conn_accept、
 * usernet_forward_input 的约定；accept(2) 的错误；ip(7) 的 IP_PKTINFO。
 *
 * 在自己的 user + net namespace 里运行，不允许建的话 SKIP：那里没有别的程序占用端口。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <pthread.h>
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

#include "vmm.h"
#include "io/event_loop.h"
#include "net/user_forward.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"
#include "harness.h"

#define LOOPBACK        IPV4(127, 0, 0, 1)
#define ELSEWHERE       IPV4(127, 0, 0, 9)        /* 也是 lo 上的地址 */
#define GUEST           IPV4(10, 0, 2, 15)

int vmm_log_level = 3;
static char g_error[256];               /* 最近一条错误 */

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    if (level > 0)
        return;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof(g_error), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 替身：协议栈。通知在 I/O 线程上来                                   */
/* ------------------------------------------------------------------ */

#define MAX_CONNS  8

struct usernet_conn {
    struct usernet_stream *stream;
    uint32_t from, guest;
    uint16_t from_port, port;
};

static struct usernet_conn g_conns[MAX_CONNS];
static unsigned g_nr_conns;
static bool g_full;                     /* 协议栈的表满了 */
static struct {
    struct usernet_socket *sock;
    uint32_t guest;
    uint16_t port;
    struct usernet_dgram d;
    uint8_t data[64];
} g_dgram;
static unsigned g_nr_dgrams, g_nr_errors, g_nr_closed, g_nr_refused;
static struct usernet_error g_last_error;
static unsigned g_nr_ready, g_nr_flushes;
static int g_client;                    /* 另一端是 g_conns[0] */
static sem_t g_changed;                 /* 每次 flush 一下 */
/* 上面这些由 I/O 线程写、主线程读。sem 只说明又 flush 了一次，主线程可能在它之前就看到一半的
 * 结果，所以两边都持这把锁 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCKED(stmt)                                                            \
    do {                                                                        \
        pthread_mutex_lock(&g_lock);                                            \
        stmt;                                                                   \
        pthread_mutex_unlock(&g_lock);                                          \
    } while (0)
static struct event_loop g_loop;

struct usernet_conn *usernet_conn_accept(struct usernet *un, struct usernet_stream *s,
                                         struct in6_addr from, uint16_t from_port,
                                         struct in6_addr guest, uint16_t port)
{
    struct usernet_conn *c = NULL;

    (void)un;
    pthread_mutex_lock(&g_lock);
    if (g_full || g_nr_conns == MAX_CONNS) {
        g_nr_refused++;
    } else {
        c = &g_conns[g_nr_conns++];
        *c = (struct usernet_conn){ s, addr_to_v4(from), addr_to_v4(guest), from_port, port };
    }
    pthread_mutex_unlock(&g_lock);
    return c;
}

void usernet_forward_input(struct usernet *un, struct usernet_socket *s, struct in6_addr guest,
                           uint16_t port, const struct usernet_dgram *d)
{
    (void)un;
    pthread_mutex_lock(&g_lock);
    g_dgram.sock = s;
    g_dgram.guest = addr_to_v4(guest);
    g_dgram.port = port;
    g_dgram.d = *d;
    memcpy(g_dgram.data, d->data, d->len < sizeof(g_dgram.data) ? d->len : sizeof(g_dgram.data));
    g_nr_dgrams++;
    pthread_mutex_unlock(&g_lock);
}

void usernet_forward_error(struct usernet *un, struct usernet_socket *s,
                           const struct usernet_error *e)
{
    (void)un; (void)s;
    LOCKED(g_last_error = *e; g_nr_errors++);
}

void usernet_forward_closed(struct usernet *un, struct usernet_socket *s)
{
    (void)un; (void)s;
    LOCKED(g_nr_closed++);
}

bool usernet_is_guest(struct in6_addr addr)
{
    uint32_t ip = addr_to_v4(addr);

    return ip >> 8 == GUEST >> 8 && (ip & 255) >= 4 && (ip & 255) < 255;
}

void usernet_set_time(struct usernet *un, uint64_t now_ms)
{
    (void)un; (void)now_ms;
}

void usernet_flow_input(struct usernet *un, struct usernet_flow *f, const struct usernet_dgram *d)
{
    (void)un; (void)f; (void)d;
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *f, const struct usernet_error *e)
{
    (void)un; (void)f; (void)e;
}

void usernet_conn_connected(struct usernet *un, struct usernet_conn *c, int err)
{
    (void)un; (void)c; (void)err;
}

void usernet_conn_ready(struct usernet *un, struct usernet_conn *c)
{
    (void)un; (void)c;
    LOCKED(g_nr_ready++);
}

static void on_flush(void *opaque)
{
    (void)opaque;
    LOCKED(g_nr_flushes++);
    sem_post(&g_changed);
}

static struct user_sockets g_us = { .id = "n0", .loop = &g_loop, .flush = on_flush };

/* 等到 cond 成立，每次 flush 之后看一次。上限只兜它永远不来的情况 */
#define WAIT_UNTIL(cond)                                                        \
    do {                                                                        \
        struct timespec limit_;                                                 \
                                                                                \
        clock_gettime(CLOCK_REALTIME, &limit_);                                 \
        limit_.tv_sec += 10;                                                    \
        for (;;) {                                                              \
            bool met_;                                                          \
                                                                                \
            LOCKED(met_ = (cond));                                              \
            if (met_)                                                           \
                break;                                                          \
            if (sem_timedwait(&g_changed, &limit_) < 0) {                       \
                CHECK(false, "%s did not happen", #cond);                       \
                break;                                                          \
            }                                                                   \
        }                                                                       \
    } while (0)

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
    close(s);
    return true;
}

static struct sockaddr_in at(uint32_t addr, uint16_t port)
{
    return (struct sockaddr_in){
        .sin_family = AF_INET, .sin_addr.s_addr = htonl(addr), .sin_port = htons(port),
    };
}

/* 外面的一个程序，从 from:port 联系 to:to_port。返回 -errno 表示没有连上 */
static int client(int type, uint32_t from, uint16_t port, uint32_t to, uint16_t to_port)
{
    struct sockaddr_in a = at(from, port), b = at(to, to_port);
    struct timeval limit = { .tv_sec = 10 };
    int fd = socket(AF_INET, type | SOCK_CLOEXEC, 0), on = 1, err;

    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) < 0 ||
        bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        perror("client");
        exit(2);
    }
    if (connect(fd, (struct sockaddr *)&b, sizeof(b)) == 0)
        return fd;
    err = errno;
    close(fd);
    return -err;
}

static struct user_forward_rule rule(const char *s)
{
    struct user_forward_rule r;

    if (user_forward_parse("rule", s, &r) != VMM_OK)
        exit(2);
    return r;
}

static void add(const char *s)
{
    struct user_forward_rule r = rule(s);

    CHECK_U64(user_forward_open(&g_us, &r), VMM_OK, "%s", s);
}

static void run(void)
{
    CHECK_U64(evl_start(&g_loop, "io"), VMM_OK, "evl_start");
}

/* ------------------------------------------------------------------ */
/* 规则                                                                */
/* ------------------------------------------------------------------ */

static void case_rules(void)
{
    static const struct {
        const char *text;
        struct user_forward_rule want;
    } good[] = {
        { "tcp::2222-:22", { IPPROTO_TCP, LOOPBACK, 2222, GUEST, 22 } },
        { "udp:0.0.0.0:53-10.0.2.200:65535", { IPPROTO_UDP, 0, 53, IPV4(10, 0, 2, 200), 65535 } },
        { "tcp:192.0.2.1:1-:1", { IPPROTO_TCP, IPV4(192, 0, 2, 1), 1, GUEST, 1 } },
    };
    static const char *const bad[] = {
        "", "tcp", "sctp::1-:1", "TCP::1-:1", "tcp:2222-:22", "tcp::2222", "tcp::2222-22",
        "tcp::0-:22", "tcp::65536-:22", "tcp::1-:0", "tcp::1-:22x", "tcp::1x-:22", "tcp:: 1-:22",
        "tcp::+1-:22", "tcp:localhost:1-:22", "tcp:1.2.3:1-:22", "tcp:1111.2222.3333.4444:1-:22",
        "tcp::1-10.0.2.2:22", "tcp::1-192.168.1.1:22",
    };
    struct user_forward_rule r;
    size_t i;

    T_CASE("rule: addresses may be left out, the host side is loopback then");
    for (i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        const struct user_forward_rule *w = &good[i].want;

        CHECK_U64(user_forward_parse("rule", good[i].text, &r), VMM_OK, "%s", good[i].text);
        CHECK(r.protocol == w->protocol && r.addr == w->addr && r.port == w->port &&
              r.guest == w->guest && r.guest_port == w->guest_port, "%s: %d %x:%u %x:%u",
              good[i].text, r.protocol, r.addr, r.port, r.guest, r.guest_port);
    }
    CHECK_U64(user_forward_parse_host("rule", "udp:0.0.0.0:53", &r), VMM_OK, "host part");
    CHECK(r.protocol == IPPROTO_UDP && r.addr == 0 && r.port == 53, "host part");

    T_CASE("rule: anything else is refused with the reason");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_error[0] = '\0';
        CHECK_U64(user_forward_parse("rule", bad[i], &r), VMM_ERR_INVAL, "'%s'", bad[i]);
        CHECK(strstr(g_error, "rule: '") && strstr(g_error, bad[i]), "'%s': %s", bad[i], g_error);
    }
    CHECK(strstr(g_error, "outside of the user network"), "%s", g_error);
    CHECK_U64(user_forward_parse_host("rule", "tcp::2222-:22", &r), VMM_ERR_INVAL,
              "more than the host part");
}

/* ------------------------------------------------------------------ */
/* TCP                                                                 */
/* ------------------------------------------------------------------ */

static void case_accept(void)
{
    struct iovec iov;
    char buf[8];
    int c, refused;

    T_CASE("tcp: a connection to the port is handed over with both ends");
    add("tcp::2222-:22");
    run();
    c = client(SOCK_STREAM, ELSEWHERE, 40000, LOOPBACK, 2222);
    CHECK(c >= 0, "connect: errno %d", -c);
    WAIT_UNTIL(g_nr_conns == 1);
    CHECK(g_conns[0].from == ELSEWHERE && g_conns[0].from_port == 40000, "from %x:%u",
          g_conns[0].from, g_conns[0].from_port);
    CHECK(g_conns[0].guest == GUEST && g_conns[0].port == 22, "to %x:%u", g_conns[0].guest,
          g_conns[0].port);
    CHECK_U64(send(c, "abc", 3, 0), 3, "send");
    iov = (struct iovec){ buf, sizeof(buf) };
    WAIT_UNTIL(user_stream_read(g_conns[0].stream, &iov, 1) == 3);

    T_CASE("tcp: when the stack has no room the client is cut off");
    LOCKED(g_full = true);
    refused = client(SOCK_STREAM, LOOPBACK, 40001, LOOPBACK, 2222);
    if (refused >= 0) {
        CHECK(recv(refused, buf, 1, 0) < 0 && errno == ECONNRESET, "the client got: %s",
              strerror(errno));
        close(refused);
    } else {
        CHECK_U64(-refused, ECONNRESET, "the client got");
    }
    LOCKED(g_full = false);
    g_client = c;
}

/* 把 fd 用完，accept 只能失败。连接留在队列里，不能一直报上来，也不能丢 */
static void case_no_fds(void)
{
    struct sockaddr_in to = at(LOOPBACK, 2222);
    unsigned before = g_nr_conns;
    struct rlimit old, none;
    int c, probe;

    T_CASE("tcp: out of descriptors, the connection waits until one is closed");
    evl_stop(&g_loop);
    g_nr_flushes = g_nr_ready = 0;
    c = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(connect(c, (struct sockaddr *)&to, sizeof(to)) == 0, "connect: %s", strerror(errno));
    probe = dup(c);                     /* 下一个 fd 会是这个 */
    close(probe);
    getrlimit(RLIMIT_NOFILE, &old);
    none = (struct rlimit){ (rlim_t)probe, old.rlim_max };
    setrlimit(RLIMIT_NOFILE, &none);
    run();
    WAIT_UNTIL(g_nr_flushes);
    /* 还在关注的话，报告这个字节的那一轮里一定也有它 */
    CHECK_U64(send(g_client, "x", 1, 0), 1, "send");
    WAIT_UNTIL(g_nr_ready);
    evl_stop(&g_loop);
    CHECK_U64(g_nr_conns, before, "accepted without a descriptor");
    CHECK_U64(g_nr_flushes, 2, "the listener is called again and again");

    user_stream_hangup(g_conns[0].stream, true);
    run();
    WAIT_UNTIL(g_nr_conns == before + 1);
    setrlimit(RLIMIT_NOFILE, &old);
    close(c);
    close(g_client);
    /* 接受之后又试了一次，所以又停下了 */
    evl_stop(&g_loop);
    user_stream_hangup(g_conns[before].stream, true);
}

static void case_remove(void)
{
    struct user_forward_rule r = rule("tcp:127.0.0.1:2222-:23"), host;
    char text[256] = "";
    FILE *f = fmemopen(text, sizeof(text), "w");
    unsigned before = g_nr_conns;
    int c, user;

    if (!f)
        exit(2);
    T_CASE("remove: a port can be opened once, the report lists it");
    CHECK_U64(user_forward_open(&g_us, &r), VMM_ERR_SYS, "opened twice");
    CHECK(!strcmp(g_error, "netdev n0: hostfwd tcp:127.0.0.1:2222-10.0.2.15:23: "
                  "Address already in use"), "%s", g_error);
    add("udp::5353-:53");
    user_forward_report(&g_us, f);
    fclose(f);
    CHECK(!strcmp(text, "hostfwd tcp:127.0.0.1:2222-10.0.2.15:22\n"
                  "hostfwd udp:127.0.0.1:5353-10.0.2.15:53\n"), "%s", text);

    user = client(SOCK_STREAM, LOOPBACK, 40003, LOOPBACK, 2222);
    run();
    WAIT_UNTIL(g_nr_conns == before + 1);
    evl_stop(&g_loop);

    T_CASE("remove: named by its host side, exactly");
    CHECK_U64(user_forward_parse_host("rule", "udp::2222", &host), VMM_OK, "parse");
    CHECK_U64(user_forward_remove(&g_us, &host), VMM_ERR_INVAL, "other protocol");
    CHECK_U64(user_forward_parse_host("rule", "tcp:0.0.0.0:2222", &host), VMM_OK, "parse");
    CHECK_U64(user_forward_remove(&g_us, &host), VMM_ERR_INVAL, "other address");
    CHECK_U64(user_forward_parse_host("rule", "tcp::2223", &host), VMM_OK, "parse");
    CHECK_U64(user_forward_remove(&g_us, &host), VMM_ERR_INVAL, "other port");
    CHECK_U64(user_forward_parse_host("rule", "tcp::2222", &host), VMM_OK, "parse");
    CHECK_U64(user_forward_remove(&g_us, &host), VMM_OK, "this one");
    c = client(SOCK_STREAM, LOOPBACK, 40002, LOOPBACK, 2222);
    CHECK_U64(-c, ECONNREFUSED, "connect afterwards");

    T_CASE("remove: the port can be opened again although a connection still uses it");
    CHECK_U64(user_forward_open(&g_us, &r), VMM_OK, "%s", g_error);
    user_stream_hangup(g_conns[before].stream, false);
    close(user);
    CHECK_U64(user_forward_remove(&g_us, &host), VMM_OK, "removed again");
    CHECK_U64(g_nr_closed, 0, "the UDP port is still open");
}

/* ------------------------------------------------------------------ */
/* UDP                                                                 */
/* ------------------------------------------------------------------ */

static void case_udp(void)
{
    struct usernet_dgram answer = { .addr = addr_v4(LOOPBACK), .port = 40000, .ttl = 64,
                                    .data = "answer", .len = 6 };
    char buf[64];
    uint32_t mtu;
    int c;

    T_CASE("udp: a datagram is handed over, the answer leaves from where it came in");
    add("udp:0.0.0.0:5454-:54");
    run();
    /* 连着的 socket 只收 127.0.0.9:5454 发来的。不指定的话，内核会从 127.0.0.1 回答 127.0.0.1 */
    c = client(SOCK_DGRAM, LOOPBACK, 40000, ELSEWHERE, 5454);
    CHECK_U64(send(c, "question", 8, 0), 8, "send");
    WAIT_UNTIL(g_nr_dgrams == 1);
    CHECK(g_dgram.guest == GUEST && g_dgram.port == 54, "to %x:%u", g_dgram.guest, g_dgram.port);
    CHECK(addr_equal(g_dgram.d.addr, addr_v4(LOOPBACK)) && g_dgram.d.port == 40000, "from %s",
          ENDPOINT_TEXT(g_dgram.d.addr, g_dgram.d.port));
    CHECK(addr_equal(g_dgram.d.local, addr_v4(ELSEWHERE)), "sent to %s", ADDR_TEXT(g_dgram.d.local));
    CHECK(g_dgram.d.len == 8 && !memcmp(g_dgram.data, "question", 8), "content");
    answer.local = g_dgram.d.local;
    CHECK_U64(user_socket_send(g_dgram.sock, &answer, &mtu), 0, "answer");
    CHECK(recv(c, buf, sizeof(buf), 0) == 6 && !memcmp(buf, "answer", 6), "the client got: %s",
          strerror(errno));

    T_CASE("udp: a client that is gone is reported");
    close(c);
    CHECK_U64(user_socket_send(g_dgram.sock, &answer, &mtu), 0, "answer");
    WAIT_UNTIL(g_nr_errors == 1);
    CHECK(addr_equal(g_last_error.about.addr, addr_v4(LOOPBACK)) && g_last_error.about.port == 40000,
          "about %s", ENDPOINT_TEXT(g_last_error.about.addr, g_last_error.about.port));
    evl_stop(&g_loop);

    T_CASE("close: every port is closed");
    user_forward_close_all(&g_us);
    CHECK_U64(g_nr_closed, 2, "UDP ports taken from the stack");
    CHECK_PTR(g_us.forwards, NULL, "rules");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 只兜挂死，正常不到一秒 */
    T_HANG_GUARD(60);
    sem_init(&g_changed, 0, 0);
    case_rules();
    if (!enter_namespace()) {
        printf("  SKIP ports: no user and network namespace: %s\n", strerror(errno));
        return T_SUMMARY();
    }
    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    case_accept();
    case_no_fds();
    case_remove();
    case_udp();
    evl_destroy(&g_loop);
    return T_SUMMARY();
}
