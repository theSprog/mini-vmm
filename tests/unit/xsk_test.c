/* tests/unit/xsk_test.c — AF_XDP 的四个环和 UMEM 里每一块的归属（src/net/xsk.c）
 *
 * 内核由测试扮演：环和 UMEM 是普通内存，sendto 和 recv 换成替身。它照 linux
 * Documentation/networking/af_xdp.rst 的约定办事，并且做内核有权做的最坏的事：归它的块随时改写内
 * 容，发完的块按任意次序归还，一次只发几帧。
 *
 * 判据是归属的定义本身：测试记着归内核的是哪些块，本进程不能把一块交出去两次，也不能碰已经交出去
 * 的；帧的内容和次序不变；块的总数守恒。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "vmm.h"
#include "net/xsk.h"
#include "harness.h"

#define CHUNK 2048u
#define MASK  (XSK_RING - 1)

int vmm_log_level = -1;
static char g_log[2048];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_log);
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_log + n, sizeof(g_log) - n, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 内核                                                                */
/* ------------------------------------------------------------------ */

struct ring_page {
    uint32_t producer, consumer, flags;
    union {
        uint64_t        addr[XSK_RING];
        struct xdp_desc desc[XSK_RING];
    };
};

static struct xsk g_x;
static struct ring_page g_fill, g_rx, g_tx, g_completion;
static uint8_t g_umem[XSK_CHUNKS * CHUNK];

/* 内核手里的块 */
static uint32_t g_empty[XSK_CHUNKS], g_sending[XSK_CHUNKS];
static unsigned g_nr_empty, g_nr_sending;
static bool     g_owned[XSK_CHUNKS];
static uint32_t g_rx_tag, g_tx_tag;     /* 下一帧的编号 */
static uint32_t g_want_rx, g_want_tx;   /* 另一头等着的编号 */
static unsigned g_budget;               /* 一次 sendto 发几帧 */
static bool     g_stuck;                /* 发送缓冲满了，一帧也发不出去 */
static int      g_sendto_errno;         /* 不为 0 时一律这样失败 */
static unsigned g_sendtos, g_recvs;

static void fill_frame(uint8_t *p, size_t len, uint32_t tag)
{
    size_t i;

    for (i = 0; i < len; i++)
        p[i] = (uint8_t)(tag * 31 + i * 7 + (i >> 8));
}

static bool frame_ok(const uint8_t *p, size_t len, uint32_t tag)
{
    static uint8_t want[CHUNK];

    fill_frame(want, len, tag);
    return !memcmp(p, want, len);
}

/* 帧长由编号决定，两头都算得出 */
static uint32_t len_of(uint32_t tag)
{
    return 14 + tag * 977 % (xsk_frame_max(CHUNK) - 13);
}

/* 一块到了内核手里，从此它可以随便改写 */
static void kernel_takes(uint32_t c, const char *ring)
{
    CHECK(c < XSK_CHUNKS && !g_owned[c], "chunk %u given to the kernel twice, now on the %s ring",
          c, ring);
    g_owned[c] = true;
}

static void kernel_fill(void)
{
    uint32_t c;

    CHECK(g_fill.producer - g_fill.consumer <= XSK_RING, "the fill ring overflows");
    while (g_fill.consumer != g_fill.producer) {
        c = (uint32_t)(g_fill.addr[g_fill.consumer++ & MASK] / CHUNK);
        kernel_takes(c, "fill");
        memset(g_umem + c * CHUNK, 0xEE, CHUNK);
        g_empty[g_nr_empty++] = c;
    }
}

/* 收到一帧。没有空块时丢掉，和内核一样 */
static bool kernel_receive(void)
{
    const uint32_t len = len_of(g_rx_tag), off = 256 + XSK_HEADROOM;
    unsigned i;
    uint32_t c;

    kernel_fill();
    if (!g_nr_empty)
        return false;
    i = (unsigned)random() % g_nr_empty;
    c = g_empty[i];
    g_empty[i] = g_empty[--g_nr_empty];
    CHECK(g_rx.producer - g_rx.consumer < XSK_RING, "the rx ring overflows");
    fill_frame(g_umem + c * CHUNK + off, len, g_rx_tag++);
    g_owned[c] = false;
    g_rx.desc[g_rx.producer++ & MASK] = (struct xdp_desc){ .addr = c * CHUNK + off, .len = len };
    return true;
}

