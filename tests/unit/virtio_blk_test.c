/* tests/unit/virtio_blk_test.c — virtio 磁盘的请求处理
 *
 * 链接真实的 blk.c、virtio.c、virtqueue.c、blockdev.c，transport 换成只计数的桩，
 * 用例直接扮演驱动。事件循环同样是桩，由 io_run() 手动驱动。
 *
 * 判据取自 OASIS VirtIO 1.3 第 5.2 节（Block Device）和第 2.7 节（描述符怎么切分
 * 由驱动决定，used 条目 len 的含义）。读写结果用另一个 fd 直接核对镜像。
 * fdatasync 和 fallocate 换成替身：前者记下执行时 used.idx 是多少，由此看出落盘
 * 先于报告完成；后者能假装 host 不支持。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "lock.h"
#include "opts.h"
#include "block/blockdev.h"
#include "io/event_loop.h"
#include "virtio/blk.h"
#include "virtio/bind.h"
#include "virtio/blk_device.h"
#include "vhost/user_blk.h"
#include "vhost/vdpa.h"
#include "harness.h"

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

/* ------------------------------------------------------------------ */
/* 桩                                                                  */
/* ------------------------------------------------------------------ */

#define RAM_SIZE   0x400000u
#define QSZ        VIRTIO_BLK_QUEUE_SIZE
static uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));

static int map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    (void)opaque;
    if (gpa > RAM_SIZE || len > RAM_SIZE - gpa)
        return -1;
    *hva = g_ram + gpa;
    return 0;
}

static struct { struct event_loop *loop; int fd; evl_handler_fn fn; void *opaque; } g_evl[64];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)events;
    g_evl[g_nr_evl].loop = loop;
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

/* 设备的 --device 胶水经 virtio/bind.h 挂到 transport 上，这里不经过 transport */
int  virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx)
{
    (void)b; (void)vd; (void)ctx;
    abort();
}
void virtio_bind_reset(struct virtio_bind *b) { (void)b; abort(); }
int  vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id,
                   const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    (void)v; (void)path; (void)device_id; (void)name; (void)vm; (void)loop;
    abort();
}
int  vhost_user_blk_open(struct vhost_user_blk *b, const char *path, unsigned nr_queues,
                         const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    (void)b; (void)path; (void)nr_queues; (void)name; (void)vm; (void)loop;
    abort();
}
/* create 会调它；transport 属性的解析由 virtio_pci_test、virtio_mmio_test 覆盖 */
int  virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                          const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    return VMM_OK;
}

static unsigned g_notify[VIRTIO_MAX_QUEUES];
static void t_notify_queue(struct virtio_dev *vd, unsigned qi) { (void)vd; g_notify[qi]++; }
static void t_notify_config(struct virtio_dev *vd) { (void)vd; }
static void t_reset(struct virtio_dev *vd) { (void)vd; }
static const struct virtio_transport_ops t_ops = {
    .notify_queue = t_notify_queue, .notify_config = t_notify_config,
    .reset = t_reset,
};

/* ------------------------------------------------------------------ */
/* 驱动视角                                                            */
/* ------------------------------------------------------------------ */

#define F(b)         (1ULL << (b))
#define F_MOST       (F(VIRTIO_BLK_F_SEG_MAX) | F(VIRTIO_BLK_F_MQ) | F(VIRTIO_BLK_F_FLUSH) | \
                      F(VIRTIO_BLK_F_DISCARD) | F(VIRTIO_BLK_F_WRITE_ZEROES))
#define RING(qi, p)  (0x1000u * (3 * (qi) + (p)))     /* 每块环一页，队列 0..7 */
#define BUF          0x20000u

static struct vmm_vm     g_vm;
static struct virtio_blk g_b;
static struct blockdev   g_bd;
static char              g_img[300], g_dir[256];
static uint32_t          g_buf;             /* 下一个 buffer 的 GPA */
static unsigned          g_desc;            /* 下一个空闲描述符 */

static uint16_t *avail(unsigned qi) { return (uint16_t *)(g_ram + RING(qi, 1)); }
static uint16_t *used(unsigned qi)  { return (uint16_t *)(g_ram + RING(qi, 2)); }
static uint32_t used_len(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + RING(qi, 2) + 4))[2 * i + 1];
}

static int      g_syncs;
static uint16_t g_used_at_sync;

int fdatasync(int fd)
{
    (void)fd;
    g_syncs++;
    g_used_at_sync = used(0)[1];
    return 0;
}

static bool g_no_fallocate;

