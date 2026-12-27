/* tests/unit/vhost_user_peer.h — 测 vhost-user front end 用的后端、guest 内存、事件循环和 transport
 *
 * 后端是 socketpair 另一头的一个线程（struct peer），按协议回答并把收到的消息依次记成
 * 日志，次序就是判据。
 *
 * 记法：NUM0:64 是把环 0 的大小设成 64，EN0:1 启用，KICK0 / CALL0 / ERR0 交 fd，
 * STOP0 是 GET_VRING_BASE，DONE0 是后端把环 0 里的请求做完。
 *
 * 整个文件由一个测试包含，定义了 vmm_log、evl_*、connect、clock_gettime 的替身。
 */
#ifndef TEST_VHOST_USER_PEER_H
#define TEST_VHOST_USER_PEER_H

#ifndef _GNU_SOURCE
#error "define _GNU_SOURCE before the first include"
#endif
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "virtio/virtio.h"
#include "vhost_user_wire.h"
#include "harness.h"
#include "fake_mem.h"

int vmm_log_level = -1;
static char g_logs[4096];       /* 上一次清空以来的全部日志 */

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_logs);
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_logs + n, sizeof(g_logs) - n, fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_logs + n);
    n = strlen(g_logs);
    snprintf(g_logs + n, sizeof(g_logs) - n, "\n");
}

#define CHECK_SAID(what)                                                      \
    CHECK(strstr(g_logs, (what)), "log says \"%s\", it is:\n%s", what, g_logs)

static unsigned count_of(const char *what)
{
    const char *p = g_logs;
    unsigned n = 0;

    while ((p = strstr(p, what)))
        n++, p++;
    return n;
}

/* 时钟可以调快，用来走到“等得太久”的分支 */
static unsigned g_clock_rate = 1;

int clock_gettime(clockid_t id, struct timespec *t)
{
    int r = (int)syscall(SYS_clock_gettime, id, t);
    uint64_t ns = ((uint64_t)t->tv_sec * 1000000000u + (uint64_t)t->tv_nsec) * g_clock_rate;

    t->tv_sec = (time_t)(ns / 1000000000u);
    t->tv_nsec = (long)(ns % 1000000000u);
    return r;
}

/* ------------------------------------------------------------------ */
/* guest 内存：一个 memfd，分成两段，中间留洞                          */
/* ------------------------------------------------------------------ */

#define PART     0x40000u
#define HIGH_GPA 0x100000000ull
static uint8_t *g_ram;
static struct vmm_vm g_vm;

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    unsigned i;

    (void)opaque;
    for (i = 0; i < g_nr_slots; i++)
        if (gpa >= g_slots[i].gpa && gpa - g_slots[i].gpa + len <= g_slots[i].size) {
            *hva = (uint8_t *)g_slots[i].hva + (gpa - g_slots[i].gpa);
            return 0;
        }
    return -1;
}

static void ram_init(void)
{
    g_vm.mem.ram_fd = memfd_create("ram", MFD_CLOEXEC);
    if (g_vm.mem.ram_fd < 0 || ftruncate(g_vm.mem.ram_fd, 2 * PART) != 0)
        exit(2);
    g_ram = mmap(NULL, 2 * PART, PROT_READ | PROT_WRITE, MAP_SHARED, g_vm.mem.ram_fd, 0);
    if (g_ram == MAP_FAILED)
        exit(2);
    g_nr_slots = 2;
    g_slots[0] = (struct vmm_mem_slot){ .gpa = 0, .size = PART, .hva = g_ram,
                                        .fd = g_vm.mem.ram_fd };
    g_slots[1] = (struct vmm_mem_slot){ .gpa = HIGH_GPA, .size = PART, .hva = g_ram + PART,
                                        .fd = g_vm.mem.ram_fd, .fd_offset = PART };
}

/* 环 0 在低的一段，环 1 起在高的一段 */
static uint64_t ring_gpa(unsigned qi, unsigned part)
{
    return (qi ? HIGH_GPA + 0x4000u * (qi - 1) : 0x4000u) + 0x1000u * part;
}

static uint16_t *ring_ptr(unsigned qi, unsigned part)
{
    void *p;

    if (map(NULL, ring_gpa(qi, part), 4, &p) != 0)
        exit(2);
    return p;
}

#define AVAIL_IDX(qi) (ring_ptr(qi, 1)[1])
#define USED_IDX(qi)  (ring_ptr(qi, 2)[1])