/* 归还 n 个发完的块，次序任意 */
static void kernel_complete(unsigned n)
{
    unsigned i;
    uint32_t c;

    while (n-- && g_nr_sending) {
        i = (unsigned)random() % g_nr_sending;
        c = g_sending[i];
        g_sending[i] = g_sending[--g_nr_sending];
        CHECK(g_completion.producer - g_completion.consumer < XSK_RING,
              "the completion ring overflows");
        memset(g_umem + c * CHUNK, 0xDD, CHUNK);
        g_owned[c] = false;
        g_completion.addr[g_completion.producer++ & MASK] = c * CHUNK;
    }
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *sa,
               socklen_t salen)
{
    unsigned left = g_budget;
    struct xdp_desc d;
    uint32_t c;

    (void)fd; (void)buf; (void)sa; (void)salen;
    CHECK(!len && (flags & MSG_DONTWAIT), "sendto only wakes the kernel up");
    g_sendtos++;
    if (g_sendto_errno) {
        errno = g_sendto_errno;
        return -1;
    }
    while (!g_stuck && left && g_tx.consumer != g_tx.producer) {
        d = g_tx.desc[g_tx.consumer++ & MASK];
        c = (uint32_t)(d.addr / CHUNK);
        kernel_takes(c, "tx");
        CHECK(d.addr % CHUNK + d.len <= CHUNK && !d.options, "bad tx descriptor");
        CHECK(d.len == len_of(g_want_tx) && frame_ok(g_umem + d.addr, d.len, g_want_tx),
              "frame %u left the guest damaged or out of order", g_want_tx);
        g_want_tx++;
        g_sending[g_nr_sending++] = c;
        left--;
    }
    if (g_tx.consumer == g_tx.producer)
        return 0;
    errno = EAGAIN;
    return -1;
}

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
    (void)fd; (void)buf; (void)len; (void)flags;
    g_recvs++;
    return 0;
}

static struct xsk_ring ring_at(struct ring_page *p)
{
    memset(p, 0, sizeof(*p));
    return (struct xsk_ring){ &p->producer, &p->consumer, &p->flags, p->addr, NULL, 0 };
}

static void start(void)
{
    memset(&g_x, 0, sizeof(g_x));
    memset(g_owned, 0, sizeof(g_owned));
    g_nr_empty = g_nr_sending = 0;
    g_rx_tag = g_tx_tag = g_want_rx = g_want_tx = 0;
    g_budget = 32;
    g_stuck = false;
    g_sendto_errno = 0;
    g_sendtos = g_recvs = 0;
    g_log[0] = '\0';
    g_x.who = "xsk";
    g_x.fd = -1;
    g_x.umem = g_umem;
    g_x.chunk = CHUNK;
    g_x.fill = ring_at(&g_fill);
    g_x.rx = ring_at(&g_rx);
    g_x.tx = ring_at(&g_tx);
    g_x.completion = ring_at(&g_completion);
    /* 复制模式下 tx 环总是要叫，fill 环从来不用 */
    g_tx.flags = XDP_RING_NEED_WAKEUP;
    /* 索引是 32 位的，会绕回 0。从快要绕回的地方开始，每个用例都会经过 */
    g_fill.producer = g_fill.consumer = g_rx.producer = g_rx.consumer = -100u;
    g_tx.producer = g_tx.consumer = g_completion.producer = g_completion.consumer = -100u;
    xsk_start(&g_x);
}

/* ------------------------------------------------------------------ */
/* 本进程一侧                                                          */
/* ------------------------------------------------------------------ */

static uint8_t *g_held;                 /* 上一次收到的帧，下一次 xsk_recv 之前必须原样 */
static uint32_t g_held_tag;

static bool recv_one(void)
{
    ssize_t n;

    if (g_held)
        CHECK(frame_ok(g_held, len_of(g_held_tag), g_held_tag),
              "frame %u changed while this process still had it", g_held_tag);
    g_held = NULL;
    n = xsk_recv(&g_x, &g_held);
    if (n < 0) {
        CHECK(errno == EAGAIN, "xsk_recv: %s", strerror(errno));
        g_held = NULL;
        return false;
    }
    g_held_tag = g_want_rx++;
    CHECK(n == (ssize_t)len_of(g_held_tag) && frame_ok(g_held, (size_t)n, g_held_tag),
          "frame %u arrived damaged or out of order", g_held_tag);
    memset(g_held - XSK_HEADROOM, 0, XSK_HEADROOM);
    return true;
}

