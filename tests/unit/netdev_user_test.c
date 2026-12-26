/* tests/unit/netdev_user_test.c — --netdev user 怎样替协议栈计时，怎样让它等网线（src/net/user.c）
 *
 * 协议栈是替身，它想等到什么时候由测试指定，所以不必真的等上几分钟；测试定义的 usernet_* 代替库
 * 里的。真的协议栈接在同一个位置上，由 netdev_test 和 e2e 验证。
 *
 * 判据来源：include/usernet/usernet.h 对 usernet_deadline 和 usernet_expire 的约定：到了时刻一定
 * 调用，输入之后时刻可能提前；对 output 的约定：拒绝过一帧之后，又能收时调用 usernet_flush。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "net/user_sockets.h"
#include "usernet/usernet.h"
#include "harness.h"

int vmm_log_level = 3;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

/* ------------------------------------------------------------------ */
/* 替身：协议栈。只在 I/O 线程上被调用                                 */
/* ------------------------------------------------------------------ */

struct usernet { uint64_t now_ms; };

static struct usernet g_stack;
static uint64_t g_deadline = UINT64_MAX;
/* 收到一帧之后把时刻改到这么多毫秒以后 */
static _Atomic uint64_t g_next_in_ms;
/* 不为 0 时，下一次被叫醒的那一刻发现时限已经推后了这么多毫秒 */
static _Atomic uint64_t g_put_off_ms;
static uint64_t g_expected;             /* 应该在什么时候调用 usernet_expire */
static uint64_t g_expired_at;
static unsigned g_expired;
static bool g_got_frame;                /* 收到了帧，还没有被问过时刻 */
static sem_t g_asked, g_expire;
static const struct usernet_ops *g_ops;
static void *g_opaque;
/* 还想发给 guest 多少帧，每次 flush 都发到发不出去为止 */
static _Atomic unsigned g_backlog;
static _Atomic unsigned g_refused;
static sem_t g_sent_all;

struct usernet *usernet_create(const char *name, const struct usernet_ops *ops, void *opaque)
{
    (void)name;
    g_ops = ops;
    g_opaque = opaque;
    return &g_stack;
}

bool usernet_set_congestion(struct usernet *un, const char *name)
{
    (void)un;
    return !strcmp(name, "reno");
}

void usernet_destroy(struct usernet *un)
{
    (void)un;
}

void usernet_set_time(struct usernet *un, uint64_t now_ms)
{
    un->now_ms = now_ms;
}

uint64_t usernet_deadline(const struct usernet *un)
{
    (void)un;
    if (g_got_frame) {
        g_got_frame = false;
        sem_post(&g_asked);
    }
    return g_deadline;
}

void usernet_expire(struct usernet *un)
{
    uint64_t put_off = atomic_exchange(&g_put_off_ms, 0);

    if (put_off)
        g_deadline = g_expected = un->now_ms + put_off;
    if (un->now_ms < g_deadline)
        return;
    g_deadline = UINT64_MAX;
    g_expired_at = un->now_ms;
    g_expired++;
    sem_post(&g_expire);
}

void usernet_input(struct usernet *un, const uint8_t *frame, size_t len)
{
    (void)frame; (void)len;
    g_deadline = g_expected = un->now_ms + atomic_load(&g_next_in_ms);
    g_got_frame = true;
}

void usernet_flush(struct usernet *un)
{
    static const uint8_t frame[1000];

    (void)un;
    while (atomic_load(&g_backlog)) {
        if (!g_ops->output(g_opaque, frame, sizeof(frame))) {
            atomic_fetch_add(&g_refused, 1);
            return;
        }
        if (atomic_fetch_sub(&g_backlog, 1) == 1)
            sem_post(&g_sent_all);
    }
}

void usernet_conn_connected(struct usernet *un, struct usernet_conn *c, int err)
{
    (void)un; (void)c; (void)err;
}

void usernet_conn_ready(struct usernet *un, struct usernet_conn *c)
{
    (void)un; (void)c;
}

void usernet_flow_input(struct usernet *un, struct usernet_flow *f, const struct usernet_dgram *d)
{
    (void)un; (void)f; (void)d;
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *f, const struct usernet_error *e)
{
    (void)un; (void)f; (void)e;
}

uint64_t usernet_counter(const struct usernet *un, enum usernet_counter c)
{
    (void)un; (void)c;
    return 0;
}

const char *usernet_counter_name(enum usernet_counter c)
{
    (void)c;
    return "";
}

/* ------------------------------------------------------------------ */

/* 上限只兜事件永远不来的情况 */
static void wait_for(sem_t *s, const char *what)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 10;
    CHECK(sem_timedwait(s, &t) == 0, "%s did not come", what);
}

/* 发一帧，协议栈因此想在 in_ms 毫秒之后被叫醒。等到它被问过时刻才返回：几帧可能在一批里处理，
 * 问在一批之后，所以再发的帧一定要重新问一次 */
