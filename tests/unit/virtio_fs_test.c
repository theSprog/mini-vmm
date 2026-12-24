/* tests/unit/virtio_fs_test.c — VMM 自己提供的 virtio 文件系统：chain 与配置空间
 *
 * 链接真实的 fs.c、fuse_server.c、hostdir.c、virtio.c、virtqueue.c，transport 换成只
 * 计数的桩，用例直接扮演驱动。事件循环同样是桩，由 io_run() 手动驱动一轮。
 *
 * 判据取自 OASIS VirtIO 的 File System Device（队列编号、配置空间、请求的切分由驱动
 * 决定）和 used 条目 len 的含义。文件操作本身的语义由 fuse_server_test 覆盖，这里只
 * 用几种请求当载荷。
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <linux/fuse.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "io_lock.h"
#include "fs/fuse_server.h"
#include "fs/hostdir.h"
#include "io/event_loop.h"
#include "virtio/fs.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_last_err[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    if (level == 0)
        vsnprintf(g_last_err, sizeof(g_last_err), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 桩                                                                  */
/* ------------------------------------------------------------------ */

#define RAM_SIZE   0x400000u
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

static struct { int fd; evl_handler_fn fn; void *opaque; } g_evl[VIRTIO_MAX_QUEUES];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)loop; (void)events;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

/* 没有队列交给进程外处理，不该有人来改 kick 的事件 */
int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    abort();
}

/* 事件循环的一轮：每个就绪的 fd 回调一次。返回回调的次数 */
static unsigned io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++) {
        struct pollfd p = { .fd = g_evl[i].fd, .events = POLLIN };

        if (poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, POLLIN);
            n++;
        }
    }
    return n;
}

static unsigned g_notify[VIRTIO_MAX_QUEUES];
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; }
static bool t_dma(struct virtio_dev *vd) { (void)vd; return true; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .dma_enabled = t_dma, .reset = t_reset,
};

/* ------------------------------------------------------------------ */
/* 驱动视角                                                            */
/* ------------------------------------------------------------------ */

#define QSZ          VIRTIO_FS_QUEUE_SIZE
#define RING(qi, p)  (0x4000u * (3 * (qi) + (p)))    /* 描述符表正好占 16 KiB */
#define NQ           3u
#define BUF          0x40000u
#define HDR          40u
#define REPLY        16u
#define NEEDS_RESET  0x40

static struct vmm_vm    g_vm;
static struct virtio_fs g_f;
static char             g_tmp[32];
static uint32_t         g_buf;             /* 下一个 buffer 的 GPA */
static unsigned         g_desc;            /* 下一个空闲描述符 */

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }
static uint32_t used_len(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * i + 1];
}

static void device(unsigned vcpus)
{
    memset(&g_f, 0, sizeof(g_f));
    g_nr_evl = 0;
    if (virtio_fs_set_tag(&g_f.cfg, "share", "fs") != VMM_OK ||
        virtio_fs_init(&g_f, "fs", g_tmp, vcpus) != VMM_OK)
        exit(2);
    g_f.vd.transport = &t_ops;
    g_f.vd.mem.map = map;
    if (virtio_init(&g_f.vd, &g_vm, NULL) != VMM_OK)
        exit(2);
}

static void start(void)
{
    struct virtio_dev *vd = &g_f.vd;
    unsigned i, p;

    virtio_set_status(vd, 0);
    while (io_run())
        ;
    memset(g_ram, 0, BUF);
    memset(g_ram + BUF, 0xCC, RAM_SIZE - BUF);
    memset(g_notify, 0, sizeof(g_notify));
    g_buf = BUF;
    g_desc = 0;
    virtio_set_status(vd, 3);
    virtio_set_driver_features(vd, 1, 1u << (VIRTIO_F_VERSION_1 - 32));
    virtio_set_status(vd, 0xB);
    for (i = 0; i < NQ; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, RING(i, p));
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
    CHECK_U64(vd->status, 0xF, "DRIVER_OK");
}

