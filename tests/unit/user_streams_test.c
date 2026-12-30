/* tests/unit/user_streams_test.c — 用户态协议栈的 TCP 连接在 host 上的 socket（src/net/user_streams.c）
 *
 * 另一端是测试自己的 socket，内核在中间。协议栈是替身，测试定义的 usernet_* 代替库里的：收到通知就
 * 按约定把能读的都读掉，读到 EAGAIN 为止，这样“边沿触发会不会漏掉一次通知”才查得出来。
 *
 * 判据来源：include/usernet/usernet.h 对 connect、read、write、shutdown、hangup 的约定；tcp(7)、
 * socket(7) 的 SO_LINGER。
 *
 * 在自己的 user + net namespace 里运行，不允许建的话 SKIP：那里没有别的程序占用端口，回环接口的行为
 * 也不受 host 的网络配置影响。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"
#include "harness.h"

int vmm_log_level = 3;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

/* ------------------------------------------------------------------ */
/* 替身：协议栈。通知在 I/O 线程上来                                   */
/* ------------------------------------------------------------------ */

struct usernet_conn {
    struct usernet_stream *stream;
    bool                   reported;        /* 知道连上没有了 */
    int                    connect_err;
    bool                   paused;          /* 不读，等 resume */
    size_t                 got, sent, to_send;
    ssize_t                end;             /* 最后一次读的结果：0 是头，负的是错误 */
};

static struct usernet_conn *g_conn;
static unsigned g_flushes;
static volatile sig_atomic_t g_sigpipe;
static sem_t g_changed;                     /* 每次 flush 一下 */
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
    (void)un;
    LOCKED(c->reported = true; c->connect_err = err);
}

void usernet_conn_ready(struct usernet *un, struct usernet_conn *c)
{
    (void)un; (void)c;
}

/* 转发用不到，但是和要测的代码在一起 */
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

