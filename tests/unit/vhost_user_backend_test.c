/* tests/unit/vhost_user_backend_test.c — 作为 vhost-user 后端的 virtio 磁盘
 *
 * 链接真实的 vhost/user_backend.c、user_msg.c、virtio 层和 blk.c、blockdev.c。用例
 * 扮演另一个进程里的 VMM：在 socketpair 的一头发原始字节（vhost_user_wire.h），自己
 * 往共享内存里摆环和请求。事件循环是桩，每发一条消息就手动跑一轮，全程单线程。
 *
 * GPA、front end 的地址、文件偏移三者刻意互不相同，任何一处换算用错了都会读到别的
 * 内容：低的一段 GPA 0 在文件的后半，高的一段在文件开头，front end 的地址是一个
 * 本进程里没有映射的数。
 *
 * 判据来源：
 *   - QEMU docs/interop/vhost-user.rst：Ring states（KICK 启动、GET_VRING_BASE 停
 *     下、SET_VRING_ENABLE 单独控制；没确认 PROTOCOL_FEATURES 时启动即启用；停用的环
 *     不处理请求）、REPLY_ACK、GET_CONFIG 出错时回空的 payload、GET_VRING_BASE 返回
 *     下一个要取的 avail 下标。
 *   - OASIS VirtIO 1.3 第 2.7、5.2 节：环的布局、读写请求。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "block/blockdev.h"
#include "io/event_loop.h"
#include "vhost/user_backend.h"
#include "virtio/blk.h"
#include "vhost_user_wire.h"
#include "harness.h"

#define F(b) (1ULL << (b))

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

#define CHECK_SAID(what)                                                      \
    CHECK(strstr(g_last_log, (what)), "log says \"%s\", it is \"%s\"", what, g_last_log)

/* ------------------------------------------------------------------ */
/* 事件循环                                                            */
/* ------------------------------------------------------------------ */

static struct { int fd; uint32_t events; evl_handler_fn fn; void *opaque; } g_evl[64];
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

static unsigned evl_find(int fd)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        if (g_evl[i].fd == fd)
            return i;
    printf("fd %d is not registered\n", fd);
    exit(2);
}

int evl_del(struct event_loop *loop, int fd)
{
    (void)loop;
    g_evl[evl_find(fd)].fd = -1;
    return VMM_OK;
}

int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop;
    g_evl[evl_find(fd)].events = events;
    return VMM_OK;
}

/* 派发到没有就绪的为止。回调会登记和注销 fd，所以一次只派发一个 */
static void io_run(void)
{
    unsigned i, rounds;

    for (rounds = 0; rounds < 1000; rounds++) {
        for (i = 0; i < g_nr_evl; i++) {
            struct pollfd p = { .fd = g_evl[i].fd, .events = (short)g_evl[i].events };

            /* events 为 0 时 epoll 仍然报 HUP，这里的 eventfd 不会有 */
            if (p.fd >= 0 && p.events && poll(&p, 1, 0) == 1) {
                g_evl[i].fn(g_evl[i].opaque, p.fd, (uint32_t)p.revents);
                break;
            }
        }
        if (i == g_nr_evl)
            return;
    }
    CHECK(false, "the event loop spins");
}

/* ------------------------------------------------------------------ */
/* front end                                                           */
/* ------------------------------------------------------------------ */

#define LOW_SIZE   0x40000u
#define HIGH_SIZE  0x20000u
#define HIGH_GPA   0x100000000ull
#define LOW_USER   0x700000000000ull
#define HIGH_USER  0x500000000000ull
#define LOW_OFF    HIGH_SIZE        /* 文件偏移 */
#define QUEUES     2
#define QSZ        16
#define SECTORS    256u