/* 在队列 qi 上放一条 chain，返回请求部分和回复部分的地址。spec 是逐段的长度：
 * "o40 o4 i16 i100" 里 o 是设备可读，i 是设备可写。同一方向的段在内存里连续，用例可
 * 以当一整块读写；两个方向之间至少留 64 字节哨兵 */
#define GAP(at) (((at) + 64 + 7) & ~7u)
struct chain { uint8_t *out, *in; uint32_t in_len; };

static struct chain post(unsigned qi, const char *spec)
{
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d;
    struct chain c = { .out = g_ram + g_buf, .in = NULL };
    uint16_t *a = avail(qi);

    a[2 + a[1] % QSZ] = (uint16_t)g_desc;
    while (*spec) {
        bool in = *spec == 'i';

        if (in && !c.in)
            c.in = g_ram + (g_buf = GAP(g_buf));
        d.len = (uint32_t)strtoul(spec + 1, (char **)&spec, 10);
        spec += strspn(spec, " ");
        d.addr = g_buf;
        d.flags = (uint16_t)((in ? 2 : 0) | (*spec ? 1 : 0));
        d.next = (uint16_t)(g_desc + 1);
        memcpy(g_ram + RING(qi, 0) + 16 * g_desc++, &d, 16);
        g_buf += d.len;
        c.in_len += in ? d.len : 0;
    }
    g_buf = GAP(g_buf);
    a[1]++;
    return c;
}

/* 请求头加参数写进请求部分 */
static void request(const struct chain *c, uint32_t op, uint64_t node, const void *arg, size_t len)
{
    struct fuse_in_header h = { .len = (uint32_t)(HDR + len), .opcode = op, .unique = 77,
                                .nodeid = node };

    memcpy(c->out, &h, HDR);
    if (len)
        memcpy(c->out + HDR, arg, len);
}

static void run(unsigned qi)
{
    virtio_kick(&g_f.vd, qi);
    while (io_run())
        ;
}

static int error_of(const struct chain *c)
{
    return ((struct fuse_out_header *)c->in)->error;
}

/* 每次启用之后都要先协商，否则其余请求一律出错。之后可以重新从头放描述符 */
static void fuse_init(void)
{
    uint32_t arg[4] = { 7, 31, 1 << 20, 0 };
    struct chain c = post(1, "o56 i16 i64");

    request(&c, FUSE_INIT, 0, arg, sizeof(arg));
    run(1);
    CHECK_U64(error_of(&c), 0, "FUSE_INIT");
}

/* 根目录的 GETATTR：不碰磁盘，用作最便宜的请求 */
static struct chain getattr(unsigned qi, const char *spec)
{
    static const uint64_t arg[2];
    struct chain c = post(qi, spec);

    request(&c, FUSE_GETATTR, 1, arg, sizeof(arg));
    return c;
}
#define GETATTR "o56 i16 i104"

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_config(void)
{
    static const struct { unsigned vcpus, queues; } t[] = {
        { 1, 2 }, { 4, 5 }, { VIRTIO_MAX_QUEUES - 1, VIRTIO_MAX_QUEUES },
        { VIRTIO_MAX_QUEUES + 9, VIRTIO_MAX_QUEUES },
    };
    struct virtio_fs_config cfg = { 0 };
    uint8_t raw[40];
    char tag[40];
    unsigned i;

    T_CASE("configuration space and queue count");
    for (i = 0; i < 4; i++) {
        memset(&g_f, 0, sizeof(g_f));
        CHECK_U64(virtio_fs_set_tag(&g_f.cfg, "share", "fs"), VMM_OK, "tag");
        CHECK_U64(virtio_fs_init(&g_f, "fs", g_tmp, t[i].vcpus), VMM_OK, "init");
        CHECK_U64(g_f.vd.device_id, 26, "device ID");
        CHECK_U64(g_f.vd.nr_queues, t[i].queues, "%u vCPUs: queues", t[i].vcpus);
        CHECK_U64(g_f.vd.config_len, 40, "config length");
        memcpy(raw, g_f.vd.config, 40);
        CHECK(!memcmp(raw, "share\0\0", 7), "tag is padded with zeros");
        CHECK_U64(*(uint32_t *)(raw + 36), t[i].queues - 1, "num_request_queues without hiprio");
        fuse_server_free(g_f.server);
    }

    T_CASE("tag length");
    memset(tag, 'x', sizeof(tag));
    tag[36] = 0;
    CHECK_U64(virtio_fs_set_tag(&cfg, tag, "fs"), VMM_OK, "36 bytes fit without a final zero");
    CHECK(!memcmp(cfg.tag, tag, 36) && cfg.num_request_queues == 0, "tag bytes");
    tag[36] = 'x';
    tag[37] = 0;
    CHECK_U64(-virtio_fs_set_tag(&cfg, tag, "fs"), -VMM_ERR_INVAL, "37 bytes");
    CHECK_U64(-virtio_fs_set_tag(&cfg, "", "fs"), -VMM_ERR_INVAL, "empty tag");

    T_CASE("directory that cannot be shared");
    g_last_err[0] = 0;
    CHECK(virtio_fs_init(&g_f, "fs", "/nonexistent", 1) != VMM_OK, "missing directory");
    CHECK(strstr(g_last_err, "/nonexistent"), "the message names it: %s", g_last_err);
}