/* 像协议栈那样：能写的写，能读的读，直到 EAGAIN */
static void on_flush(void *opaque)
{
    static uint8_t buf[2][3000];
    const struct iovec iov[2] = { { buf[0], sizeof(buf[0]) }, { buf[1], sizeof(buf[1]) } };
    struct usernet_conn *c = g_conn;
    ssize_t n = 0;

    (void)opaque;
    pthread_mutex_lock(&g_lock);
    g_flushes++;
    while (!c->connect_err && c->sent < c->to_send &&
           (n = user_stream_write(c->stream, iov, 2)) > 0)
        c->sent += (size_t)n;
    while (!c->connect_err && !c->paused && c->end == -EAGAIN) {
        n = user_stream_read(c->stream, iov, 2);
        if (n > 0)
            c->got += (size_t)n;
        else if (n != -EAGAIN)
            c->end = n;
        else
            break;
    }
    pthread_mutex_unlock(&g_lock);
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

static uint16_t g_port;

static struct in6_addr g_addr;          /* 连接哪里，环回地址 */

/* g_addr 上监听的 socket，端口在 g_port */
static int make_listener(void)
{
    struct sockaddr_storage a;
    socklen_t len = user_sockaddr(&a, g_addr, 0);
    int fd = socket(a.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0 || bind(fd, (struct sockaddr *)&a, len) < 0 || listen(fd, 8) < 0 ||
        getsockname(fd, (struct sockaddr *)&a, &len) < 0) {
        perror("listener");
        exit(2);
    }
    /* 端口在两种 sockaddr 里的位置相同 */
    g_port = ntohs(((struct sockaddr_in *)&a)->sin_port);
    return fd;
}

/* 连上 listener，*peer 是另一端。事件循环在这之后才启动，之前测试可以随意设置 */
static void open_stream(struct usernet_conn *c, int listener, int *peer)
{
    struct timeval limit = { .tv_sec = 10 };
    int err = 0;

    *c = (struct usernet_conn){ .end = -EAGAIN };
    g_conn = c;
    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    c->stream = user_stream_connect(&g_us, g_addr, g_port, c, &err);
    CHECK(c->stream, "connect: errno %d", -err);
    if (!c->stream)
        exit(1);
    if (!peer)
        return;
    *peer = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    if (*peer < 0 || setsockopt(*peer, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) < 0) {
        perror("accept");
        exit(2);
    }
}

static void run(void)
{
    CHECK_U64(evl_start(&g_loop, "io"), VMM_OK, "evl_start");
}

/* 停下之后关闭 stream，peer 由调用者继续检查 */
static void finish(struct usernet_conn *c, bool reset)
{
    evl_stop(&g_loop);
    user_stream_hangup(c->stream, reset);
    evl_destroy(&g_loop);
}

/* ------------------------------------------------------------------ */

static void case_connect(int listener)
{
    /* 文档专用的地址（RFC 5737、RFC 3849），这个 namespace 里没有去那里的路 */
    static const struct in6_addr nowhere6 = { .s6_addr = { 0x20, 0x01, 0x0d, 0xb8, [15] = 7 } };
    struct in6_addr nowhere = addr_is_v4(g_addr) ? addr_v4(IPV4(192, 0, 2, 7)) : nowhere6;
    struct usernet_conn c;
    int peer, err = 0;

    T_CASE("stream: a connection is reported once it is there");
    open_stream(&c, listener, &peer);
    run();
    WAIT_UNTIL(c.reported);
    CHECK_U64(-c.connect_err, 0, "error");
    finish(&c, false);
    CHECK(recv(peer, &err, 1, 0) == 0, "the other side reads the end after a normal close");
    close(peer);

    T_CASE("stream: a refused connection is reported with the reason");
    close(listener);                    /* 端口上没有人了 */
    open_stream(&c, -1, NULL);
    run();
    WAIT_UNTIL(c.reported);
    CHECK_U64(-c.connect_err, ECONNREFUSED, "error");
    finish(&c, true);

    T_CASE("stream: no route is known at once");
    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    CHECK(!user_stream_connect(&g_us, nowhere, 80, &c, &err), "connected");
    CHECK_U64(-err, ENETUNREACH, "error");
    evl_destroy(&g_loop);
}

static void case_data(int listener)
{
    static uint8_t data[1 << 20];
    struct usernet_conn c;
    size_t got = 0;
    ssize_t n;
    int peer;

    T_CASE("stream: data and the end arrive, although the edge is reported only once");
    open_stream(&c, listener, &peer);
    run();
    CHECK_U64(send(peer, data, sizeof(data), 0), sizeof(data), "sent by the other side");
    shutdown(peer, SHUT_WR);
    WAIT_UNTIL(c.end != -EAGAIN);
    CHECK_U64(c.got, sizeof(data), "bytes read");
    CHECK_U64(-c.end, 0, "how it ended");
    finish(&c, false);
    close(peer);

    T_CASE("stream: writing goes on when the other side makes room");
    open_stream(&c, listener, &peer);
    c.to_send = 32 << 20;                       /* 装不进内核的缓冲 */
    run();
    WAIT_UNTIL(c.sent);
    while (got < c.to_send && (n = recv(peer, data, sizeof(data), 0)) > 0)
        got += (size_t)n;
    CHECK(got >= c.to_send, "only %zu bytes arrived", got);
    evl_stop(&g_loop);

    T_CASE("stream: shutdown ends one direction only");
    user_stream_shutdown(c.stream);
    while ((n = recv(peer, data, sizeof(data), 0)) > 0)
        got += (size_t)n;
    CHECK(n == 0 && got == c.sent, "recv returned %zd after %zu of %zu bytes", n, got, c.sent);
    CHECK_U64(send(peer, "abc", 3, 0), 3, "sent by the other side");
    run();
    WAIT_UNTIL(c.got == 3);
    finish(&c, false);
    close(peer);
}

static void case_break(int listener)
{
    const struct linger discard = { .l_onoff = 1, .l_linger = 0 };
    struct usernet_conn c;
    uint8_t byte;
    int peer;

    T_CASE("stream: a reset from the other side is an error, not the end");
    open_stream(&c, listener, &peer);
    run();
    WAIT_UNTIL(c.reported);
    CHECK(setsockopt(peer, SOL_SOCKET, SO_LINGER, &discard, sizeof(discard)) == 0, "SO_LINGER");
    close(peer);
    WAIT_UNTIL(c.end != -EAGAIN);
    CHECK_U64(-c.end, ECONNRESET, "how it ended");
    evl_stop(&g_loop);
    CHECK_U64(-user_stream_write(c.stream, &(struct iovec){ &byte, 1 }, 1), EPIPE,
              "writing afterwards");
    CHECK_U64(g_sigpipe, 0, "SIGPIPE, which would kill the VMM");
    finish(&c, true);

    T_CASE("stream: hanging up with a reset is seen as one");
    open_stream(&c, listener, &peer);
    finish(&c, true);
    CHECK(recv(peer, &byte, 1, 0) < 0 && errno == ECONNRESET, "the other side got: %s",
          strerror(errno));
    close(peer);
}

static void on_sigpipe(int sig)
{
    (void)sig;
    g_sigpipe++;
}

static void run_cases(struct in6_addr addr)
{
    int listener;

    printf("  %s\n", ADDR_TEXT(addr));
    g_addr = addr;
    listener = make_listener();
    case_data(listener);
    case_break(listener);
    case_connect(listener);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 只兜挂死，正常不到一秒 */
    T_HANG_GUARD(60);
    sem_init(&g_changed, 0, 0);
    signal(SIGPIPE, on_sigpipe);
    if (!enter_namespace()) {
        T_CASE("stream: skipped");
        printf("  SKIP streams: no user and network namespace: %s\n", strerror(errno));
        return T_SUMMARY();
    }
    run_cases(addr_v4(INADDR_LOOPBACK));
    run_cases(in6addr_loopback);
    return T_SUMMARY();
}