static int       g_ram_fd, g_ram_fd2;   /* 两个描述符指向同一个文件 */
static uint8_t  *g_ram;
static char      g_img[64] = "/tmp/vhost_user_backend_test.XXXXXX";
static int       g_img_fd;
static struct blockdev           g_bd;
static struct virtio_blk         g_disk;
static struct vhost_user_backend g_be;
static int       g_sock;                /* front end 这一头 */
static struct wire g_re;                /* 最近一次回复 */
static int       g_kick[QUEUES], g_call[QUEUES], g_err[QUEUES];
static uint16_t  g_avail[QUEUES];

static uint8_t *gpa(uint64_t a)
{
    return a >= HIGH_GPA ? g_ram + (a - HIGH_GPA) : g_ram + LOW_OFF + a;
}

/* 环 0 在低的一段，环 1 在高的一段 */
static uint64_t ring_gpa(unsigned qi, unsigned part)
{
    return (qi ? HIGH_GPA : 0x8000u) + 0x1000u * part;
}

static uint64_t ring_user(unsigned qi, unsigned part)
{
    uint64_t a = ring_gpa(qi, part);

    return a >= HIGH_GPA ? a - HIGH_GPA + HIGH_USER : a + LOW_USER;
}

static uint16_t used_idx(unsigned qi) { return ((uint16_t *)gpa(ring_gpa(qi, 2)))[1]; }

static void send_msg(struct wire *m, uint32_t flags)
{
    m->flags = W_VERSION | flags;
    if (!wire_send(g_sock, m))
        printf("cannot send request %u\n", m->request);
    io_run();
}

/* 有回复时读进 g_re */
static bool reply(void)
{
    struct pollfd p = { .fd = g_sock, .events = POLLIN };

    memset(&g_re, 0, sizeof(g_re));
    return poll(&p, 1, 0) == 1 && wire_recv(g_sock, &g_re);
}

static uint64_t get(uint32_t req)
{
    struct wire m = { .request = req };

    send_msg(&m, 0);
    CHECK(reply() && g_re.request == req && g_re.flags == (W_VERSION | W_REPLY) &&
          g_re.size == 8, "request %u: reply %u flags 0x%x size %u", req, g_re.request,
          g_re.flags, g_re.size);
    return g_re.u64[0];
}

/* 发一条 NEED_REPLY 的消息，返回应答里的值；没有应答返回 -1 */
static uint64_t ask(struct wire *m)
{
    uint32_t req = m->request;

    g_last_log[0] = 0;
    send_msg(m, W_NEED_REPLY);
    if (!reply())
        return ~0ull;
    CHECK(g_re.request == req && g_re.flags == (W_VERSION | W_REPLY) && g_re.size == 8,
          "request %u: reply %u flags 0x%x size %u", req, g_re.request, g_re.flags, g_re.size);
    return g_re.u64[0];
}

static uint64_t set_u64(uint32_t req, uint64_t v)
{
    struct wire m = { .request = req, .size = 8, .u64 = { v } };

    return ask(&m);
}

static uint64_t set_state(uint32_t req, unsigned qi, uint32_t num)
{
    struct wire m = { .request = req, .size = 8, .u32 = { qi, num } };

    return ask(&m);
}

static uint64_t set_fd(uint32_t req, unsigned qi, int fd)
{
    struct wire m = { .request = req, .size = 8, .u64 = { qi | (fd < 0 ? W_NOFD : 0) },
                      .fds = { fd }, .nr_fds = fd >= 0 };

    return ask(&m);
}

static uint64_t set_addr(unsigned qi, uint64_t desc, uint64_t used, uint64_t avail)
{
    struct wire m = { .request = W_ADDR, .size = 40, .u32 = { qi } };

    m.u64[1] = desc;
    m.u64[2] = used;
    m.u64[3] = avail;
    return ask(&m);
}

static struct wire mem_table(void)
{
    struct wire m = {
        .request = W_SET_MEM_TABLE, .size = 8 + 2 * 32,
        .u64 = { 2, 0, LOW_SIZE, LOW_USER, LOW_OFF, HIGH_GPA, HIGH_SIZE, HIGH_USER, 0 },
        .fds = { g_ram_fd, g_ram_fd2 }, .nr_fds = 2,
    };