static void case_chain(void)
{
    static const char *const cut[] = {
        "o56 i16 i104", "o40 o16 i16 i104", "o1 o39 o15 o1 i1 i15 i104", "o56 i120",
        "o7 o49 i100 i20", "o56 i16 i104 i50",
    };
    unsigned i, k, bad;
    struct stat st;

    if (stat(g_tmp, &st) != 0)
        exit(2);
    device(NQ - 1);
    for (i = 0; i < 6; i++) {
        struct chain c;

        T_CASE(cut[i]);
        start();
        fuse_init();
        c = getattr(2, cut[i]);
        run(2);
        CHECK_U64(used(2)[1], 1, "one used entry");
        CHECK_U64(used_len(2, 0), 120, "used len is the reply, not the buffer");
        CHECK_U64(((struct fuse_out_header *)c.in)->len, 120, "reply length");
        CHECK_U64(((struct fuse_out_header *)c.in)->unique, 77, "unique");
        CHECK_U64(*(uint64_t *)(c.in + 32), st.st_ino, "inode number of the shared directory");
        CHECK_U64(g_notify[2], 1, "one interrupt on the queue of the request");
        CHECK_U64(g_notify[1], 1, "only FUSE_INIT on the other queue");
        for (bad = 0, k = 120; k < c.in_len + 64; k++)
            bad += c.in[k] != 0xCC;
        CHECK_U64(bad, 0, "bytes written after the reply");
    }
}

static void case_forget(void)
{
    struct fuse_entry_out *e;
    struct chain c;
    uint64_t arg[1] = { 1 };
    unsigned before;

    T_CASE("FORGET has no reply and frees the file");
    start();
    fuse_init();
    before = hostdir_fds();
    c = post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    CHECK_U64(error_of(&c), 0, "LOOKUP");
    CHECK_U64(hostdir_fds(), before + 1, "the file keeps one fd");
    e = (void *)(c.in + REPLY);
    c = post(0, "o48");
    request(&c, FUSE_FORGET, e->nodeid, arg, sizeof(arg));
    run(0);
    CHECK_U64(used(0)[1], 1, "the chain comes back");
    CHECK_U64(used_len(0, 0), 0, "nothing written");
    CHECK_U64(hostdir_fds(), before, "fd closed");
    CHECK_U64(g_f.vd.status, 0xF, "device still running");
}

/* 没有地方写回复的 chain：设备要求复位，复位后恢复 */
static void case_broken(void)
{
    static const char *const bad[] = { "o39 i200", "i200", "o56", "o56 i15" };
    unsigned i;

    for (i = 0; i < 4; i++) {
        struct chain c;

        T_CASE(bad[i]);
        start();
        fuse_init();
        getattr(1, bad[i]);
        run(1);
        CHECK(g_f.vd.status & NEEDS_RESET, "status 0x%x", g_f.vd.status);
        CHECK_U64(used(1)[1], 1, "the chain is not returned");
        start();
        fuse_init();
        c = getattr(1, GETATTR);
        run(1);
        CHECK_U64(error_of(&c), 0, "works after a reset");
    }
}

