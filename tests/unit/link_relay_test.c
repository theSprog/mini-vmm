/* tests/unit/link_relay_test.c — 接在网卡和后端之间的坏线路（src/net/link_relay.c）
 *
 * 后端是一对 socket 的一端，每次读写一帧，和 TAP 一样。时延和各种毛病本身由 link_sim_test 验证，这里
 * 只看帧有没有经过那条线路、对方收不下的时候会不会丢、fd 有没有还回去。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/link_relay.h"
#include "net/netdev.h"
#include "harness.h"

#define HDR  NETDEV_VNET_HDR_LEN

int vmm_log_level = -1;
static char g_log[2048];        /* 只在事件循环没有运行的时候看 */

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
}

static struct event_loop g_loop;
static struct link_relay *g_relay;
static int g_nic, g_back;               /* 测试扮演网卡和后端，各拿一个 fd */

static void start(const struct link_params *p)
{
    int sv[2];

    CHECK_U64(evl_init(&g_loop), VMM_OK, "evl_init");
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0, "socketpair");
    g_back = sv[0];
    g_nic = sv[1];
    CHECK_U64(link_relay_open(&g_relay, p, "n0", &g_loop, HDR, &g_nic), VMM_OK, "open");
    CHECK(g_nic != sv[1], "the NIC still has the fd of the back end");
    CHECK_U64(evl_start(&g_loop, "io"), VMM_OK, "evl_start");
}

static void stop(void)
{
    evl_stop(&g_loop);
    g_log[0] = '\0';
    link_relay_close(g_relay);
    evl_destroy(&g_loop);
    close(g_nic);
    close(g_back);
}

static void send_frame(int fd, uint8_t n)
{
    uint8_t f[HDR + 100];

    memset(f, n, sizeof(f));
    memcpy(f + HDR + 12, "\x08\x00", 2);
    CHECK(write(fd, f, sizeof(f)) == sizeof(f), "write: %s", strerror(errno));
}

/* 上限只兜事件永远不来的情况 */
static void expect_frame(int fd, uint8_t n, const char *what)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    uint8_t f[HDR + 200];
    ssize_t len;

    CHECK(poll(&p, 1, 10000) == 1, "%s: frame %u did not come", what, n);
    len = read(fd, f, sizeof(f));
    CHECK(len == HDR + 100 && f[HDR] == n && f[HDR + 99] == n, "%s: %zd bytes of %u, want frame %u",
          what, len, f[HDR], n);
    CHECK(f[0] == 0 && f[1] == n, "%s: the header says validated, or has lost its other fields",
          what);
}

static uint64_t now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static unsigned open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    unsigned n = 0;

    while (d && readdir(d))
        n++;
    if (d)
        closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    static const struct link_params clean, late = { .delay_us = 30000 },
                                    twice = { .duplicate = LINK_PPM };
    unsigned before, i;
    uint64_t t;

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    before = open_fds();

    T_CASE("relay: frames pass in both directions, their checksums are to be verified");
    start(&clean);
    send_frame(g_nic, 7);
    expect_frame(g_back, 7, "to the back end");
    send_frame(g_back, 8);
    expect_frame(g_nic, 8, "to the NIC");
    stop();
    CHECK(strstr(g_log, "from the guest: 1 frames, 0 lost") &&
          strstr(g_log, "to the guest: 1 frames, 0 lost"), "counters: %s", g_log);

    T_CASE("relay: a delayed frame comes when its time has come, not with the next event");
    start(&late);
    for (i = 0; i < 3; i++) {
        t = now_us();
        send_frame(g_nic, (uint8_t)i);
        expect_frame(g_back, (uint8_t)i, "delayed");
        t = now_us() - t;
        CHECK(t >= 30000, "after %llu us", (unsigned long long)t);
    }
    stop();

    /* 一对 socket 装不下这么多，收的一方又先不收 */
    T_CASE("relay: frames wait for a side that is full");
    start(&clean);
    for (i = 0; i < 2000; i++) {
        struct pollfd p = { .fd = g_back, .events = POLLOUT };

        CHECK(poll(&p, 1, 10000) == 1, "the relay stopped taking frames");
        send_frame(g_back, (uint8_t)i);
    }
    for (i = 0; i < 2000; i++)
        expect_frame(g_nic, (uint8_t)i, "after waiting");
    send_frame(g_nic, 1);
    expect_frame(g_back, 1, "the other direction afterwards");
    stop();

    T_CASE("relay: faults are applied and counted, each direction on its own");
    start(&twice);
    send_frame(g_nic, 1);
    expect_frame(g_back, 1, "first copy");
    expect_frame(g_back, 1, "second copy");
    stop();
    CHECK(strstr(g_log, "from the guest: 1 frames, 0 lost, 1 duplicated") &&
          strstr(g_log, "to the guest: 0 frames"), "counters: %s", g_log);

    CHECK_U64(open_fds(), before, "open files");
    return T_SUMMARY();
}