int fallocate(int fd, int mode, off_t off, off_t len)
{
    if (g_no_fallocate) {
        errno = EOPNOTSUPP;
        return -1;
    }
    return (int)syscall(SYS_fallocate, fd, mode, off, len);
}

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 7 + (i >> 8) + 1); }

static void image_fill(size_t size)
{
    uint8_t *b = malloc(size);
    size_t i;
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0600);

    for (i = 0; i < size; i++)
        b[i] = pattern(i);
    if (fd < 0 || write(fd, b, size) != (ssize_t)size) {
        perror(g_img);
        exit(1);
    }
    close(fd);
    free(b);
}

static void image_read(uint64_t off, void *buf, size_t len)
{
    int fd = open(g_img, O_RDONLY);

    if (fd < 0 || pread(fd, buf, len, (off_t)off) != (ssize_t)len) {
        perror(g_img);
        exit(1);
    }
    close(fd);
}

/* device() 把队列分给这些循环，内容不用，只比较地址 */
static struct event_loop g_main_loop, g_threads[3];
static struct event_loop *const g_loops[3] = { &g_threads[0], &g_threads[1], &g_threads[2] };
static unsigned g_nr_loops;

/* 重新建一个设备，镜像 1 MiB（尾部多 100 字节凑不满扇区） */
#define SECTORS 2048u
static void device(bool ro, unsigned queues)
{
    unsigned i;

    for (i = 0; i < g_nr_evl; i++)
        close(g_evl[i].fd);
    g_nr_evl = 0;
    if (g_bd.fd > 0)
        close(g_bd.fd);
    image_fill(SECTORS * 512 + 100);
    memset(&g_b, 0, sizeof(g_b));
    memset(&g_bd, 0, sizeof(g_bd));
    strcpy(g_bd.id, "disk0");
    g_bd.filename = g_img;
    g_bd.read_only = ro;
    g_bd.arg = "test";
    if (blockdev_open(&g_bd) != VMM_OK)
        exit(1);
    virtio_blk_init(&g_b, "blk", &g_bd, queues);
    virtio_spread_groups(&g_b.vd, g_loops, g_nr_loops);
    g_b.vd.transport = &t_ops;
    g_b.vd.mem.map = map;
    if (virtio_init(&g_b.vd, &g_vm, &g_main_loop) != VMM_OK)
        exit(1);
}

static void start(uint64_t features)
{
    struct virtio_dev *vd = &g_b.vd;
    unsigned i, p, n = vd->nr_queues < 8 ? vd->nr_queues : 8;

    virtio_set_status(vd, 0);
    while (io_run())
        ;
    memset(g_ram, 0xCC, sizeof(g_ram));
    memset(g_ram, 0, BUF);
    memset(g_notify, 0, sizeof(g_notify));
    g_syncs = 0;
    g_buf = BUF;
    g_desc = 0;
    virtio_set_status(vd, 3);
    features |= F(VIRTIO_F_VERSION_1);
    virtio_set_driver_features(vd, 0, (uint32_t)features);
    virtio_set_driver_features(vd, 1, (uint32_t)(features >> 32));
    virtio_set_status(vd, 0xB);
    CHECK_U64(vd->status, 0xB, "features accepted");
    for (i = 0; i < n; i++) {
        for (p = 0; p < 3; p++)
            virtio_queue_set_addr(vd, i, (enum virtio_ring_part)p, false, RING(i, p));
        virtio_queue_enable(vd, i);
    }
    virtio_set_status(vd, 0xF);
    CHECK_U64(vd->status, 0xF, "DRIVER_OK");
}

/* 一条 chain。spec 是逐段的描述："o16 i512 i1" 表示 16 字节设备可读、512 和 1
 * 字节设备可写。每段的 buffer 之间留 64 字节的 0xCC 作哨兵 */
struct chain {
    unsigned head, n;
    uint8_t *p[QSZ];
    uint32_t len[QSZ];
    bool     in[QSZ];
};

static struct chain chain(const char *spec)
{
    static struct chain c;
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } d;

    c = (struct chain){ .head = g_desc };
    while (*spec) {
        c.in[c.n] = *spec == 'i';
        c.len[c.n] = (uint32_t)strtoul(spec + 1, (char **)&spec, 10);
        c.p[c.n] = g_ram + g_buf;
        spec += strspn(spec, " ");
        d.addr = g_buf;
        d.len = c.len[c.n];
        d.flags = (uint16_t)((c.in[c.n] ? 2 : 0) | (*spec ? 1 : 0));
        d.next = (uint16_t)(g_desc + 1);
        memcpy(g_ram + RING(0, 0) + 16 * g_desc++, &d, 16);
        g_buf += c.len[c.n++] + 64;
    }
    return c;
}