    return m;
}

/* 停掉上一个，起一个新的后端，没有协商过 */
static void backend_fresh(void)
{
    unsigned qi;
    int sv[2];

    if (g_be.vd) {
        close(g_sock);
        vhost_user_backend_close(&g_be);
        close(g_be.sock);
        for (qi = 0; qi < QUEUES; qi++)
            close(g_disk.vd.queues[qi].kick_fd);
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        exit(2);
    g_sock = sv[0];
    g_nr_evl = 0;
    memset(&g_be, 0, sizeof(g_be));
    memset(&g_disk, 0, sizeof(g_disk));
    memset(g_ram, 0, LOW_SIZE + HIGH_SIZE);
    memset(g_avail, 0, sizeof(g_avail));
    virtio_blk_init(&g_disk, "disk", &g_bd, QUEUES);
    if (vhost_user_backend_init(&g_be, &g_disk.vd, sv[1], NULL) != VMM_OK)
        exit(2);
    for (qi = 0; qi < QUEUES; qi++) {
        uint64_t n;

        while (read(g_kick[qi], &n, 8) == 8 || read(g_call[qi], &n, 8) == 8 ||
               read(g_err[qi], &n, 8) == 8)
            ;
    }
}

/* 按 front end 的次序协商，features 不含 bit 30 */
static void negotiate(uint64_t extra)
{
    struct wire m = { .request = W_SET_PROTOCOL, .size = 8,
                      .u64 = { W_P_MQ | W_P_REPLY_ACK | W_P_CONFIG } };

    send_msg(&m, 0);
    CHECK(!reply(), "SET_PROTOCOL_FEATURES has no reply");
    CHECK_U64(set_u64(W_SET_FEATURES, F(VIRTIO_F_VERSION_1) | extra), 0, "SET_FEATURES");
    m = mem_table();
    CHECK_U64(ask(&m), 0, "SET_MEM_TABLE");
}

/* 环 qi 的参数，除了 KICK 和 ENABLE */
static void ring_params(unsigned qi)
{
    unsigned p;

    for (p = 0; p < 3; p++)
        memset(gpa(ring_gpa(qi, p)), 0, 0x1000);
    g_avail[qi] = 0;
    CHECK_U64(set_state(W_NUM, qi, QSZ), 0, "NUM");
    CHECK_U64(set_state(W_BASE, qi, 0), 0, "BASE");
    CHECK_U64(set_addr(qi, ring_user(qi, 0), ring_user(qi, 2), ring_user(qi, 1)), 0, "ADDR");
    CHECK_U64(set_fd(W_CALL, qi, g_call[qi]), 0, "CALL");
    CHECK_U64(set_fd(W_ERR, qi, g_err[qi]), 0, "ERR");
}

static void ring_start(unsigned qi)
{
    ring_params(qi);
    CHECK_U64(set_state(W_ENABLE, qi, 1), 0, "ENABLE");
    CHECK_U64(set_fd(W_KICK, qi, g_kick[qi]), 0, "KICK");
}

/* 两个环都在运行 */
static void running(void)
{
    backend_fresh();
    negotiate(F(W_F_PROTOCOL));
    ring_start(0);
    ring_start(1);
}

/* 停下环 qi，返回后端报告的下标 */
static uint32_t ring_stop(unsigned qi)
{
    struct wire m = { .request = W_GET_BASE, .size = 8, .u32 = { qi, 0 } };

    send_msg(&m, 0);
    CHECK(reply() && g_re.request == W_GET_BASE && g_re.size == 8 && g_re.u32[0] == qi,
          "GET_VRING_BASE answers");
    return g_re.u32[1];
}

/* 往环 qi 放一个扇区的读（out=false）或写，数据 buffer 在 data，状态字节在它
 * 后面。不 kick */
static void post(unsigned qi, bool out, uint64_t sector, uint64_t data)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } *d =
        (void *)gpa(ring_gpa(qi, 0));
    struct virtio_blk_outhdr *h = (void *)gpa(0x20000 + qi * 64);
    uint16_t *a = (void *)gpa(ring_gpa(qi, 1));

    *h = (struct virtio_blk_outhdr){ .type = out ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN,
                                     .sector = sector };
    d[0].addr = 0x20000 + qi * 64; d[0].len = 16;  d[0].flags = 1; d[0].next = 1;
    d[1].addr = data;              d[1].len = 512; d[1].flags = out ? 1 : 3; d[1].next = 2;
    d[2].addr = data + 512;        d[2].len = 1;   d[2].flags = 2; d[2].next = 0;
    *gpa(data + 512) = 0xEE;
    a[2 + g_avail[qi] % QSZ] = 0;
    a[1] = ++g_avail[qi];
}

