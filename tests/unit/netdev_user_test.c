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
#include <linux/if_tun.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "net/user.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"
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
static bool g_host_loopback;
static unsigned g_flushes;
static unsigned g_allowed;              /* usernet_set_offload */
static size_t g_in_len;                 /* 最近收到的一帧 */
static struct usernet_offload g_in_todo;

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

void usernet_set_offload(struct usernet *un, unsigned allowed)
{
    (void)un;
    g_allowed = allowed;
}

void usernet_input(struct usernet *un, const uint8_t *frame, size_t len,
                   const struct usernet_offload *todo)
{
    (void)frame;
    g_in_len = len;
    g_in_todo = *todo;
    g_deadline = g_expected = un->now_ms + atomic_load(&g_next_in_ms);
    g_got_frame = true;
}

void usernet_flush(struct usernet *un)
{
    static const uint8_t frame[1000];

    (void)un;
    g_flushes++;
    while (atomic_load(&g_backlog)) {
        if (!g_ops->output(g_opaque, frame, sizeof(frame), &(struct usernet_offload){ 0 })) {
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

void usernet_set_host_loopback(struct usernet *un, bool allowed)
{
    (void)un;
    g_host_loopback = allowed;
}

void usernet_report(const struct usernet *un, FILE *f)
{
    (void)un;
    fputs("connections and flows\n", f);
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
    struct usernet_tcp_sample sample = {
        .event = "ack", .now_ms = 1234, .guest_port = 40000, .peer = addr_v4(IPV4(192, 0, 2, 7)),
        .peer_port = 80,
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
    sample.peer = in6addr_loopback;
    g_ops->tcp_sample(g_opaque, &sample);
    netdev_close(nd);
    free(nd);
    CHECK(read(fd, text, sizeof(text) - 1) > 0, "empty");
    CHECK(!strcmp(text, "ms,connection,event,acked,cwnd,ssthresh,pipe,snd_wnd,srtt_ms,rto_ms\n"
                        "1234,40000-192.0.2.7:80,ack,5,6,7,8,9,10.5,11\n"
                        "1234,40000-[::1]:80,ack,5,6,7,8,9,10.5,11\n"), "trace: %s", text);
    close(fd);
    unlink(path);

    T_CASE("congestion: an unknown algorithm is refused");
    CHECK_U64(netdev_parse("user,id=n0,congestion=renoo", &nd), VMM_OK, "parse");
    netdev_set_frontend(nd, &fe, NULL);
    CHECK(netdev_open(nd, &loop) != VMM_OK, "opened");
    free(nd);
    evl_destroy(&loop);
}

/* ------------------------------------------------------------------ */
/* virtio 网络头                                                       */
/* ------------------------------------------------------------------ */

static uint8_t g_received[NETDEV_RX_BUF];
static size_t g_received_len;
static sem_t g_got_out;

static enum netdev_rx_result take_frame(void *opaque, unsigned qi, const uint8_t *frame, size_t len)
{
    (void)opaque; (void)qi;
    memcpy(g_received, frame, len);
    g_received_len = len;
    sem_post(&g_got_out);
    return NETDEV_RX_DONE;
}

/* 协议栈交出一帧，返回前端看到的网络头 */
static struct virtio_net_hdr_v1 header_of(size_t len, uint16_t type, struct usernet_offload todo)
{
    static uint8_t frame[USERNET_LARGE_MAX];
    struct virtio_net_hdr_v1 h;

    frame[12] = (uint8_t)(type >> 8);
    frame[13] = (uint8_t)type;
    frame[len - 1] = 0x5a;
    CHECK(g_ops->output(g_opaque, frame, len, &todo), "a frame of %zu bytes was refused", len);
    wait_for(&g_got_out, "the frame");
    CHECK_U64(g_received_len, sizeof(h) + len, "length");
    CHECK(!memcmp(g_received + sizeof(h), frame, len), "content");
    frame[len - 1] = 0;
    memcpy(&h, g_received, sizeof(h));
    return h;
}

static void case_header_out(void)
{
    struct virtio_net_hdr_v1 h, none = { 0 };

    T_CASE("offload: the virtio header says what the stack has left to the guest");
    h = header_of(60, 0x0806, (struct usernet_offload){ 0 });
    CHECK(!memcmp(&h, &none, sizeof(h)), "nothing left");
    h = header_of(60, 0x0800, (struct usernet_offload){ .csum_start = 34, .csum_offset = 16 });
    CHECK(h.flags == VIRTIO_NET_HDR_F_NEEDS_CSUM && h.gso_type == VIRTIO_NET_HDR_GSO_NONE,
          "checksum: flags %u, gso_type %u", h.flags, h.gso_type);
    CHECK(h.csum_start == 34 && h.csum_offset == 16, "checksum at %u + %u", h.csum_start,
          h.csum_offset);
    h = header_of(USERNET_LARGE_MAX, 0x0800, (struct usernet_offload){ 34, 16, 1448, 66 });
    CHECK(h.flags == VIRTIO_NET_HDR_F_NEEDS_CSUM && h.gso_type == VIRTIO_NET_HDR_GSO_TCPV4,
          "IPv4: flags %u, gso_type %u", h.flags, h.gso_type);
    CHECK(h.gso_size == 1448 && h.hdr_len == 66, "gso_size %u, hdr_len %u", h.gso_size, h.hdr_len);
    h = header_of(USERNET_LARGE_MAX, 0x86dd, (struct usernet_offload){ 54, 16, 1428, 86 });
    CHECK_U64(h.gso_type, VIRTIO_NET_HDR_GSO_TCPV6, "IPv6");
}

static void send_with_header(struct netdev *nd, struct virtio_net_hdr_v1 h, size_t len)
{
    static uint8_t frame[USERNET_LARGE_MAX + 1];
    struct iovec iov[2] = { { &h, sizeof(h) }, { frame, len } };

    atomic_store(&g_next_in_ms, 3600 * 1000);
    CHECK_U64(netdev_send(nd, 0, iov, 2), VMM_OK, "netdev_send");
    wait_for(&g_asked, "the question for the next moment after a frame");
    CHECK_U64(g_in_len, len, "length");
}

static void case_header_in(struct netdev *nd)
{
    T_CASE("offload: the stack is told what the guest has left to it");
    /* 没有 NEEDS_CSUM 或者 gso_type 时，别的字段没有意义 */
    send_with_header(nd, (struct virtio_net_hdr_v1){ .gso_size = 9, .csum_start = 9 }, 60);
    CHECK(!g_in_todo.csum_start && !g_in_todo.gso_size, "nothing left");
    send_with_header(nd, (struct virtio_net_hdr_v1){
        .flags = VIRTIO_NET_HDR_F_NEEDS_CSUM, .csum_start = 34, .csum_offset = 6 }, 1514);
    CHECK(g_in_todo.csum_start == 34 && g_in_todo.csum_offset == 6 && !g_in_todo.gso_size,
          "checksum");
    send_with_header(nd, (struct virtio_net_hdr_v1){
        .flags = VIRTIO_NET_HDR_F_NEEDS_CSUM, .csum_start = 34, .csum_offset = 16,
        .gso_type = VIRTIO_NET_HDR_GSO_TCPV4, .gso_size = 1448, .hdr_len = 66 }, USERNET_LARGE_MAX);
    CHECK(g_in_todo.gso_size == 1448 && g_in_todo.hdr_len == 66, "segments");
    send_with_header(nd, (struct virtio_net_hdr_v1){ 0 }, USERNET_LARGE_MAX + 1);
}

static void case_offload(void)
{
    static const struct netdev_frontend fe = { .receive = take_frame, .vnet_hdr = true };
    static const struct { unsigned tun, stack; } flags[] = {
        { TUN_F_CSUM, USERNET_CSUM },
        { TUN_F_CSUM | TUN_F_TSO4, USERNET_CSUM | USERNET_TSO4 },
        { TUN_F_CSUM | TUN_F_TSO6, USERNET_CSUM | USERNET_TSO6 },
        { 0, 0 },
    };
    static struct event_loop loop;
    struct netdev *nd = NULL;
    size_t i;

    T_CASE("offload: the front end decides what the stack may leave to the guest");
    if (netdev_parse("user,id=n0", &nd) != VMM_OK || evl_init(&loop) != VMM_OK)
        exit(2);
    netdev_set_frontend(nd, &fe, NULL);
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    CHECK(netdev_has_offload(nd), "no offload");
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        CHECK_U64(netdev_set_offload(nd, flags[i].tun), VMM_OK, "set");
        CHECK_U64(g_allowed, flags[i].stack, "TUN_F 0x%x", flags[i].tun);
    }
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    case_header_out();
    case_header_in(nd);
    evl_stop(&loop);
    netdev_close(nd);
    evl_destroy(&loop);
    free(nd);
}

/* 事件循环不运行，没有人取走帧，能写进去的就是网线装得下的 */
static void case_wire(void)
{
    static const struct netdev_frontend fe = { .receive = take_frame, .vnet_hdr = true };
    /* 对方按 MSS 1448 能发的最长的帧，窗口里最后还剩一点零头，又是一帧 */
    enum { DATA = 44 * 1448 };
    static uint8_t frame[66 + DATA];
    struct virtio_net_hdr_v1 h = { .gso_type = VIRTIO_NET_HDR_GSO_TCPV4, .gso_size = 1448 };
    const struct usernet_offload todo = { 34, 16, 1448, 66 };
    struct iovec iov[2] = { { &h, sizeof(h) }, { frame, sizeof(frame) } };
    static struct event_loop loop;
    struct netdev *nd = NULL;
    size_t sent;

    T_CASE("link: a whole window fits in both directions");
    if (netdev_parse("user,id=n0", &nd) != VMM_OK || evl_init(&loop) != VMM_OK)
        exit(2);
    netdev_set_frontend(nd, &fe, NULL);
    CHECK_U64(netdev_open(nd, &loop), VMM_OK, "netdev_open");
    for (sent = 0; sent < USERNET_WINDOW; sent += DATA)
        CHECK_U64(netdev_send(nd, 0, iov, 2), VMM_OK, "from the guest, after %zu bytes", sent);
    for (sent = 0; sent < USERNET_WINDOW; sent += DATA)
        CHECK(g_ops->output(g_opaque, frame, sizeof(frame), &todo), "to the guest, after %zu bytes", sent);
    netdev_close(nd);
    evl_destroy(&loop);
    free(nd);
}

/* ------------------------------------------------------------------ */
/* 别的线程交来的事                                                    */
/* ------------------------------------------------------------------ */

struct test_job {
    struct user_job job;
    struct netdev_user *u;
    pthread_t thread;
    unsigned  order;
};

static unsigned g_jobs_done;
static sem_t g_job_done;

static void run_job(struct user_job *job, struct netdev_user *u)
{
    struct test_job *t = (struct test_job *)job;

    t->u = u;
    t->thread = pthread_self();
    t->order = ++g_jobs_done;
    sem_post(&g_job_done);
}

static struct netdev *open_user(const char *arg, struct event_loop *loop)
{
    static const struct netdev_frontend fe = { .receive = ignore_frame };
    struct netdev *nd = NULL;

    if (netdev_parse(arg, &nd) != VMM_OK)
        exit(2);
    netdev_set_frontend(nd, &fe, NULL);
    if (netdev_open(nd, loop) == VMM_OK)
        return nd;
    free(nd);
    return NULL;
}

static void case_jobs(void)
{
    struct test_job jobs[3] = { { .job.run = run_job }, { .job.run = run_job },
                                { .job.run = run_job } };
    static struct event_loop loop;
    struct netdev *a, *b;
    char text[256] = "";
    FILE *f = fmemopen(text, sizeof(text), "w");
    struct netdev_user *u;
    unsigned flushes;

    if (!f)
        exit(2);
    T_CASE("jobs: a user network is found by its id, or because it is the only one");
    CHECK_U64(evl_init(&loop), VMM_OK, "evl_init");
    CHECK_PTR(netdev_user_find(NULL), NULL, "none");
    a = open_user("user,id=n0", &loop);
    u = netdev_user_find(NULL);
    CHECK(u && u == netdev_user_find("n0") && !netdev_user_find("n1"), "one");
    b = open_user("user,id=n1", &loop);
    CHECK_PTR(netdev_user_find(NULL), NULL, "two, which one?");
    CHECK(netdev_user_find("n0") == u && netdev_user_find("n1") && netdev_user_find("n1") != u,
          "two with names");
    netdev_close(b);
    free(b);
    CHECK_PTR(netdev_user_find(NULL), u, "one again");

    T_CASE("jobs: run on the thread of the stack, in order, then the stack gets its turn");
    netdev_user_submit(u, &jobs[0].job);
    netdev_user_submit(u, &jobs[1].job);
    flushes = g_flushes;
    CHECK_U64(g_jobs_done, 0, "ran on the thread that asked");
    CHECK_U64(evl_start(&loop, "io"), VMM_OK, "evl_start");
    wait_for(&g_job_done, "first job");
    wait_for(&g_job_done, "second job");
    evl_stop(&loop);
    CHECK(jobs[0].u == u && !pthread_equal(jobs[0].thread, pthread_self()), "thread");
    CHECK(jobs[0].order == 1 && jobs[1].order == 2, "order %u %u", jobs[0].order, jobs[1].order);
    CHECK_U64(g_flushes, flushes + 1, "flushes");

    T_CASE("jobs: one that comes when the thread has stopped is still done");
    netdev_user_submit(u, &jobs[2].job);
    netdev_user_finish_jobs();
    CHECK_U64(jobs[2].order, 3, "order");

    T_CASE("report: connections, flows and counters");
    netdev_user_report(u, f);
    fclose(f);
    CHECK(!strcmp(text, "connections and flows\ncounters:\n"), "%s", text);
    netdev_close(a);
    free(a);

    T_CASE("host loopback: passed on to the stack");
    a = open_user("user,id=n0", &loop);
    CHECK(g_host_loopback, "on by default");
    netdev_close(a);
    free(a);
    a = open_user("user,id=n0,host-loopback=off", &loop);
    CHECK(!g_host_loopback, "off");
    netdev_close(a);
    free(a);

    T_CASE("hostfwd: a port that cannot be opened is an error at the start");
    CHECK_PTR(open_user("user,id=n0,hostfwd=tcp:192.0.2.1:1-:1", &loop), NULL, "opened");
    CHECK_PTR(netdev_user_find("n0"), NULL, "left behind");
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
    sem_init(&g_job_done, 0, 0);
    sem_init(&g_got_out, 0, 0);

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
    case_offload();
    case_wire();
    case_jobs();
    return T_SUMMARY();
}