/* 把 len 字节依次放进（或取出）设备可读（或可写）的各段 */
static void put(struct chain *c, uint32_t at, const void *src, uint32_t len)
{
    const uint8_t *s = src;
    unsigned i;
    uint32_t k;

    for (i = 0; i < c->n; i++)
        for (k = 0; !c->in[i] && k < c->len[i]; k++, at--)
            if (at == 0 && len) {
                c->p[i][k] = *s++;
                len--;
                at++;
            }
}

static void header(struct chain *c, uint32_t type, uint64_t sector)
{
    struct virtio_blk_outhdr h = { type, 0, sector };

    put(c, 0, &h, sizeof(h));
}

static void post(unsigned qi, const struct chain *c)
{
    uint16_t *a = avail(qi);

    if (qi)             /* 描述符都写在队列 0 的表里，别的队列拷一份 */
        memcpy(g_ram + RING(qi, 0), g_ram + RING(0, 0), 4096);
    a[2 + a[1] % QSZ] = (uint16_t)c->head;
    a[1]++;
}

/* 设备可写部分的第 at 个字节 */
static uint8_t in_at(const struct chain *c, uint32_t at)
{
    unsigned i;

    for (i = 0; i < c->n; i++) {
        if (!c->in[i])
            continue;
        if (at < c->len[i])
            return c->p[i][at];
        at -= c->len[i];
    }
    return 0xEE;
}

static uint32_t in_total(const struct chain *c)
{
    uint32_t t = 0;
    unsigned i;

    for (i = 0; i < c->n; i++)
        t += c->in[i] ? c->len[i] : 0;
    return t;
}

/* 段与段之间的哨兵都还在 */
static void check_guards(const struct chain *c, const char *what)
{
    unsigned i, k, bad = 0;

    for (i = 0; i < c->n; i++)
        for (k = 0; k < 64; k++)
            bad += c->p[i][c->len[i] + k] != 0xCC;
    CHECK_U64(bad, 0, "%s: bytes written outside the buffers", what);
}

/* 提交一条并处理完，返回状态字节。同时检查所有请求共有的性质：恰好还回一条、
 * len 等于设备可写的总字节数、没有写到 buffer 之外、设备没有要求复位 */
static uint8_t submit(struct chain *c, const char *what)
{
    uint16_t before = used(0)[1];

    post(0, c);
    virtio_kick(&g_b.vd, 0);
    while (io_run())
        ;
    CHECK_U64(used(0)[1], before + 1, "%s: one used entry", what);
    CHECK_U64(used_len(0, before % QSZ), in_total(c), "%s: used len", what);
    CHECK_U64(g_b.vd.status, 0xF, "%s: device still running", what);
    check_guards(c, what);
    return in_at(c, in_total(c) - 1);
}