static void sig(int fd)
{
    static const uint64_t one = 1;

    if (write(fd, &one, 8) != 8)
        exit(2);
    io_run();
}

static uint64_t count(int fd)
{
    uint64_t n = 0;

    return read(fd, &n, 8) == 8 ? n : 0;
}

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 7 + (i >> 9) + 1); }

static bool is_sector(const uint8_t *p, uint64_t sector)
{
    unsigned i;

    for (i = 0; i < 512; i++)
        if (p[i] != pattern(sector * 512 + i))
            return false;
    return true;
}

/* 做一次读，成功是数据和状态都对 */
static bool read_ok(unsigned qi, uint64_t sector, uint64_t data)
{
    uint16_t before = used_idx(qi);

    memset(gpa(data), 0, 512);
    post(qi, false, sector, data);
    sig(g_kick[qi]);
    return used_idx(qi) == (uint16_t)(before + 1) && *gpa(data + 512) == 0 &&
           is_sector(gpa(data), sector);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void test_queries(void)
{
    struct wire m = { .request = W_GET_CONFIG, .size = 12 + 96, .u32 = { 0, 96 } };
    struct virtio_blk_config c;
    uint64_t f;
    unsigned i, junk = 0;

    T_CASE("the back end describes the device");
    backend_fresh();
    f = get(W_GET_FEATURES);
    CHECK(f & F(W_F_PROTOCOL) && f & F(VIRTIO_F_VERSION_1) && f & F(VIRTIO_BLK_F_FLUSH) &&
          f & F(VIRTIO_BLK_F_MQ), "features 0x%llx", (unsigned long long)f);
    CHECK(!(f & F(VIRTIO_F_RING_PACKED)), "split rings only");
    CHECK_U64(get(W_GET_PROTOCOL), W_P_MQ | W_P_REPLY_ACK | W_P_CONFIG, "protocol features");
    CHECK_U64(get(W_QUEUE_NUM), QUEUES, "queues");

    T_CASE("GET_CONFIG");
    memset(m.b + 12, 0xAA, 96);
    send_msg(&m, 0);
    CHECK(reply() && g_re.size == 12 + 96 && g_re.u32[1] == 96, "size %u", g_re.size);
    memcpy(&c, g_re.b + 12, 60);
    CHECK_U64(c.capacity, SECTORS, "capacity");
    CHECK_U64(c.num_queues, QUEUES, "num_queues");
    for (i = 60; i < 96; i++)
        junk |= g_re.b[12 + i];
    CHECK_U64(junk, 0, "zeros past the end of the config space");
    m = (struct wire){ .request = W_GET_CONFIG, .size = 12 + 8, .u32 = { 250, 8 } };
    send_msg(&m, 0);
    CHECK(reply() && g_re.request == W_GET_CONFIG && g_re.size == 0,
          "out of range: an empty reply");
}

static void test_io(void)
{
    uint8_t disk[512];

    T_CASE("reads and writes, rings and buffers in either region");
    running();
    CHECK(read_ok(0, 3, 0x30000), "low ring, low buffer");
    CHECK_U64(count(g_call[0]), 1, "one notification");
    CHECK(read_ok(0, 4, HIGH_GPA + 0x10000), "low ring, high buffer");
    CHECK(read_ok(1, 5, HIGH_GPA + 0x11000), "high ring, high buffer");
    CHECK(read_ok(1, 6, 0x31000), "high ring, low buffer");
    CHECK_U64(count(g_call[1]), 2, "notifications of ring 1");
    CHECK_U64(count(g_call[0]), 1, "and of ring 0");

    memset(gpa(0x32000), 0x5A, 512);
    post(0, true, 100, 0x32000);
    sig(g_kick[0]);
    CHECK_U64(*gpa(0x32000 + 512), 0, "write status");
    CHECK(pread(g_img_fd, disk, 512, 100 * 512) == 512 && !memcmp(disk, gpa(0x32000), 512),
          "the image has the data");

    T_CASE("without a call eventfd requests complete silently");
    count(g_call[0]);
    CHECK_U64(set_fd(W_CALL, 0, -1), 0, "CALL without fd");
    CHECK(read_ok(0, 9, 0x30000), "still works");
    CHECK_U64(count(g_call[0]), 0, "no notification");
}

static void test_ring_states(void)
{
    T_CASE("a ring runs when it is both started and enabled");
    backend_fresh();
    negotiate(F(W_F_PROTOCOL));
    ring_params(0);
    post(0, false, 1, 0x30000);
    CHECK_U64(set_fd(W_KICK, 0, g_kick[0]), 0, "KICK before ENABLE");
    sig(g_kick[0]);
    CHECK_U64(used_idx(0), 0, "started but disabled: nothing is processed");
    CHECK_U64(set_state(W_ENABLE, 0, 1), 0, "ENABLE");
    CHECK_U64(used_idx(0), 1, "enabled: the waiting request is done");
    CHECK(is_sector(gpa(0x30000), 1), "with the right data");

    ring_params(1);
    post(1, false, 2, 0x31000);
    CHECK_U64(set_state(W_ENABLE, 1, 1), 0, "ENABLE before KICK");
    CHECK_U64(used_idx(1), 0, "enabled but not started");
    CHECK_U64(set_fd(W_KICK, 1, g_kick[1]), 0, "KICK");
    CHECK_U64(used_idx(1), 1, "a request that was there before the start needs no kick");

    T_CASE("disabling pauses a ring, enabling resumes it");
    CHECK_U64(set_state(W_ENABLE, 0, 0), 0, "disable");
    post(0, false, 7, 0x30000);
    sig(g_kick[0]);
    CHECK_U64(used_idx(0), 1, "paused");
    CHECK(read_ok(1, 8, 0x31000), "the other ring goes on");
    CHECK_U64(set_state(W_ENABLE, 0, 1), 0, "enable");
    CHECK_U64(used_idx(0), 2, "resumed where it was");

    T_CASE("GET_VRING_BASE stops one ring and reports its position");
    post(0, false, 7, 0x30000);         /* 没有 kick，还没有取 */
    CHECK_U64(ring_stop(0), 2, "next avail index");
    sig(g_kick[0]);
    CHECK_U64(used_idx(0), 2, "stopped");
    CHECK(read_ok(1, 8, 0x31000), "the other ring goes on");
    CHECK_U64(ring_stop(1), 3, "position of ring 1");
    CHECK_U64(ring_stop(1), 0, "a stopped ring is at 0");

    T_CASE("a stopped ring starts again");
    ring_start(0);
    CHECK(read_ok(0, 11, 0x30000), "works");

    T_CASE("a front end that does not know PROTOCOL_FEATURES needs no ENABLE");
    backend_fresh();
    negotiate(0);
    ring_params(0);
    CHECK_U64(set_fd(W_KICK, 0, g_kick[0]), 0, "KICK");
    CHECK(read_ok(0, 12, 0x30000), "the ring runs");
}

static void test_features(void)
{
    uint64_t f = F(VIRTIO_F_VERSION_1) | F(W_F_PROTOCOL);

    T_CASE("SET_FEATURES");
    running();
    CHECK_U64(set_u64(W_SET_FEATURES, f), 0, "the same features while running");
    CHECK(read_ok(0, 1, 0x30000), "do not disturb the rings");
    CHECK(set_u64(W_SET_FEATURES, f | F(VIRTIO_BLK_F_FLUSH)) == 1, "others are refused");
    CHECK_SAID("features cannot change while a ring is running");
    ring_stop(0);
    ring_stop(1);
    CHECK_U64(set_u64(W_SET_FEATURES, f | F(VIRTIO_BLK_F_FLUSH)), 0, "fine once they stopped");
    CHECK(set_u64(W_SET_FEATURES, f | F(VIRTIO_BLK_F_ZONED)) == 1, "not offered");
    CHECK(set_u64(W_SET_FEATURES, F(W_F_PROTOCOL)) == 1, "no VERSION_1");
    CHECK(set_u64(W_SET_PROTOCOL, 1u << 12) == 1, "protocol feature that was not offered");
}

static void test_ring_error(void)
{
    uint16_t *a = (void *)gpa(ring_gpa(0, 1));

    T_CASE("a broken ring signals every error eventfd, a reset recovers");
    running();
    a[1] = QSZ + 1;             /* 一次多出来的比环还大 */
    sig(g_kick[0]);
    CHECK_U64(count(g_err[0]), 1, "ring 0");
    CHECK_U64(count(g_err[1]), 1, "ring 1 stops too, someone may be waiting for it");
    post(1, false, 1, 0x31000);
    sig(g_kick[1]);
    CHECK_U64(used_idx(1), 0, "nothing is processed until the reset");
    ring_stop(0);
    ring_stop(1);
    CHECK_U64(set_u64(W_SET_FEATURES, F(VIRTIO_F_VERSION_1) | F(W_F_PROTOCOL)), 0, "reset");
    ring_start(0);
    CHECK(read_ok(0, 2, 0x30000), "works again");
    CHECK_U64(count(g_err[0]), 0, "no new error");
}

static void test_bad_requests(void)
{
    struct wire m;

    T_CASE("requests that cannot be done are refused, the connection stays");
    backend_fresh();
    negotiate(F(W_F_PROTOCOL));
    CHECK(set_state(W_NUM, 0, 2048) == 1 && set_state(W_NUM, 0, 12) == 1 &&
          set_state(W_NUM, 0, 0x10010) == 1, "ring size: too large, not a power of 2, 17 bits");
    CHECK(set_state(W_NUM, QUEUES, QSZ) == 1, "ring that does not exist");
    CHECK_SAID("SET_VRING_NUM for ring 2, there are 2");
    CHECK(set_fd(W_KICK, QUEUES, g_kick[0]) == 1, "ring that does not exist, with an fd");
    CHECK(set_state(W_BASE, 0, 5) == 1, "starting in the middle");
    CHECK_SAID("starting at index 5 is not supported");
    CHECK(set_fd(W_KICK, 0, -1) == 1, "no kick eventfd");
    CHECK_SAID("polling the ring is not supported");
    CHECK(set_addr(0, LOW_USER + LOW_SIZE, LOW_USER, LOW_USER) == 1 &&
          set_addr(0, LOW_USER, LOW_USER - 1, LOW_USER) == 1 &&
          set_addr(0, LOW_USER, LOW_USER, 0x1000) == 1, "ring outside the memory table");
    m = (struct wire){ .request = W_NUM, .size = 4 };
    CHECK(ask(&m) == 1, "payload too short");
    m = (struct wire){ .request = W_SET_OWNER, .size = 8 };
    CHECK(ask(&m) == 1, "payload too long");
    m = (struct wire){ .request = 34 };
    CHECK(ask(&m) == 1, "unknown request");
    CHECK_SAID("request 34 is not supported");

    T_CASE("a ring that does not fit in its region cannot start");
    CHECK_U64(set_state(W_NUM, 0, QSZ), 0, "NUM");
    CHECK_U64(set_addr(0, LOW_USER + LOW_SIZE - 16, ring_user(0, 2), ring_user(0, 1)), 0,
              "the first descriptor fits");
    CHECK_U64(set_state(W_ENABLE, 0, 1), 0, "ENABLE");
    CHECK(set_fd(W_KICK, 0, g_kick[0]) == 1, "KICK is refused");

    T_CASE("bad memory tables are refused");
    backend_fresh();
    negotiate(F(W_F_PROTOCOL));
#define TABLE(what, change) do { m = mem_table(); change; CHECK(ask(&m) == 1, what); } while (0)
    TABLE("fewer fds than regions", m.nr_fds = 1);
    TABLE("no region", (m.u64[0] = 0, m.size = 8, m.nr_fds = 0));
    TABLE("size does not match the count", m.size = 8 + 32);
    TABLE("9 regions", m.u64[0] = 9);
    TABLE("past the end of the file", m.u64[2] = LOW_SIZE + 0x1000);
    TABLE("empty region", m.u64[2] = 0);
    TABLE("offset + size overflows", m.u64[4] = ~0ull - 0xFFF);
    TABLE("GPA + size overflows", m.u64[5] = ~0ull - 0xFFF);
#undef TABLE
    ring_start(0);
    CHECK(read_ok(0, 1, 0x30000), "the table from before is still in use");
}

static unsigned nr_mappings(void)
{
    char line[512];
    FILE *f = fopen("/proc/self/maps", "r");
    unsigned n = 0;

    while (f && fgets(line, sizeof(line), f))
        n += strstr(line, "memfd:vub") != NULL;
    if (f)
        fclose(f);
    return n;
}

static void test_mem_table(void)
{
    struct wire m = mem_table();
    unsigned base;

    T_CASE("the memory table can change while rings run");
    running();
    base = nr_mappings();
    /* 新表只剩低的一段，而且挪到别的 front end 地址；环 1 在高的一段 */
    m.u64[0] = 1;
    m.u64[3] = HIGH_USER;
    m.size = 8 + 32;
    m.nr_fds = 1;
    CHECK_U64(ask(&m), 0, "new table");
    /* 先数映射：旧映射真的没了时，下面的访问会让进程崩溃 */
    CHECK_U64(nr_mappings(), base + 1, "the old mapping is still there");
    CHECK(read_ok(1, 3, 0x31000), "and the running ring uses it");
    post(1, false, 1, HIGH_GPA + 0x10000);
    sig(g_kick[1]);
    CHECK_U64(count(g_err[1]), 1, "a buffer must be in the new one");
    CHECK_U64(nr_mappings(), base + 1, "both tables are mapped");
    ring_stop(0);
    CHECK_U64(nr_mappings(), base + 1, "as long as a ring runs");
    ring_stop(1);
    CHECK_U64(nr_mappings(), 2, "the old one is gone: the test's mapping and one region");
}

/* 映射按页取整，一段内存的大小不一定。越过段尾但还在最后一页里的访问不会触发
 * 缺页，只有长度检查挡得住 */
static void test_region_end(void)
{
    struct wire m = mem_table();
    uint64_t end = HIGH_GPA + HIGH_SIZE - 512, crossing = end - 256;

    T_CASE("a buffer must end inside its region, not inside its last page");
    running();
    m.u64[6] -= 512;
    CHECK_U64(ask(&m), 0, "the high region is 512 bytes shorter");
    CHECK(read_ok(0, 3, end - 1024), "a buffer near the end");
    post(0, false, 1, 0x30000);
    memcpy(gpa(ring_gpa(0, 0)) + 16, &crossing, 8);
    sig(g_kick[0]);
    CHECK_U64(count(g_err[0]), 1, "256 bytes past the end");
}

static void test_outside_buffers(void)
{
    static const uint64_t bad[] = { LOW_SIZE, LOW_SIZE - 256, HIGH_GPA - 512,
                                    HIGH_GPA + HIGH_SIZE, ~0ull - 100 };
    unsigned i;

    T_CASE("a buffer outside the memory table breaks the ring, not the process");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        running();
        post(0, false, 1, 0x30000);
        memcpy(gpa(ring_gpa(0, 0)) + 16, &bad[i], 8);
        sig(g_kick[0]);
        CHECK_U64(count(g_err[0]), 1, "address 0x%llx", (unsigned long long)bad[i]);
        CHECK_U64(used_idx(0), 0, "not completed");
    }
}