static void case_batch(void)
{
    struct fuse_open_in open_in = { .flags = O_RDWR };
    struct { uint64_t fh, off; uint32_t size, flags; uint64_t owner; uint32_t oflags, pad; } rd;
    struct chain c;
    uint64_t node, fh;
    unsigned i;

    T_CASE("one round handles a limited number of requests");
    start();
    fuse_init();
    for (i = 0; i < 100; i++)
        getattr(1, GETATTR);
    virtio_kick(&g_f.vd, 1);
    io_run();
    CHECK_U64(used(1)[1], 1 + 32, "first round");
    CHECK_U64(g_notify[1], 1 + 32, "every request is reported when it is done");
    io_run();
    CHECK_U64(used(1)[1], 1 + 64, "the next round needs no kick");
    while (io_run())
        ;
    CHECK_U64(used(1)[1], 101, "all");

    T_CASE("large and slow requests use up the round");
    start();
    fuse_init();
    c = post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    node = *(uint64_t *)(c.in + REPLY);
    c = post(1, "o48 i16 i16");
    request(&c, FUSE_OPEN, node, &open_in, sizeof(open_in));
    run(1);
    CHECK_U64(error_of(&c), 0, "OPEN");
    fh = *(uint64_t *)(c.in + REPLY);
    rd = (typeof(rd)){ .fh = fh, .size = 1 << 20 };
    for (i = 0; i < 3; i++) {
        c = post(1, "o80 i16 i1048576");
        request(&c, FUSE_READ, node, &rd, sizeof(rd));
    }
    virtio_kick(&g_f.vd, 1);
    io_run();
    CHECK_U64(used(1)[1], 3 + 2, "17 for each 1 MiB buffer, so two in a round");
    while (io_run())
        ;
    CHECK_U64(used(1)[1], 3 + 3, "all reads");
    CHECK_U64(used_len(1, 5), REPLY + 6, "a short read reports what it wrote");
    CHECK(!memcmp(c.in + REPLY, "hello\n", 6), "data");
    {
        uint64_t arg[2] = { fh, 0 };

        c = post(1, "o56 i16");
        request(&c, FUSE_FSYNC, node, arg, sizeof(arg));
        getattr(1, GETATTR);
    }
    virtio_kick(&g_f.vd, 1);
    io_run();
    CHECK_U64(used(1)[1], 6 + 1, "FSYNC ends the round");
    CHECK_U64(error_of(&c), 0, "FSYNC");
    while (io_run())
        ;
    CHECK_U64(used(1)[1], 6 + 2, "the request after it");
}

static void case_reset(void)
{
    struct fuse_open_in open_in = { .flags = O_RDWR };
    unsigned base;
    struct chain c;

    T_CASE("reset closes what the guest left open");
    start();
    fuse_init();
    base = hostdir_fds();
    c = post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    {
        uint64_t node = *(uint64_t *)(c.in + REPLY);

        c = post(1, "o48 i16 i16");
        request(&c, FUSE_OPEN, node, &open_in, sizeof(open_in));
    }
    run(1);
    CHECK_U64(hostdir_fds(), base + 2, "node and open file");
    virtio_set_status(&g_f.vd, 0);
    CHECK_U64(hostdir_fds(), base, "after the reset");
    start();
    c = getattr(1, GETATTR);
    run(1);
    CHECK(error_of(&c) != 0, "a new session has to begin with FUSE_INIT");
}

int main(int argc, char **argv)
{
    char cmd[100];

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    io_lock_init(&g_vm);
    strcpy(g_tmp, "/tmp/virtio_fs_test.XXXXXX");
    if (!mkdtemp(g_tmp))
        return 2;
    snprintf(cmd, sizeof(cmd), "echo hello > %s/file", g_tmp);
    if (system(cmd) != 0)
        return 2;
    case_config();
    case_chain();
    case_forget();
    case_broken();
    case_batch();
    case_reset();
    fuse_server_free(g_f.server);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", g_tmp);
    if (system(cmd) != 0)
        return 2;
    return T_SUMMARY();
}