/* 没有数据，或者设备可写部分全是数据的简单请求 */
static uint8_t simple(const char *spec, uint32_t type, uint64_t sector, const char *what)
{
    struct chain c = chain(spec);

    header(&c, type, sector);
    return submit(&c, what);
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_config(void)
{
    const uint64_t common = F(VIRTIO_BLK_F_SEG_MAX) | F(VIRTIO_BLK_F_BLK_SIZE) |
                            F(VIRTIO_BLK_F_FLUSH) | F(VIRTIO_BLK_F_MQ);
    uint8_t raw[VIRTIO_BLK_CONFIG_LEN];
    unsigned i;

    T_CASE("features and configuration space");
    device(false, 4);
    CHECK_U64(g_b.vd.device_id, 2, "device ID");
    CHECK_U64(g_b.vd.dev_features, common | F(VIRTIO_BLK_F_DISCARD) | F(VIRTIO_BLK_F_WRITE_ZEROES),
              "writable features");
    CHECK_U64(g_b.vd.config_len, 60, "config ends after the write zeroes fields");
    /* 偏移取自第 5.2.4 节的结构体 */
    memcpy(raw, g_b.vd.config, sizeof(raw));
    CHECK_U64(*(uint64_t *)raw, SECTORS, "capacity drops the partial sector");
    CHECK_U64(*(uint32_t *)(raw + 12), 254, "seg_max leaves room for header and status");
    CHECK_U64(*(uint32_t *)(raw + 20), 512, "blk_size");
    CHECK_U64(*(uint16_t *)(raw + 34), 4, "num_queues");
    CHECK_U64(*(uint32_t *)(raw + 36), VIRTIO_BLK_MAX_DISCARD_SECTORS, "max_discard_sectors");
    CHECK_U64(*(uint32_t *)(raw + 40), VIRTIO_BLK_MAX_DISCARD_SEG, "max_discard_seg");
    CHECK_U64(*(uint32_t *)(raw + 44), g_bd.alloc_size / 512, "discard_sector_alignment");
    CHECK_U64(*(uint32_t *)(raw + 48), VIRTIO_BLK_MAX_ZEROES_SECTORS, "max_write_zeroes_sectors");
    CHECK_U64(*(uint32_t *)(raw + 52), VIRTIO_BLK_MAX_ZEROES_SEG, "max_write_zeroes_seg");
    CHECK_U64(raw[56], 1, "write_zeroes_may_unmap");
    for (i = 57; i < 60; i++)
        CHECK_U64(raw[i], 0, "padding");
    device(true, 1);
    CHECK_U64(g_b.vd.dev_features, common | F(VIRTIO_BLK_F_RO), "read-only features");
}

static void case_framing(void)
{
    static const char *const rd[] = {
        "o16 i1024 i1", "o16 i1025", "o1 o2 o13 i1 i1 i1022 i1", "o0 o16 i0 i512 i513",
        "o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 o1 i1023 i2",
    };
    static const char *const wr[] = {
        "o16 o1024 i1", "o1040 i1", "o17 o1023 i1", "o8 o520 o512 i1", "o16 o0 o1 o1023 i0 i1",
    };
    uint8_t data[1024], back[1026];
    unsigned i, k, bad;

    T_CASE("read and write: any split of header, data and status");
    device(false, 1);
    start(F_MOST);
    for (i = 0; i < 5; i++) {
        struct chain c = chain(rd[i]);

        header(&c, VIRTIO_BLK_T_IN, 3);
        CHECK_U64(submit(&c, rd[i]), VIRTIO_BLK_S_OK, "%s", rd[i]);
        for (k = bad = 0; k < 1024; k++)
            bad += in_at(&c, k) != pattern(3 * 512 + k);
        CHECK_U64(bad, 0, "%s: wrong bytes", rd[i]);
    }
    for (i = 0; i < 5; i++) {
        struct chain c = chain(wr[i]);

        for (k = 0; k < 1024; k++)
            data[k] = (uint8_t)(k * 3 + i);
        header(&c, VIRTIO_BLK_T_OUT, 10 + 4 * i);
        put(&c, 16, data, 1024);
        CHECK_U64(submit(&c, wr[i]), VIRTIO_BLK_S_OK, "%s", wr[i]);
        image_read((10 + 4 * i) * 512 - 1, back, 1026);
        CHECK(!memcmp(back + 1, data, 1024), "%s: image content", wr[i]);
        CHECK(back[0] == pattern((10 + 4 * i) * 512 - 1) &&
              back[1025] == pattern((10 + 4 * i) * 512 + 1024), "%s: neighbours", wr[i]);
    }
    CHECK_U64(simple("o16 i1", VIRTIO_BLK_T_IN, SECTORS, "empty read at the end"), 0, "empty");
}

static void case_bad_requests(void)
{
    static const struct { const char *spec; uint32_t type; uint64_t sector; uint8_t st; } t[] = {
        { "o16 i512 i1", VIRTIO_BLK_T_IN, SECTORS, VIRTIO_BLK_S_IOERR },
        { "o16 i1024 i1", VIRTIO_BLK_T_IN, SECTORS - 1, VIRTIO_BLK_S_IOERR },
        { "o16 i512 i1", VIRTIO_BLK_T_IN, ~0ull, VIRTIO_BLK_S_IOERR },
        { "o16 i512 i1", VIRTIO_BLK_T_IN, 1ull << 55, VIRTIO_BLK_S_IOERR },  /* *512 溢出 */
        { "o16 i511 i1", VIRTIO_BLK_T_IN, 0, VIRTIO_BLK_S_IOERR },
        { "o16 o512 i1", VIRTIO_BLK_T_OUT, SECTORS, VIRTIO_BLK_S_IOERR },
        { "o16 o513 i1", VIRTIO_BLK_T_OUT, 0, VIRTIO_BLK_S_IOERR },
        { "o16 i19 i1", VIRTIO_BLK_T_GET_ID, 0, VIRTIO_BLK_S_IOERR },
        { "o16 i21 i1", VIRTIO_BLK_T_GET_ID, 0, VIRTIO_BLK_S_IOERR },
        { "o16 i512 i1", 2, 0, VIRTIO_BLK_S_UNSUPP },
        { "o16 i6 i1", 10, 0, VIRTIO_BLK_S_UNSUPP },            /* GET_LIFETIME */
        { "o16 o16 i1", VIRTIO_BLK_T_SECURE_ERASE, 0, VIRTIO_BLK_S_UNSUPP },
        { "o16 o512 i1", 0x80000001u, 0, VIRTIO_BLK_S_UNSUPP },
    };
    uint8_t *before = malloc(SECTORS * 512), *after = malloc(SECTORS * 512);
    unsigned i, k, bad;

    T_CASE("invalid requests: status byte, data buffer zeroed, device keeps running");
    device(false, 1);
    start(F_MOST);
    image_read(0, before, SECTORS * 512);
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct chain c = chain(t[i].spec);

        header(&c, t[i].type, t[i].sector);
        CHECK_U64(submit(&c, t[i].spec), t[i].st, "case %u", i);
        for (k = bad = 0; k + 1 < in_total(&c); k++)
            bad += in_at(&c, k) != 0;
        CHECK_U64(bad, 0, "case %u: used len covers unwritten bytes", i);
    }
    /* 后端自己也查范围，漏过前端检查的请求状态相同，区别只在有没有打扰后端 */
    CHECK_U64(g_bd.stats.errors, 0, "refused before they reach the backend");
    image_read(0, after, SECTORS * 512);
    CHECK(!memcmp(before, after, SECTORS * 512), "the image is untouched");
    free(before);
    free(after);
}