static void test_connection(void)
{
    struct wire m = { .request = W_SET_OWNER };

    T_CASE("replies are sent when they were negotiated");
    backend_fresh();
    CHECK(ask(&m) == ~0ull, "NEED_REPLY before REPLY_ACK is negotiated");
    CHECK_U64(get(W_QUEUE_NUM), QUEUES, "the connection is fine");
    negotiate(F(W_F_PROTOCOL));
    send_msg(&m, 0);
    CHECK(!reply(), "no reply when none was asked for");
    send_msg(&m, W_NEED_REPLY);
    CHECK(reply() && g_re.u64[0] == 0, "one when it was");

    T_CASE("a failure nobody asked about ends the connection");
    m = (struct wire){ .request = W_BASE, .size = 8, .u32 = { 0, 5 } };
    send_msg(&m, 0);
    CHECK(vhost_user_backend_wait(&g_be) == VMM_ERR_UNSUPPORTED, "with the error");

    T_CASE("a malformed header ends the connection");
    backend_fresh();
    m = (struct wire){ .request = W_SET_OWNER };
    send_msg(&m, 2);            /* 版本 3 */
    CHECK(vhost_user_backend_wait(&g_be) == VMM_ERR_INVAL, "with the error");

    T_CASE("the front end leaves");
    running();
    shutdown(g_sock, SHUT_RDWR);
    io_run();
    CHECK_U64(vhost_user_backend_wait(&g_be), VMM_OK, "a normal end");
    vhost_user_backend_close(&g_be);
    CHECK_U64(nr_mappings(), 1, "guest RAM is unmapped");
}

