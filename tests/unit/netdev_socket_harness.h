/* tests/unit/netdev_socket_harness.h — --netdev stream 和 dgram 的测试共用的替身：网卡一侧的前端、日志、
 * 自己的 network namespace
 *
 * 前端运行在真的事件循环线程上，被测的后端也在那里，测试的主线程扮演网线另一头的进程。所有等待都等
 * 事件本身，上限只兜它永远不来的情况。
 */
#ifndef NETDEV_SOCKET_HARNESS_H
#define NETDEV_SOCKET_HARNESS_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/netdev.h"
#include "harness.h"

/* 等不到时最多等多久。已经有断言失败之后不必再等这么久：结论不会变，坏掉的后端往往让后面的每一步都
 * 等到上限 */
#define WAIT_MS   (t_fails ? 50 : 10000)
#define FRAME_MIN 14
#define FRAME_MAX 65553         /* MTU 65535 加以太网首部和 VLAN tag */

int vmm_log_level = 3;

/* ---- 日志 ---- */

static char g_log[16384];
static size_t g_log_len;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_changed = PTHREAD_COND_INITIALIZER;   /* 日志或收到的帧多了 */

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;
    int n;

    (void)level; (void)file; (void)line;
    pthread_mutex_lock(&g_mutex);
    va_start(ap, fmt);
    n = vsnprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, fmt, ap);
    va_end(ap);
    if (n > 0 && g_log_len + (size_t)n + 1 < sizeof(g_log)) {
        g_log_len += (size_t)n;
        g_log[g_log_len++] = '\n';
        g_log[g_log_len] = '\0';
    }
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_mutex);
}

static inline struct timespec limit(void)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += WAIT_MS % 1000 * 1000000L;
    t.tv_sec += WAIT_MS / 1000 + t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    return t;
}

static inline void log_clear(void)
{
    pthread_mutex_lock(&g_mutex);
    g_log_len = 0;
    g_log[0] = '\0';
    pthread_mutex_unlock(&g_mutex);
}

/* 等日志里出现 s，然后去掉到这一行为止的内容。后面的留着：紧接着发生的事可能已经写在里面，
 * 下一次等的就是它 */
static inline void wait_log(const char *s)
{
    struct timespec t = limit();
    const char *found, *rest;

    pthread_mutex_lock(&g_mutex);
    while (!(found = strstr(g_log, s)) &&
           pthread_cond_timedwait(&g_changed, &g_mutex, &t) == 0)
        ;
    CHECK(found, "no '%s' in the log: %.300s", s, g_log);
    rest = found ? strchr(found, '\n') : NULL;
    rest = rest ? rest + 1 : g_log + g_log_len;
    g_log_len -= (size_t)(rest - g_log);
    memmove(g_log, rest, g_log_len + 1);
    pthread_mutex_unlock(&g_mutex);
}

static inline bool log_has(const char *s)
{
    bool found;

    pthread_mutex_lock(&g_mutex);
    found = strstr(g_log, s) != NULL;
    pthread_mutex_unlock(&g_mutex);
    return found;
}

/* ---- 前端 ---- */

#define MAX_FRAMES 4096

struct nic {
    struct netdev *nd;
    struct event_loop loop;
    bool     full;                  /* 没有空闲缓冲 */
    unsigned refused;               /* 因此退回了几次 */
    unsigned nr;                    /* 收到了几帧，按次序放在下面 */
    size_t   len[MAX_FRAMES];
    uint32_t tag[MAX_FRAMES];
    bool     intact[MAX_FRAMES];
    sem_t    tx_ready;
    int      barrier_fd;
    sem_t    barrier;
    bool     hold;                  /* I/O 线程走到 barrier 就停下，直到 release */
    sem_t    release;
};

static struct nic g_nic;

/* 第 tag 帧的内容：开头是编号，后面每个字节由编号和位置决定，长度错了、错位了都看得出来 */
static inline void fill_frame(uint8_t *f, size_t len, uint32_t tag)
{
    size_t i;

    memcpy(f, &tag, sizeof(tag));
    for (i = sizeof(tag); i < len; i++)
        f[i] = (uint8_t)(tag * 7 + i * 13 + (i >> 8));
}

static inline bool frame_ok(const uint8_t *f, size_t len, uint32_t tag)
{
    static __thread uint8_t want[FRAME_MAX];

    fill_frame(want, len, tag);
    return !memcmp(f, want, len);
}