static void case_backend_error(void)
{
    struct chain c;
    unsigned k, bad;

    T_CASE("backend read error: IOERR, data zeroed, later requests work");
    device(false, 1);
    start(F_MOST);
    if (truncate(g_img, 512 * 100 + 256))
        perror("truncate");
    c = chain("o16 i1024 i1");
    header(&c, VIRTIO_BLK_T_IN, 99);
    CHECK_U64(submit(&c, "read past the truncated end"), VIRTIO_BLK_S_IOERR, "IOERR");
    for (k = bad = 0; k < 1024; k++)
        bad += in_at(&c, k) != 0;
    CHECK_U64(bad, 0, "no half-read data behind a len that covers all of it");
    CHECK_U64(simple("o16 i512 i1", VIRTIO_BLK_T_IN, 0, "next read"), 0, "recovers");
}

static void case_get_id(void)
{
    struct chain c;
    char id[21] = { 0 };
    unsigned i;

    T_CASE("GET_ID: the drive id, NUL padded, or 20 bytes without NUL");
    device(false, 1);
    start(F_MOST);
    c = chain("o16 i7 i14");
    header(&c, VIRTIO_BLK_T_GET_ID, 0);
    CHECK_U64(submit(&c, "id"), 0, "ok");
    for (i = 0; i < 20; i++)
        id[i] = (char)in_at(&c, i);
    CHECK(!memcmp(id, "disk0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20), "\"%s\"", id);
    strcpy(g_bd.id, "a-very-long-drive-name-x");
    c = chain("o16 i20 i1");
    header(&c, VIRTIO_BLK_T_GET_ID, 0);
    CHECK_U64(submit(&c, "long id"), 0, "ok");
    for (i = 0; i < 20; i++)
        id[i] = (char)in_at(&c, i);
    CHECK(!strcmp(id, "a-very-long-drive-na"), "\"%s\"", id);
}

static void range(struct chain *c, unsigned i, uint64_t sector, uint32_t nr, uint32_t flags)
{
    struct virtio_blk_discard_write_zeroes r = { sector, nr, flags };

    put(c, 16 + 16 * i, &r, sizeof(r));
}

static void case_flush(void)
{
    struct chain c;

    T_CASE("FLUSH negotiated: only a flush request syncs");
    device(false, 1);
    start(F_MOST);
    CHECK_U64(simple("o16 o512 i1", VIRTIO_BLK_T_OUT, 0, "write"), 0, "write");
    CHECK_U64(g_syncs, 0, "a write does not sync");
    CHECK_U64(simple("o16 i1", VIRTIO_BLK_T_FLUSH, 0, "flush"), 0, "flush");
    CHECK_U64(g_syncs, 1, "a flush does");
    CHECK_U64(g_used_at_sync, 1, "before the flush is reported");

    T_CASE("FLUSH not negotiated: a write is stable when it completes");
    start(F_MOST & ~F(VIRTIO_BLK_F_FLUSH));
    CHECK_U64(simple("o16 o512 i1", VIRTIO_BLK_T_OUT, 0, "write"), 0, "write");
    CHECK_U64(g_syncs, 1, "synced");
    CHECK_U64(g_used_at_sync, 0, "before the write is reported");
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_WRITE_ZEROES, 0);
    range(&c, 0, 0, 8, 0);
    CHECK_U64(submit(&c, "write zeroes"), 0, "write zeroes");
    CHECK_U64(g_syncs, 2, "write zeroes too");
    CHECK_U64(simple("o16 i512 i1", VIRTIO_BLK_T_IN, 0, "read"), 0, "read");
    CHECK_U64(simple("o16 o512 i1", VIRTIO_BLK_T_OUT, SECTORS, "bad write"), 1, "bad write");
    CHECK_U64(g_syncs, 2, "reads and failed writes do not");
}