static ssize_t send_one(void)
{
    uint8_t frame[CHUNK], hdr[12];
    const uint32_t len = len_of(g_tx_tag), cut = len / 3;
    /* 网络头跨着两段，帧又从第二段的中间开始 */
    const struct iovec iov[] = { { hdr, 5 }, { frame, 7 + cut }, { frame + 7 + cut, len - cut } };
    ssize_t n;

    fill_frame(frame + 7, len, g_tx_tag);
    n = xsk_send(&g_x, 12, iov, 3);
    CHECK(n == (ssize_t)len || (n < 0 && errno == EAGAIN), "xsk_send: %zd, %s", n, strerror(errno));
    g_tx_tag += n >= 0;
    return n;
}

static void case_random(void)
{
    unsigned step, burst, full = 0, dropped = 0;

    T_CASE("random traffic in both directions: every chunk has one owner, frames stay intact and "
           "in order");
    start();
    g_held = NULL;
    for (step = 0; step < 40000 && !t_fails; step++) {
        /* 每隔一段时间换一边占上风，两个方向都会走到用光和空闲 */
        const bool flood = step / 4000 % 2;

        burst = 1 + (unsigned)random() % 40;
        g_budget = 1 + (unsigned)random() % 40;
        switch (random() % 5) {
        case 0:
            while (burst--)
                dropped += !kernel_receive();
            break;
        case 1:
            for (burst = flood ? burst / 8 : burst; burst; burst--)
                recv_one();
            break;
        case 2:
            while (burst--)
                full += send_one() < 0;
            break;
        case 3:
            g_stuck = flood && random() % 4;
            CHECK_U64(xsk_kick(&g_x), g_tx.consumer != g_tx.producer ? EAGAIN : 0, "kick");
            break;
        default:
            kernel_complete(flood ? burst / 8 : burst);
        }
    }
    CHECK(full > 0 && dropped > 0, "%u sends without a chunk, %u frames without one: not tested",
          full, dropped);

    /* 全部停下来之后，块一个不少 */
    g_stuck = false;
    CHECK_U64(xsk_kick(&g_x), 0, "the last kick");
    kernel_complete(XSK_RING);
    while (recv_one())
        ;
    CHECK_U64(g_want_rx, g_rx_tag, "frames received");
    CHECK_U64(g_want_tx, g_tx_tag, "frames sent");
    kernel_fill();
    CHECK_U64(g_nr_empty, XSK_RING, "chunks for receiving");
    for (burst = 0; send_one() >= 0; burst++)
        ;
    CHECK_U64(burst, XSK_RING, "chunks for sending");
    CHECK(!g_log[0], "complaint: %s", g_log);
}

static void case_directions(void)
{
    unsigned n;

    T_CASE("a direction that has run out of chunks does not take those of the other");
    start();
    g_held = NULL;
    for (n = 0; kernel_receive(); n++)
        ;
    CHECK_U64(n, XSK_RING, "frames received before the kernel ran out of chunks");
    for (n = 0; send_one() >= 0; n++)
        ;
    CHECK_U64(n, XSK_RING, "frames sent before this process ran out of chunks");
    CHECK_U64(g_sendtos, 0, "system calls to queue frames");
    CHECK(recv_one() && recv_one() && kernel_receive(), "receiving goes on");
}