static void world_init(void)
{
    uint8_t img[SECTORS * 512];
    char path[64];
    unsigned i;

    g_ram_fd = memfd_create("vub", MFD_CLOEXEC);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", g_ram_fd);
    if (g_ram_fd < 0 || ftruncate(g_ram_fd, LOW_SIZE + HIGH_SIZE) != 0)
        exit(2);
    g_ram_fd2 = open(path, O_RDWR | O_CLOEXEC);
    g_ram = mmap(NULL, LOW_SIZE + HIGH_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_ram_fd, 0);
    for (i = 0; i < QUEUES; i++) {
        g_kick[i] = eventfd(0, EFD_NONBLOCK);
        g_call[i] = eventfd(0, EFD_NONBLOCK);
        g_err[i] = eventfd(0, EFD_NONBLOCK);
    }
    for (i = 0; i < sizeof(img); i++)
        img[i] = pattern(i);
    g_img_fd = mkstemp(g_img);
    if (g_ram == MAP_FAILED || g_ram_fd2 < 0 || g_img_fd < 0 ||
        write(g_img_fd, img, sizeof(img)) != (ssize_t)sizeof(img))
        exit(2);
    strcpy(g_bd.id, "disk");
    g_bd.filename = g_img;
    g_bd.arg = "test";
    if (blockdev_open(&g_bd) != VMM_OK)
        exit(2);
    unlink(g_img);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    /* 正常几秒之内结束，只兜一条消息没有得到回答 */
    T_HANG_GUARD(30);
    world_init();
    test_queries();
    test_io();
    test_ring_states();
    test_features();
    test_ring_error();
    test_bad_requests();
    test_mem_table();
    /* 这个顺序让每种越界先遇到能报告它的断言，再遇到只会崩溃的访问 */
    test_region_end();
    test_outside_buffers();
    test_connection();
    return T_SUMMARY();
}