static enum netdev_rx_result nic_receive(void *opaque, unsigned qi, const uint8_t *frame, size_t len)
{
    static const uint8_t no_offload[NETDEV_VNET_HDR_LEN];
    const size_t hdr = g_nic.nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    enum netdev_rx_result r = NETDEV_RX_FULL;
    unsigned i;

    (void)opaque; (void)qi;
    pthread_mutex_lock(&g_mutex);
    if (g_nic.full) {
        g_nic.refused++;
    } else if (g_nic.nr < MAX_FRAMES) {
        i = g_nic.nr++;
        g_nic.len[i] = len - hdr;
        memcpy(&g_nic.tag[i], frame + hdr, sizeof(g_nic.tag[i]));
        g_nic.intact[i] = !memcmp(frame, no_offload, hdr) &&
                          frame_ok(frame + hdr, len - hdr, g_nic.tag[i]);
        /* 收完的缓冲归后端，里面剩下什么都不算数：下一帧的网络头要重新写 */
        memset((void *)frame, 0xEE, hdr);
        r = NETDEV_RX_DONE;
    }
    pthread_cond_broadcast(&g_changed);
    pthread_mutex_unlock(&g_mutex);
    return r;
}

static void nic_tx_ready(void *opaque, unsigned qi)
{
    (void)opaque; (void)qi;
    sem_post(&g_nic.tx_ready);
}

static void nic_on_barrier(void *opaque, int fd, uint32_t events)
{
    uint64_t v;
    bool hold;

    (void)opaque; (void)events;
    if (read(fd, &v, sizeof(v)) != sizeof(v))
        return;
    hold = g_nic.hold;              /* 之后主线程可能改它 */
    sem_post(&g_nic.barrier);
    if (hold)
        sem_wait(&g_nic.release);
}

static inline void sem_wait_for(sem_t *s, const char *what)
{
    struct timespec t = limit();

    CHECK(sem_timedwait(s, &t) == 0, "%s did not come", what);
}

/* 此前写进各个 fd 的东西，I/O 线程都处理过了：epoll 按就绪的先后报告 */
static inline void nic_barrier(void)
{
    const uint64_t one = 1;

    CHECK(write(g_nic.barrier_fd, &one, sizeof(one)) == sizeof(one), "write(barrier)");
    sem_wait_for(&g_nic.barrier, "the I/O thread");
}

/* 按住 I/O 线程，这期间写进各个 fd 的东西由它一次处理，批的大小就不靠碰巧 */
static inline void nic_hold(void)
{
    g_nic.hold = true;
    nic_barrier();
}

static inline void nic_release(void)
{
    g_nic.hold = false;
    sem_post(&g_nic.release);
}

/* 两边都停住时没有事可做。关心着一个不去处理的事件，事件循环就一直空转，功能上看不出来，只是占满一个
 * CPU。这里量的是一段时间里用掉的 CPU 时间，机器忙不忙不影响它 */
static inline void nic_check_idle(void)
{
    const struct timespec window = { .tv_nsec = 100 * 1000 * 1000 };
    struct timespec a, b;
    double ms;

    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
    nanosleep(&window, NULL);
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
    ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    CHECK(ms < 20, "%.1f ms of CPU time used in 100 ms of waiting", ms);
}

/* 打开并开始运行。打不开时返回 false，什么都不留下 */
static inline bool nic_start(const char *arg, bool vnet_hdr)
{
    const struct netdev_frontend fe = {
        .receive = nic_receive, .tx_ready = nic_tx_ready, .vnet_hdr = vnet_hdr,
    };

    memset(&g_nic, 0, sizeof(g_nic));
    log_clear();
    sem_init(&g_nic.tx_ready, 0, 0);
    sem_init(&g_nic.barrier, 0, 0);
    sem_init(&g_nic.release, 0, 0);
    g_nic.barrier_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (evl_init(&g_nic.loop) != VMM_OK || netdev_parse(arg, &g_nic.nd) != VMM_OK) {
        printf("cannot set up '%s': %s\n", arg, g_log);
        exit(2);
    }
    netdev_set_frontend(g_nic.nd, &fe, NULL);
    if (netdev_open(g_nic.nd, &g_nic.loop) != VMM_OK) {
        close(g_nic.barrier_fd);
        evl_destroy(&g_nic.loop);
        free(g_nic.nd);
        return false;
    }
    if (evl_add(&g_nic.loop, g_nic.barrier_fd, EPOLLIN, nic_on_barrier, NULL) != VMM_OK ||
        evl_start(&g_nic.loop, "io") != VMM_OK)
        exit(2);
    return true;
}