static void case_wakeup(void)
{
    T_CASE("system calls: one for many frames, none while the kernel looks by itself");
    start();
    g_held = NULL;
    while (g_tx_tag < 100)
        send_one();
    g_budget = 40;
    CHECK_U64(xsk_kick(&g_x), 0, "kick");
    CHECK_U64(g_want_tx, 100, "frames sent");
    CHECK_U64(g_sendtos, 3, "calls for 100 frames, 40 at a time");
    CHECK_U64(xsk_kick(&g_x), 0, "kick with nothing to send");
    CHECK_U64(g_sendtos, 3, "calls with nothing to send");

    send_one();
    g_tx.flags = 0;
    CHECK_U64(xsk_kick(&g_x), 0, "kick while the NIC polls the ring");
    CHECK_U64(g_sendtos, 3, "calls while the NIC polls the ring");
    g_tx.flags = XDP_RING_NEED_WAKEUP;
    g_stuck = true;
    CHECK_U64(xsk_kick(&g_x), EAGAIN, "kick without progress");
    CHECK_U64(g_sendtos, 4, "calls without progress");
    g_sendto_errno = ENETDOWN;
    CHECK_U64(xsk_kick(&g_x), ENETDOWN, "kick on an interface that is down");
    g_sendto_errno = ENXIO;
    CHECK_U64(xsk_kick(&g_x), ENXIO, "kick on an interface that is gone");

    recv_one();
    CHECK_U64(g_recvs, 0, "calls for the fill ring that nobody asked for");
    g_fill.flags = XDP_RING_NEED_WAKEUP;
    recv_one();
    CHECK_U64(g_recvs, 1, "calls for a NIC that ran out of chunks");
}

static void case_limits(void)
{
    static uint8_t big[4096];
    struct iovec iov = { big, xsk_frame_max(CHUNK) + 1 };

    T_CASE("frames that do not fit a chunk are refused, chunks fit the MTU");
    start();
    CHECK(xsk_send(&g_x, 0, &iov, 1) < 0 && errno == EMSGSIZE, "a frame one byte too long");
    CHECK(xsk_send(&g_x, 1, &iov, 1) == (ssize_t)xsk_frame_max(CHUNK), "the longest frame");
    iov.iov_len = 12;
    CHECK(xsk_send(&g_x, 12, &iov, 1) < 0 && errno == EMSGSIZE, "a frame with a header only");
    CHECK_U64(g_tx.producer - g_tx.consumer, 1, "frames queued");

    CHECK_U64(xsk_chunk_size(1500), 2048, "MTU 1500");
    CHECK_U64(xsk_chunk_size(2048 - 256 - XSK_HEADROOM - 18), 2048, "the largest for 2048");
    CHECK_U64(xsk_chunk_size(2048 - 256 - XSK_HEADROOM - 17), 4096, "one more");
    CHECK_U64(xsk_chunk_size(4096 - 256 - XSK_HEADROOM - 17), 0, "too large for any chunk");
}

static void case_bad_return(void)
{
    uint8_t *frame;

    T_CASE("a chunk the kernel does not have is not taken from it");
    start();
    /* 第一帧用掉 XSK_RING 这一块，它还在内核手里 */
    CHECK_U64(send_one(), len_of(0), "send");
    g_completion.addr[g_completion.producer++ & MASK] = (XSK_RING + 7) * CHUNK;     /* 从没发过 */
    CHECK_U64(send_one(), len_of(1), "send after the bad return");
    CHECK_U64(g_x.nr_tx_free, XSK_RING - 2, "free chunks");
    CHECK(strstr(g_log, "completion ring"), "complaint: %s", g_log);

    g_log[0] = '\0';
    g_x.complained = false;
    g_rx.desc[g_rx.producer++ & MASK] = (struct xdp_desc){ .addr = 5 * CHUNK + 320, .len = 60 };
    g_rx.desc[g_rx.producer++ & MASK] =
        (struct xdp_desc){ .addr = XSK_RING * CHUNK + 320, .len = 60 };
    g_rx.desc[g_rx.producer++ & MASK] = (struct xdp_desc){ .addr = 1ull << 40, .len = 60 };
    g_rx.desc[g_rx.producer++ & MASK] = (struct xdp_desc){ .addr = 6 * CHUNK + 320, .len = 61 };
    CHECK_U64(xsk_recv(&g_x, &frame), 60, "a frame in chunk 5");
    CHECK_U64(xsk_recv(&g_x, &frame), 61, "the next good one");
    CHECK(frame == g_umem + 6 * CHUNK + 320, "its place");
    CHECK(strstr(g_log, "UMEM address"), "complaint: %s", g_log);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    srandom(1);
    case_random();
    case_directions();
    case_wakeup();
    case_limits();
    case_bad_return();
    return t_finish();
}