static void send_frame(struct netdev *nd, uint64_t in_ms)
{
    uint8_t frame[60] = { 0 };
    struct iovec iov = { frame, sizeof(frame) };

    atomic_store(&g_next_in_ms, in_ms);
    CHECK_U64(netdev_send(nd, 0, &iov, 1), VMM_OK, "netdev_send");
    wait_for(&g_asked, "the question for the next moment after a frame");
}

static enum netdev_rx_result ignore_frame(void *opaque, unsigned qi, const uint8_t *frame,
                                          size_t len)
{
    (void)opaque; (void)qi; (void)frame; (void)len;
    return NETDEV_RX_DONE;
}

static void expect_expired(const char *what)
{
    wait_for(&g_expire, what);
    CHECK(g_expired_at >= g_expected, "%s: %llu ms too early", what,
          (unsigned long long)(g_expected - g_expired_at));
}

/* 每个样本一行，格式见 tools/tcp_plot.py */
static void case_trace(void)
{
    static const struct usernet_tcp_sample sample = {
        .event = "ack", .now_ms = 1234, .guest_port = 40000, .peer = 0xc0000207, .peer_port = 80,
        .acked = 5, .cwnd = 6, .ssthresh = 7, .pipe = 8, .snd_wnd = 9, .srtt_ms = 10.5, .rto_ms = 11,
    };
    char path[] = "/tmp/netdev_user_test.XXXXXX", arg[128], text[256] = "";
    static struct event_loop loop;
    static const struct netdev_frontend fe = { .receive = ignore_frame };
    struct netdev *nd = NULL;
    int fd = mkstemp(path);

    T_CASE("trace: one line for each sample");
    CHECK(fd >= 0, "mkstemp");
    snprintf(arg, sizeof(arg), "user,id=n0,congestion=reno,tcp-trace=%s", path);
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    CHECK_U64(netdev_parse(arg, &nd), VMM_OK, "parse");
    netdev_set_frontend(nd, &fe, NULL);
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    g_ops->tcp_sample(g_opaque, &sample);
    netdev_close(nd);
    free(nd);
    CHECK(read(fd, text, sizeof(text) - 1) > 0, "empty");
    CHECK(!strcmp(text, "ms,connection,event,acked,cwnd,ssthresh,pipe,snd_wnd,srtt_ms,rto_ms\n"
                        "1234,40000-192.0.2.7:80,ack,5,6,7,8,9,10.5,11\n"), "trace: %s", text);
    close(fd);
    unlink(path);

    T_CASE("congestion: an unknown algorithm is refused");
    CHECK_U64(netdev_parse("user,id=n0,congestion=renoo", &nd), VMM_OK, "parse");
    netdev_set_frontend(nd, &fe, NULL);
    CHECK(netdev_open(nd, &loop) != VMM_OK, "opened");
    free(nd);
    evl_destroy(&loop);
}

int main(int argc, char **argv)
{
    static const struct netdev_frontend fe = { .receive = ignore_frame };
    static struct event_loop loop;
    struct netdev *nd = NULL;

    T_MAIN_BEGIN();
    /* 只兜挂死，正常不到一秒 */
    T_HANG_GUARD(60);
    sem_init(&g_asked, 0, 0);
    sem_init(&g_expire, 0, 0);
    sem_init(&g_sent_all, 0, 0);

    T_CASE("timer: the stack is called when the moment it waits for has come");
    CHECK_U64(netdev_parse("user,id=n0", &nd), VMM_OK, "parse");
    if (!nd)
        return T_SUMMARY();
    netdev_set_frontend(nd, &fe, NULL);
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    send_frame(nd, 30);
    expect_expired("first deadline");

    T_CASE("timer: an input may bring the moment forward");
    send_frame(nd, 3600 * 1000);
    send_frame(nd, 30);
    expect_expired("the earlier one");

    /* 推后不重新设定，所以会在旧的时刻白醒一次，那之后必须设成新的。推后由替身在醒来的那一刻做，
     * 而不是在旧的时刻之前再发一帧：机器忙的时候赶不上 */
    T_CASE("timer: a moment that was put off still comes");
    atomic_store(&g_put_off_ms, 30);
    send_frame(nd, 30);
    expect_expired("the later one");

    /* 这么多帧远远超出一对 socket 装得下的 */
    T_CASE("link: a stack whose frame was refused is called again when there is room");
    atomic_store(&g_backlog, 20000);
    send_frame(nd, 3600 * 1000);
    wait_for(&g_sent_all, "the last frame");
    CHECK(atomic_load(&g_refused) > 0, "no frame was ever refused");
    evl_stop(&loop);
    CHECK_U64(g_expired, 3, "calls after a deadline");
    netdev_close(nd);
    evl_destroy(&loop);
    free(nd);
    case_trace();
    return T_SUMMARY();
}