/* ------------------------------------------------------------------ */
/* 事件循环和 transport                                                */
/* ------------------------------------------------------------------ */

static struct { int fd; uint32_t events; evl_handler_fn fn; void *opaque; } g_evl[80];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].events = events;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

int evl_del(struct event_loop *loop, int fd)
{
    unsigned i;

    (void)loop;
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            g_evl[i].fd = -1;
    return VMM_OK;
}

static unsigned g_nr_evl_mod;

int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    unsigned i;

    (void)loop;
    g_nr_evl_mod++;
    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            g_evl[i].events = events;
    return VMM_OK;
}

/* I/O 线程跑一轮，最多等 ms 毫秒第一个事件，返回派发了几个 */
static unsigned io_run(int ms)
{
    struct pollfd p[80];
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++)
        p[i] = (struct pollfd){ .fd = g_evl[i].fd, .events = (short)g_evl[i].events };
    if (poll(p, g_nr_evl, ms) <= 0)
        return 0;
    for (i = 0; i < g_nr_evl; i++)
        if (p[i].revents) {
            g_evl[i].fn(g_evl[i].opaque, p[i].fd, (uint32_t)p[i].revents);
            n++;
        }
    return n;
}

static unsigned g_notify[VIRTIO_MAX_QUEUES], g_notify_config;
static int g_irqfd = -1;            /* transport 给队列 0 的 irqfd */
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; g_notify_config++; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static int  t_irqfd(struct virtio_dev *vd, unsigned qi) { (void)vd; return qi ? -1 : g_irqfd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .reset = t_reset, .queue_irqfd = t_irqfd,
};

/* ------------------------------------------------------------------ */
/* 后端                                                                */
/* ------------------------------------------------------------------ */

#define PEER_RINGS 4

/* 收到 kick 时环里有请求怎么办 */
enum on_kick { DO_REQUESTS, DO_NOTHING, HANG_UP, REPORT_ERROR };

/* 对 .bad 指定的请求，回答成什么样 */
enum bad { REFUSE = 1, CLOSE, WRONG_REQUEST, NO_REPLY_FLAG, WRONG_SIZE, WRONG_VERSION, EMPTY };

static struct peer {
    int       sock;
    pthread_t thread;
    char      log[2048];
    uint64_t  features, protocol, queues;
    uint8_t   config[60];
    /* 出错的方式 */
    uint32_t  bad_request;
    enum bad  bad;
    unsigned  reply_delay_ms;
    bool      reply_bytewise;
    enum on_kick on_kick;
    unsigned  work_ms;              /* 做完请求要多久 */
    /* 收到的 */
    uint64_t  set_features, set_protocol;
    unsigned  unacked;              /* 没带 NEED_REPLY 的 SET 类消息数 */
    struct wire mem;                /* SET_MEM_TABLE 原文 */
    ino_t     mem_ino[8];
    struct wire addr[PEER_RINGS];
    int       kick[PEER_RINGS], call[PEER_RINGS], err[PEER_RINGS];
    unsigned  kicks[PEER_RINGS];
    bool      pending[PEER_RINGS];  /* 收到 kick 时看到的请求，还没有做 */
    bool      running[PEER_RINGS];
} g_p;

static void __attribute__((format(printf, 1, 2))) peer_log(const char *fmt, ...)
{
    size_t n = strlen(g_p.log);
    va_list ap;

    if (n && n + 1 < sizeof(g_p.log))
        g_p.log[n++] = ' ';
    va_start(ap, fmt);
    vsnprintf(g_p.log + n, sizeof(g_p.log) - n, fmt, ap);
    va_end(ap);
}

static void set_fd(int *slot, struct wire *m)
{
    if (*slot >= 0)
        close(*slot);
    *slot = m->nr_fds == 1 && !(m->u32[0] & W_NOFD) ? m->fds[0] : -1;
}