static void case_read_only(void)
{
    uint8_t back[512];
    struct chain c;

    T_CASE("read-only: writes fail, discard and write zeroes are unsupported");
    device(true, 1);
    start(F(VIRTIO_BLK_F_FLUSH));       /* 没接受 RO 也一样 */
    CHECK_U64(simple("o16 i512 i1", VIRTIO_BLK_T_IN, 0, "read"), 0, "read");
    CHECK_U64(simple("o16 o512 i1", VIRTIO_BLK_T_OUT, 0, "write"), 1, "write is IOERR");
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 0, 8, 0);
    CHECK_U64(submit(&c, "discard"), 2, "discard is UNSUPP");
    CHECK_U64(g_bd.stats.errors, 0, "nothing reached the backend");
    image_read(0, back, 512);
    CHECK(back[0] == pattern(0), "image unchanged");
}

/* 镜像里为 0 的字节数 */
static unsigned zero_bytes(uint64_t sector, unsigned nr)
{
    uint8_t *b = malloc(nr * 512);
    unsigned i, n = 0;

    image_read(sector * 512, b, nr * 512);
    for (i = 0; i < nr * 512; i++)
        n += b[i] == 0;
    free(b);
    return n;
}

static void case_discard(void)
{
    struct stat before, after;
    struct chain c;
    unsigned bg = zero_bytes(1024, 64);     /* pattern 里本来就有的 0 */

    T_CASE("discard: several segments, all or nothing on validation");
    device(false, 1);
    start(F_MOST);
    stat(g_img, &before);
    c = chain("o16 o20 o12 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 128, 128, 0);
    range(&c, 1, 1536, 512, 0);
    CHECK_U64(submit(&c, "two segments"), 0, "two segments");
    stat(g_img, &after);
    CHECK(after.st_blocks < before.st_blocks, "host space came back");
    CHECK_U64(zero_bytes(128, 128), 65536, "first");
    CHECK_U64(zero_bytes(1536, 512), 262144, "second");

    c = chain("o16 o32 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 1024, 64, 0);
    range(&c, 1, SECTORS - 7, 8, 0);
    CHECK_U64(submit(&c, "second past the end"), 1, "IOERR");
    CHECK_U64(zero_bytes(1024, 64), bg, "the first segment was not executed");

    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 1024, 64, VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP);
    CHECK_U64(submit(&c, "discard with unmap"), 2, "5.2.6.2: UNSUPP");
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 0, VIRTIO_BLK_MAX_DISCARD_SECTORS + 1, 0);
    CHECK_U64(submit(&c, "over the limit"), 1, "IOERR");
    CHECK_U64(simple("o16 i1", VIRTIO_BLK_T_DISCARD, 0, "no segment"), 1, "IOERR");
    CHECK_U64(simple("o16 o15 i1", VIRTIO_BLK_T_DISCARD, 0, "partial segment"), 1, "IOERR");
    CHECK_U64(simple("o16 o272 i1", VIRTIO_BLK_T_DISCARD, 0, "17 segments"), 1, "IOERR");
    CHECK_U64(zero_bytes(1024, 64), bg, "nothing executed");

    g_no_fallocate = true;
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 1024, 64, 0);
    CHECK_U64(submit(&c, "host cannot punch"), 2, "UNSUPP");
    g_no_fallocate = false;

    start(F_MOST & ~F(VIRTIO_BLK_F_DISCARD));
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_DISCARD, 0);
    range(&c, 0, 1024, 64, 0);
    CHECK_U64(submit(&c, "not negotiated"), 2, "UNSUPP");
    CHECK_U64(zero_bytes(1024, 64), bg, "nothing executed");
}