static inline void nic_stop(void)
{
    evl_stop(&g_nic.loop);
    netdev_close(g_nic.nd);
    evl_destroy(&g_nic.loop);
    close(g_nic.barrier_fd);
    free(g_nic.nd);
}

static inline void nic_set_full(bool full)
{
    pthread_mutex_lock(&g_mutex);
    g_nic.full = full;
    pthread_mutex_unlock(&g_mutex);
    if (!full)
        netdev_rx_resume(g_nic.nd, 0);
}

/* 等前端第一次退回一帧 */
static inline void nic_wait_refused(void)
{
    struct timespec t = limit();

    pthread_mutex_lock(&g_mutex);
    while (!g_nic.refused && pthread_cond_timedwait(&g_changed, &g_mutex, &t) == 0)
        ;
    CHECK(g_nic.refused > 0, "the NIC never refused a frame");
    pthread_mutex_unlock(&g_mutex);
}

/* 等收到第 i 帧，它必须是这一帧 */
static inline void nic_expect(unsigned i, size_t len, uint32_t tag)
{
    struct timespec t = limit();
    bool got;

    pthread_mutex_lock(&g_mutex);
    while (!(got = g_nic.nr > i) && pthread_cond_timedwait(&g_changed, &g_mutex, &t) == 0)
        ;
    CHECK(got, "frame %u did not arrive, only %u did", i, g_nic.nr);
    if (got) {
        CHECK(g_nic.len[i] == len && g_nic.tag[i] == tag, "frame %u: %zu bytes, tag %u, expected "
              "%zu and %u", i, g_nic.len[i], g_nic.tag[i], len, tag);
        CHECK(g_nic.intact[i], "frame %u: damaged content or header", i);
    }
    pthread_mutex_unlock(&g_mutex);
}

static inline unsigned nic_received(void)
{
    unsigned n;

    pthread_mutex_lock(&g_mutex);
    n = g_nic.nr;
    pthread_mutex_unlock(&g_mutex);
    return n;
}

/* guest 发一帧。返回 netdev_send 的结果 */
static inline int nic_send(size_t len, uint32_t tag)
{
    static uint8_t frame[FRAME_MAX + 1];
    uint8_t hdr[NETDEV_VNET_HDR_LEN] = { 0 };
    struct iovec iov[2] = { { hdr, sizeof(hdr) }, { frame, len } };
    const int skip = g_nic.nd->fe.vnet_hdr ? 0 : 1;

    fill_frame(frame, len, tag);
    return netdev_send(g_nic.nd, 0, iov + skip, 2 - skip);
}

/* ---- 对面的进程 ---- */

static inline struct sockaddr_un unix_addr(const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };

    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    return a;
}

/* 有上限的等待，兜的是被测代码永远不来连、不来收 */
static inline bool ready(int fd, short what)
{
    struct pollfd p = { .fd = fd, .events = what };

    return poll(&p, 1, WAIT_MS) == 1;
}

/* ---- namespace ---- */

static inline bool write_text(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok = fd >= 0 && write(fd, s, strlen(s)) == (ssize_t)strlen(s);

    if (fd >= 0)
        close(fd);
    return ok;
}

/* 自己的 network namespace：端口不会和 host 上的程序冲突。必须在创建线程之前调用。不允许时返回
 * false，用到 IP 的用例只能跳过 */
static inline bool enter_netns(void)
{
    char map[64];
    uid_t uid = getuid();
    struct ifreq ifr = { .ifr_name = "lo" };
    int s;

    snprintf(map, sizeof(map), "0 %u 1", (unsigned)uid);
    /* root 在 chroot 里建不了 user namespace，也用不着它 */
    if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0 ? uid || unshare(CLONE_NEWNET) < 0
                                                  : !write_text("/proc/self/uid_map", map))
        return false;
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ifr.ifr_flags = IFF_UP;
    if (s < 0 || ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
        printf("cannot set lo up: %s\n", strerror(errno));
        exit(2);
    }
    close(s);
    return true;
}

#endif /* NETDEV_SOCKET_HARNESS_H */