/* 记下一条消息，GET 类的回答写回 *m */
static void peer_ring_message(struct wire *m)
{
    unsigned qi = m->u32[0] & 0xFF, val = m->u32[1];

    switch (m->request) {
    case W_NUM:    peer_log("NUM%u:%u", qi, val); break;
    case W_BASE:   peer_log("BASE%u:%u", qi, val); break;
    case W_ENABLE: peer_log("EN%u:%u", qi, val); break;
    case W_ADDR:   peer_log("ADDR%u", qi); g_p.addr[qi] = *m; break;
    case W_CALL:   peer_log("CALL%u", qi); set_fd(&g_p.call[qi], m); break;
    case W_ERR:    peer_log("ERR%u", qi); set_fd(&g_p.err[qi], m); break;
    case W_KICK:
        peer_log("KICK%u", qi);
        set_fd(&g_p.kick[qi], m);
        g_p.running[qi] = true;
        break;
    case W_GET_BASE:
        peer_log(val ? "STOP%u:%u" : "STOP%u", qi, val);
        g_p.running[qi] = false;
        m->u32[1] = 7;
        break;
    }
}

static void peer_message(struct wire *m)
{
    unsigned i;

    switch (m->request) {
    case W_GET_FEATURES: peer_log("GETF"); m->u64[0] = g_p.features; m->size = 8; break;
    case W_GET_PROTOCOL: peer_log("GETP"); m->u64[0] = g_p.protocol; m->size = 8; break;
    case W_QUEUE_NUM:    peer_log("QNUM"); m->u64[0] = g_p.queues;   m->size = 8; break;
    case W_SET_OWNER:    peer_log("OWNER"); break;
    case W_SET_FEATURES: peer_log("FEAT"); g_p.set_features = m->u64[0]; break;
    case W_SET_PROTOCOL: peer_log("SETP"); g_p.set_protocol = m->u64[0]; break;
    case W_GET_CONFIG:
        peer_log("CFG:%u:%u:%u", m->u32[0], m->u32[1], m->size);
        memcpy(m->b + 12, g_p.config, sizeof(g_p.config));
        break;
    case W_SET_MEM_TABLE:
        peer_log("MEM:%u/%u", m->u32[0], m->nr_fds);
        g_p.mem = *m;
        for (i = 0; i < m->nr_fds; i++) {
            struct stat st;

            if (fstat(m->fds[i], &st) == 0)
                g_p.mem_ino[i] = st.st_ino;
            close(m->fds[i]);
        }
        break;
    default:
        peer_ring_message(m);
        break;
    }
}

static bool is_get(uint32_t req)
{
    return req == W_GET_FEATURES || req == W_GET_PROTOCOL || req == W_QUEUE_NUM ||
           req == W_GET_CONFIG || req == W_GET_BASE;
}

static bool peer_reply(struct wire *m, bool acked)
{
    bool bad = g_p.bad && m->request == g_p.bad_request;
    unsigned i;

    if (bad && g_p.bad == CLOSE)
        return false;
    if (!is_get(m->request)) {
        if (!acked)
            return true;
        m->size = 8;
        m->u64[0] = bad && g_p.bad == REFUSE;
    }
    m->flags = W_VERSION | W_REPLY;
    m->nr_fds = 0;
    if (bad && g_p.bad == WRONG_REQUEST)
        m->request++;
    if (bad && g_p.bad == NO_REPLY_FLAG)
        m->flags &= ~W_REPLY;
    if (bad && g_p.bad == WRONG_SIZE)
        m->size -= 4;
    if (bad && g_p.bad == WRONG_VERSION)
        m->flags ^= 3;
    if (bad && g_p.bad == EMPTY)
        m->size = 0;
    if (g_p.reply_delay_ms)
        usleep(g_p.reply_delay_ms * 1000);
    if (!g_p.reply_bytewise)
        return wire_send(g_p.sock, m);
    for (i = 0; i < 12 + m->size; i++)
        if (send(g_p.sock, i < 12 ? (uint8_t *)m + i : m->b + i - 12, 1, MSG_NOSIGNAL) != 1)
            return false;
    return true;
}

static bool peer_kicked(unsigned qi)
{
    static const uint64_t one = 1;
    uint64_t n;

    if (read(g_p.kick[qi], &n, sizeof(n)) != sizeof(n))
        return true;
    g_p.pending[qi] = AVAIL_IDX(qi) != USED_IDX(qi);
    /* 看完环才计数：running 等到计数之后放进环的请求，这次 kick 不会带上 */
    __atomic_add_fetch(&g_p.kicks[qi], 1, __ATOMIC_RELEASE);
    if (!g_p.pending[qi])
        return true;
    if (g_p.on_kick == HANG_UP)
        return false;
    if (g_p.on_kick == REPORT_ERROR && write(g_p.err[qi], &one, sizeof(one)) < 0)
        exit(2);
    return true;
}