static void case_write_zeroes(void)
{
    struct chain c;
    unsigned i;

    T_CASE("write zeroes: reads back zero with and without unmap, with and without fallocate");
    for (i = 0; i < 4; i++) {
        device(false, 1);
        start(F_MOST);
        g_no_fallocate = i & 2;
        c = chain("o16 o16 i1");
        header(&c, VIRTIO_BLK_T_WRITE_ZEROES, 0);
        range(&c, 0, 3, 100, i & 1);
        CHECK_U64(submit(&c, "write zeroes"), 0, "variant %u", i);
        CHECK_U64(zero_bytes(3, 100), 51200, "variant %u", i);
        CHECK(zero_bytes(2, 1) < 10 && zero_bytes(103, 1) < 10, "neighbours kept");
    }
    g_no_fallocate = false;
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_WRITE_ZEROES, 0);
    range(&c, 0, 200, 8, 2);
    CHECK_U64(submit(&c, "unknown flag"), 2, "UNSUPP");
    c = chain("o16 o32 i1");
    header(&c, VIRTIO_BLK_T_WRITE_ZEROES, 0);
    CHECK_U64(submit(&c, "two segments"), 1, "over max_write_zeroes_seg");
    c = chain("o16 o16 i1");
    header(&c, VIRTIO_BLK_T_WRITE_ZEROES, 0);
    range(&c, 0, 0, VIRTIO_BLK_MAX_ZEROES_SECTORS + 1, 0);
    CHECK_U64(submit(&c, "too many sectors"), 1, "IOERR");
    CHECK(zero_bytes(200, 8) < 100, "nothing executed");
}

static void case_broken(void)
{
    static const char *const bad[] = { "o15 i1", "i1", "o16", "o16 i0", "o16 o512" };
    unsigned i;

    T_CASE("no room for header or status: the queue breaks, reset recovers");
    device(false, 1);
    for (i = 0; i < 5; i++) {
        struct chain c;

        start(F_MOST);
        c = chain(bad[i]);
        post(0, &c);
        virtio_kick(&g_b.vd, 0);
        while (io_run())
            ;
        CHECK(g_b.vd.status & VIRTIO_CONFIG_S_NEEDS_RESET, "%s: NEEDS_RESET", bad[i]);
        CHECK_U64(used(0)[1], 0, "%s: nothing returned", bad[i]);
        check_guards(&c, bad[i]);
    }
    start(F_MOST);
    CHECK_U64(simple("o16 i512 i1", VIRTIO_BLK_T_IN, 0, "after reset"), 0, "recovers");
}

static void case_batch(void)
{
    struct chain c;
    unsigned i;

    T_CASE("batching: 16 small requests, fewer large ones, a flush ends the batch");
    device(false, 1);
    start(F_MOST);
    for (i = 0; i < 40; i++) {
        c = chain("o16 i512 i1");
        header(&c, VIRTIO_BLK_T_IN, i);
        post(0, &c);
    }
    virtio_kick(&g_b.vd, 0);
    io_run();
    CHECK_U64(used(0)[1], 16, "one batch");
    CHECK_U64(g_notify[0], 16, "each completion is published and notified on its own");
    io_run();
    io_run();
    CHECK_U64(used(0)[1], 40, "the rest without another kick");
    while (io_run())
        ;

    start(F_MOST);
    for (i = 0; i < 3; i++) {
        c = chain("o16 i524288 i1");        /* 512 KiB 用掉 1 + 8 */
        header(&c, VIRTIO_BLK_T_IN, 0);
        post(0, &c);
    }
    virtio_kick(&g_b.vd, 0);
    io_run();
    CHECK_U64(used(0)[1], 2, "large requests use up the batch sooner");
    while (io_run())
        ;
    CHECK_U64(used(0)[1], 3, "the last one");

    start(F_MOST);
    c = chain("o16 i1");
    header(&c, VIRTIO_BLK_T_FLUSH, 0);
    post(0, &c);
    c = chain("o16 i512 i1");
    header(&c, VIRTIO_BLK_T_IN, 0);
    post(0, &c);
    virtio_kick(&g_b.vd, 0);
    io_run();
    CHECK_U64(used(0)[1], 1, "flush ends the batch");
    io_run();
    CHECK_U64(used(0)[1], 2, "then the read");
}

static void case_queues(void)
{
    struct chain c;

    T_CASE("every queue serves requests and notifies its own event");
    device(false, VIRTIO_MAX_QUEUES);
    start(F_MOST);
    c = chain("o16 i512 i1");
    header(&c, VIRTIO_BLK_T_IN, 7);
    post(5, &c);
    virtio_kick(&g_b.vd, 5);
    io_run();
    CHECK_U64(used(5)[1], 1, "queue 5 done");
    CHECK_U64(used(0)[1], 0, "queue 0 untouched");
    CHECK_U64(g_notify[5], 1, "queue 5 notified");
    CHECK_U64(in_at(&c, 512), 0, "status");
    CHECK(in_at(&c, 0) == pattern(7 * 512), "data");
}

