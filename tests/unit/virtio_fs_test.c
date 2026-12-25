/* tests/unit/virtio_fs_test.c — VMM 自己提供的 virtio 文件系统：chain 与配置空间
 *
 * 链接真实的 fs.c、msgq.c、fuse_server.c、hostdir.c 和 virtio 层，用例扮演驱动，见
 * virtio_driver.h。
 *
 * 判据取自 OASIS VirtIO 的 File System Device（队列编号、配置空间、请求的切分由驱动
 * 决定）和 used 条目 len 的含义。文件操作本身的语义由 fuse_server_test 覆盖，这里只
 * 用几种请求当载荷。
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/fuse.h>

#include "fs/fuse_server.h"
#include "fs/hostdir.h"
#include "virtio/fs.h"
#include "share_dir.h"
#include "virtio_driver.h"

#define NQ           3u
#define HDR          40u
#define REPLY        16u

static struct virtio_fs g_f;

static void device(unsigned vcpus)
{
    memset(&g_f, 0, sizeof(g_f));
    if (virtio_fs_set_tag(&g_f.cfg, "share", "fs") != VMM_OK ||
        virtio_fs_init(&g_f, "fs", g_share, 0, vcpus) != VMM_OK)
        exit(2);
    drv_attach(&g_f.vd);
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

static void start(void)       { drv_start(&g_f.vd, 0); }
static void run(unsigned qi)  { drv_run(&g_f.vd, qi); }

static int error_of(const struct chain *c)
{
    return ((struct fuse_out_header *)c->in)->error;
}

/* 每次启用之后都要先协商，否则其余请求一律出错。之后可以重新从头放描述符 */
static void fuse_init(void)
{
    uint32_t arg[4] = { 7, 31, 1 << 20, 0 };
    struct chain c = drv_post(1, "o56 i16 i64");

    request(&c, FUSE_INIT, 0, arg, sizeof(arg));
    run(1);
    CHECK_U64(error_of(&c), 0, "FUSE_INIT");
}

/* 根目录的 GETATTR：不碰磁盘，用作最便宜的请求 */
static struct chain getattr(unsigned qi, const char *spec)
{
    static const uint64_t arg[2];
    struct chain c = drv_post(qi, spec);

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
        CHECK_U64(virtio_fs_init(&g_f, "fs", g_share, 0, t[i].vcpus), VMM_OK, "init");
        CHECK_U64(g_f.vd.device_id, 26, "device ID");
        CHECK_U64(g_f.vd.nr_queues, t[i].queues, "%u vCPUs: queues", t[i].vcpus);
        CHECK_U64(g_f.vd.config_len, 40, "config length");
        drv_check_one_group(&g_f.vd);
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
    g_last_log[0] = 0;
    CHECK(virtio_fs_init(&g_f, "fs", "/nonexistent", 0, 1) != VMM_OK, "missing directory");
    CHECK(strstr(g_last_log, "/nonexistent"), "the message names it: %s", g_last_log);
}

static void case_chain(void)
{
    static const char *const cut[] = {
        "o56 i16 i104", "o40 o16 i16 i104", "o1 o39 o15 o1 i1 i15 i104", "o56 i120",
        "o7 o49 i100 i20", "o56 i16 i104 i50",
    };
    unsigned i;
    struct stat st;

    if (stat(g_share, &st) != 0)
        exit(2);
    device(NQ - 1);
    for (i = 0; i < 6; i++) {
        struct chain c;

        T_CASE(cut[i]);
        start();
        fuse_init();
        c = getattr(2, cut[i]);
        run(2);
        CHECK_U64(drv_used(2), 1, "one used entry");
        CHECK_U64(drv_used_len(2, 0), 120, "used len is the reply, not the buffer");
        CHECK_U64(((struct fuse_out_header *)c.in)->len, 120, "reply length");
        CHECK_U64(((struct fuse_out_header *)c.in)->unique, 77, "unique");
        CHECK_U64(*(uint64_t *)(c.in + 32), st.st_ino, "inode number of the shared directory");
        CHECK_U64(g_notify[2], 1, "one interrupt on the queue of the request");
        CHECK_U64(g_notify[1], 1, "only FUSE_INIT on the other queue");
        CHECK_U64(drv_written_after(&c, 120), 0, "bytes written after the reply");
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
    c = drv_post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    CHECK_U64(error_of(&c), 0, "LOOKUP");
    CHECK_U64(hostdir_fds(), before + 1, "the file keeps one fd");
    e = (void *)(c.in + REPLY);
    c = drv_post(0, "o48");
    request(&c, FUSE_FORGET, e->nodeid, arg, sizeof(arg));
    run(0);
    CHECK_U64(drv_used(0), 1, "the chain comes back");
    CHECK_U64(drv_used_len(0, 0), 0, "nothing written");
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
        CHECK(g_f.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_f.vd.status);
        CHECK_U64(drv_used(1), 1, "the chain is not returned");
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
    drv_io_run();
    CHECK_U64(drv_used(1), 1 + 32, "first round");
    CHECK_U64(g_notify[1], 1 + 32, "every request is reported when it is done");
    drv_io_run();
    CHECK_U64(drv_used(1), 1 + 64, "the next round needs no kick");
    while (drv_io_run())
        ;
    CHECK_U64(drv_used(1), 101, "all");

    T_CASE("large and slow requests use up the round");
    start();
    fuse_init();
    c = drv_post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    node = *(uint64_t *)(c.in + REPLY);
    c = drv_post(1, "o48 i16 i16");
    request(&c, FUSE_OPEN, node, &open_in, sizeof(open_in));
    run(1);
    CHECK_U64(error_of(&c), 0, "OPEN");
    fh = *(uint64_t *)(c.in + REPLY);
    rd = (typeof(rd)){ .fh = fh, .size = 1 << 20 };
    for (i = 0; i < 3; i++) {
        c = drv_post(1, "o80 i16 i1048576");
        request(&c, FUSE_READ, node, &rd, sizeof(rd));
    }
    virtio_kick(&g_f.vd, 1);
    drv_io_run();
    CHECK_U64(drv_used(1), 3 + 2, "17 for each 1 MiB buffer, so two in a round");
    while (drv_io_run())
        ;
    CHECK_U64(drv_used(1), 3 + 3, "all reads");
    CHECK_U64(drv_used_len(1, 5), REPLY + 6, "a short read reports what it wrote");
    CHECK(!memcmp(c.in + REPLY, "hello\n", 6), "data");
    {
        uint64_t arg[2] = { fh, 0 };

        c = drv_post(1, "o56 i16");
        request(&c, FUSE_FSYNC, node, arg, sizeof(arg));
        getattr(1, GETATTR);
    }
    virtio_kick(&g_f.vd, 1);
    drv_io_run();
    CHECK_U64(drv_used(1), 6 + 1, "FSYNC ends the round");
    CHECK_U64(error_of(&c), 0, "FSYNC");
    while (drv_io_run())
        ;
    CHECK_U64(drv_used(1), 6 + 2, "the request after it");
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
    c = drv_post(1, "o45 i16 i128");
    request(&c, FUSE_LOOKUP, 1, "file", 5);
    run(1);
    {
        uint64_t node = *(uint64_t *)(c.in + REPLY);

        c = drv_post(1, "o48 i16 i16");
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
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    share_begin();
    share_fresh();
    case_config();
    case_chain();
    case_forget();
    case_broken();
    case_batch();
    case_reset();
    fuse_server_free(g_f.server);
    share_end();
    return T_SUMMARY();
}