/* 请求要过 work_ms 没有消息来才做完。front end 不等它们就来停环的话，日志里 STOP
 * 会在 DONE 之前 */
static void peer_work(void)
{
    unsigned qi;

    for (qi = 0; qi < PEER_RINGS; qi++)
        if (g_p.running[qi] && g_p.pending[qi] && g_p.on_kick == DO_REQUESTS) {
            g_p.pending[qi] = false;
            peer_log("DONE%u", qi);
            __atomic_store_n(&USED_IDX(qi), AVAIL_IDX(qi), __ATOMIC_RELEASE);
        }
}

static void *peer_main(void *arg)
{
    struct pollfd p[1 + PEER_RINGS];
    bool alive = true;
    struct wire m;
    unsigned i;

    (void)arg;
    while (alive) {
        p[0] = (struct pollfd){ .fd = g_p.sock, .events = POLLIN };
        for (i = 0; i < PEER_RINGS; i++)
            p[1 + i] = (struct pollfd){ .fd = g_p.kick[i], .events = POLLIN };
        if (poll(p, 1 + PEER_RINGS, (int)g_p.work_ms) == 0) {
            peer_work();
            continue;
        }
        for (i = 0; i < PEER_RINGS && alive; i++)
            if (p[1 + i].revents)
                alive = peer_kicked(i);
        if (!alive || !p[0].revents)
            continue;
        alive = wire_recv(g_p.sock, &m);
        if (alive) {
            bool acked = m.flags & W_NEED_REPLY;

            if (!is_get(m.request) && !acked)
                g_p.unacked++;
            peer_message(&m);
            alive = peer_reply(&m, acked);
        }
    }
    close(g_p.sock);
    g_p.sock = -1;
    return NULL;
}

static bool g_peer_on;

/* 起后端线程，返回 front end 那一头 */
static int connect_peer(void)
{
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        exit(2);
    g_p.sock = sv[1];
    if (pthread_create(&g_p.thread, NULL, peer_main, NULL) != 0)
        exit(2);
    g_peer_on = true;
    return sv[0];
}

/* 被测的代码连一个路径，这里把 connect 换成 dup2 到 socketpair 的一头 */
static int g_connect_to = -1;
static char g_connect_path[128];

int connect(int fd, const struct sockaddr *sa, socklen_t len)
{
    (void)len;
    snprintf(g_connect_path, sizeof(g_connect_path), "%s", sa->sa_data);
    if (g_connect_to < 0) {
        errno = ECONNREFUSED;
        return -1;
    }
    if (dup2(g_connect_to, fd) < 0)
        exit(2);
    close(g_connect_to);
    g_connect_to = -1;
    return 0;
}

/* 关掉 front end 那一头之后调用，后端线程随连接关闭而结束 */
static void peer_join(void)
{
    unsigned i;

    pthread_join(g_p.thread, NULL);
    for (i = 0; i < PEER_RINGS; i++) {
        close(g_p.kick[i]);
        close(g_p.call[i]);
        close(g_p.err[i]);
    }
    g_peer_on = false;
}

/* 还没有连接的后端，默认答应一切。用例在 connect_peer 之前改 */
static void peer_init(uint64_t features, uint64_t protocol)
{
    unsigned i;

    memset(&g_p, 0, sizeof(g_p));
    g_p.features = features;
    g_p.protocol = protocol;
    g_p.queues = 4;
    g_p.work_ms = 30;
    for (i = 0; i < PEER_RINGS; i++)
        g_p.kick[i] = g_p.call[i] = g_p.err[i] = -1;
    g_logs[0] = 0;
    g_nr_evl = 0;
    g_nr_evl_mod = 0;
    g_notify_config = 0;
    memset(g_notify, 0, sizeof(g_notify));
    g_irqfd = -1;
}

#define CHECK_PEER(want, what)                                                \
    CHECK(!strcmp(g_p.log, (want)), "%s\n       got  \"%s\"\n       want \"%s\"", \
          what, g_p.log, want)

static inline bool readable(int fd)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };

    return poll(&p, 1, 0) == 1;
}

static void ring_signal(int fd)
{
    static const uint64_t one = 1;

    if (write(fd, &one, sizeof(one)) != sizeof(one))
        exit(2);
}

#endif /* TEST_VHOST_USER_PEER_H */