static void case_threads(void)
{
    struct chain c;
    unsigned i, bad;

    T_CASE("queues are spread over the threads in turn, or all stay on the main loop");
    device(false, 5);
    for (i = 0; i < 5; i++)
        CHECK(g_evl[i].loop == &g_main_loop, "queue %u without threads", i);
    g_nr_loops = 3;
    device(false, 5);
    for (i = 0; i < 5; i++)
        CHECK(g_evl[i].loop == &g_threads[i % 3], "queue %u with three threads", i);
    g_nr_loops = 0;
    device(false, 2);
    CHECK(virtio_spread_groups(&g_b.vd, g_loops, 3) != VMM_OK, "three threads for two queues");
    device(false, 5);

    T_CASE("a queue is processed while other queues and the registers are in use");
    /* 本线程持着别的队列的锁时处理队列 1：用的要是同一把锁或者 io_lock，lock.c 会 abort */
    start(F_MOST);
    while (io_run())            /* DRIVER_OK 时每个队列都看一遍 */
        ;
    memset(&g_b.scratch[0], 0x5A, sizeof(g_b.scratch[0]));
    memset(&g_b.scratch[2], 0x5A, sizeof(g_b.scratch[2]));
    c = chain("o16 i512 i1");
    header(&c, VIRTIO_BLK_T_IN, 9);
    post(1, &c);
    virtio_kick(&g_b.vd, 1);
    virtio_queue_lock(&g_b.vd, 0);
    io_run();
    virtio_queue_unlock(&g_b.vd, 0);
    CHECK_U64(used(1)[1], 1, "done");
    CHECK(in_at(&c, 0) == pattern(9 * 512), "data");
    for (i = bad = 0; i < sizeof(g_b.scratch[0]); i++)
        bad += ((uint8_t *)&g_b.scratch[0])[i] != 0x5A || ((uint8_t *)&g_b.scratch[2])[i] != 0x5A;
    CHECK_U64(bad, 0, "bytes of the scratch arrays of other queues changed");
}

static void *g_kept;     /* 让 LeakSanitizer 看得到它还被引用 */

static void case_device_opts(void)
{
    static const char *const bad[] = { "drive=d0,num-queues=0", "drive=d0,num-queues=33",
                                       "num-queues=1", "drive=d0,vhost-user=s",
                                       "drive=d0,vdpa=d", "vdpa=d,vhost-user=s",
                                       "vdpa=d,num-queues=1", "vdpa=d,iothreads=a",
                                       "vhost-user=s,iothreads=a" };
    struct opts o;
    void *dev = NULL;
    unsigned i;

    T_CASE("--device virtio-blk-pci: exactly one source, num-queues is checked");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64(opts_parse(&o, "--device", bad[i], NULL), VMM_OK, "parse");
        CHECK_U64(virtio_blk_pci_device_type.create(&o, &dev), VMM_ERR_INVAL, "%s", bad[i]);
        opts_free(&o);
    }
    CHECK_U64(opts_parse(&o, "--device", "drive=d0,num-queues=32", NULL), VMM_OK, "parse");
    CHECK_U64(virtio_blk_pci_device_type.create(&o, &dev), VMM_OK, "32 queues");
    opts_free(&o);
    free(dev);
    /* 对象进程内不释放，属性字符串也不释放（devices/device.h） */
    CHECK_U64(opts_parse(&o, "--device", "vhost-user=s,num-queues=2", NULL), VMM_OK, "parse");
    CHECK_U64(virtio_blk_pci_device_type.create(&o, &g_kept), VMM_OK, "vhost-user= alone");
    opts_free(&o);
}

int main(int argc, char **argv)
{
    int r;

    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜请求处理写成死循环，正常不到一秒 */
    alarm(30);
    snprintf(g_dir, sizeof(g_dir), "%s/virtio_blk_test.XXXXXX",
             getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(g_dir)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(g_img, sizeof(g_img), "%s/disk.img", g_dir);
    image_fill(SECTORS * 512);
    lock_init(&g_vm.io_lock, LOCK_VM, "io_lock");

    case_config();
    case_framing();
    case_bad_requests();
    case_backend_error();
    case_get_id();
    case_flush();
    case_read_only();
    case_discard();
    case_write_zeroes();
    case_broken();
    case_batch();
    case_queues();
    case_threads();
    case_device_opts();

    r = T_SUMMARY();
    unlink(g_img);
    rmdir(g_dir);
    return r;
}
