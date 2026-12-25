/* tests/unit/virtio_scsi_test.c — virtio SCSI 控制器：chain、地址、task management
 *
 * 链接真实的 virtio/scsi.c、msgq.c、scsi/ 和 virtio 层，磁盘后端是内存里的替身，用例扮
 * 演驱动，见 virtio_driver.h。
 *
 * 判据取自 VirtIO 1.4 第 5.6 节：请求头是 lun[8]、tag、task_attr、prio、crn 共 19 字节，
 * 后面是 cdb[cdb_size] 和 Data-Out；结果是 sense_len、resid、status_qualifier、status、
 * response 共 12 字节，后面是 sense[sense_size] 和 Data-In。字段的位置和取值手工写成数
 * 字，不引用实现里的结构体。命令本身由 scsi_test 覆盖，这里只用几条当载荷。
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdarg.h>
#include <sys/wait.h>

#include "block/blockdev.h"
#include "scsi/disk.h"
#include "virtio/scsi.h"
#include "virtio_driver.h"

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 磁盘后端的替身                                                      */
/* ------------------------------------------------------------------ */

enum { D0, D_FLAT, D_OTHER, NR_DISKS };     /* 0:0、0:300、255:7 */
#define DISK_BYTES 65536u

static uint8_t          g_media[NR_DISKS][DISK_BYTES];
static struct blockdev  g_bd[NR_DISKS];
static struct scsi_disk g_disk[NR_DISKS];
static unsigned         g_writes;

static int media_io(struct blockdev *bd, const struct iovec *iov, int n, uint64_t off, bool wr)
{
    uint8_t *m = g_media[bd - g_bd] + off;
    int i;

    for (i = 0; i < n; m += iov[i++].iov_len)
        memcpy(wr ? m : iov[i].iov_base, wr ? iov[i].iov_base : m, iov[i].iov_len);
    return VMM_OK;
}

int blk_preadv(struct blockdev *bd, const struct iovec *iov, int n, uint64_t off)
{
    return media_io(bd, iov, n, off, false);
}

int blk_pwritev(struct blockdev *bd, const struct iovec *iov, int n, uint64_t off)
{
    g_writes++;
    return media_io(bd, iov, n, off, true);
}

int blk_flush(struct blockdev *bd) { (void)bd; return VMM_OK; }

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

#define NR_REQQ 3
static struct virtio_scsi g_s;

static const uint8_t A0[8]      = { 1, 0, 0, 0 };           /* target 0，peripheral */
static const uint8_t AFLAT[8]   = { 1, 0, 0x41, 0x2c };     /* target 0，lun 300，flat */
static const uint8_t AOTHER[8]  = { 1, 255, 0, 7 };
static const uint8_t ANOBODY[8] = { 1, 9, 0, 0 };           /* 没有这个 target */

/* 启用设备，默认不留 unit attention */
static void start(void)
{
    int i;

    drv_start(&g_s.vd, 0);
    for (i = 0; i < NR_DISKS; i++)
        g_disk[i].ua = 0;
    g_writes = 0;
}

static struct chain post_cmd(unsigned qi, const char *spec, const uint8_t addr[8],
                             const uint8_t *cdb, size_t cdb_len)
{
    struct chain c = drv_post(qi, spec);

    memset(c.out, 0, 19);
    memcpy(c.out, addr, 8);
    memcpy(c.out + 19, cdb, cdb_len);
    return c;
}

#define CMD(qi, spec, addr, ...)                                              \
    post_cmd(qi, spec, addr, (const uint8_t[32]){ __VA_ARGS__ }, 32)
/* 放一条命令并处理完 */
#define RUN(spec, addr, ...)                                                  \
    ({ struct chain c_ = CMD(2, spec, addr, __VA_ARGS__); drv_run(&g_s.vd, 2); c_; })

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* resid、status、response、sense key/ASC/ASCQ（没有 sense 时是 0） */
static void expect(const struct chain *c, uint8_t response, uint8_t status, uint32_t sense,
                   uint32_t resid)
{
    CHECK_U64(c->in[11], response, "response");
    CHECK_U64(c->in[10], status, "status");
    CHECK_U64(c->in[8] | c->in[9], 0, "status qualifier");
    CHECK_U64(le32(c->in), sense ? 18 : 0, "sense_len");
    CHECK_U64((uint32_t)c->in[14] << 16 | c->in[24] << 8 | c->in[25], sense, "sense");
    CHECK_U64(le32(c->in + 4), resid, "resid");
}

#define OK          0
#define OVERRUN     1
#define BAD_TARGET  3
#define FAILURE     9
#define SUCCEEDED   10
#define REJECTED    11
#define BAD_LUN     12

#define TUR      0x00
#define READ(n)  0x28, 0, 0, 0, 0, 1, 0, 0, n       /* 从第 1 块起 n 块 */
#define WRITE(n) 0x2a, 0, 0, 0, 0, 1, 0, 0, n

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void setup(void)
{
    static const struct { unsigned target, lun; } at[NR_DISKS] = { {0, 0}, {0, 300}, {255, 7} };
    int i;
    size_t k;

    virtio_scsi_init(&g_s, "scsi", NR_REQQ, 255);
    for (i = 0; i < NR_DISKS; i++) {
        strcpy(g_bd[i].id, "d");
        g_bd[i].size = DISK_BYTES;
        for (k = 0; k < DISK_BYTES; k++)
            g_media[i][k] = (uint8_t)(k * 3 + k / 512 + (size_t)i * 50);
        CHECK_U64(scsi_disk_init(&g_disk[i], &g_bd[i]), VMM_OK, "disk");
        CHECK_U64(virtio_scsi_plug(&g_s, at[i].target, at[i].lun, &g_disk[i]), VMM_OK, "plug");
    }
    CHECK_U64(-virtio_scsi_plug(&g_s, 0, 300, &g_disk[0]), -VMM_ERR_INVAL, "lun in use");
    drv_attach(&g_s.vd);
}

static uint32_t cfg32(unsigned off)
{
    uint32_t v;

    virtio_config_read(&g_s.vd, off, 4, &v);
    return v;
}

/* 写 cdb_size 时先停下设备：本线程已经持着队列的锁，再拿一次会让 lock.c abort */
static void write_while_busy(void)
{
    const uint32_t v = 16;

    lock_take(&g_vm.io_lock);
    virtio_queue_lock(&g_s.vd, VIRTIO_SCSI_REQQ);
    virtio_config_write(&g_s.vd, 24, 4, &v);
}

static void case_config_waits(void)
{
    int status;
    pid_t pid;

    T_CASE("the sizes do not change while a command is executed");
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        signal(SIGABRT, SIG_DFL);
        write_while_busy();
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "the write does not wait for the queue (status 0x%x)", status);
}

static void case_config(void)
{
    static struct virtio_scsi few;
    uint32_t v = 64;

    T_CASE("configuration space");
    CHECK_U64(g_s.vd.device_id, 8, "device ID");
    CHECK_U64(g_s.vd.nr_queues, 2 + NR_REQQ, "control, event and request queues");
    CHECK_U64(g_s.vd.config_len, 36, "length");
    CHECK_U64(g_s.vd.dev_features & 0xffffff, 0, "no INOUT, HOTPLUG, CHANGE or T10_PI");
    CHECK_U64(cfg32(0), NR_REQQ, "num_queues counts request queues only");
    CHECK_U64(cfg32(4), g_s.vd.queue_size - 2u, "seg_max leaves room for header and response");
    CHECK_U64(cfg32(16), 16, "event_info_size");
    CHECK_U64(cfg32(20), 96, "sense_size");
    CHECK_U64(cfg32(24), 32, "cdb_size");
    CHECK_U64(cfg32(28), 255u << 16, "max_channel 0, max_target 255");
    CHECK_U64(cfg32(32), 16383, "max_lun");
    drv_check_one_group(&g_s.vd);

    T_CASE("a controller with fewer targets");
    virtio_scsi_init(&few, "few", 1, 3);
    CHECK_U64(le16toh(few.cfg.max_target), 3, "the guest scans targets 0..3");
    CHECK_U64(virtio_scsi_max_target(&few), 3, "and disks beyond can be refused");

    T_CASE("writable fields");
    virtio_config_write(&g_s.vd, 20, 4, &v);
    CHECK_U64(cfg32(20), 64, "sense_size");
    CHECK_U64(cfg32(24), 32, "cdb_size untouched");
    v = 16;
    virtio_config_write(&g_s.vd, 24, 4, &v);
    CHECK_U64(cfg32(24), 16, "cdb_size");
    v = 0xffffffff;
    virtio_config_write(&g_s.vd, 0, 4, &v);
    virtio_config_write(&g_s.vd, 16, 4, &v);
    virtio_config_write(&g_s.vd, 28, 4, &v);
    CHECK_U64(cfg32(0), NR_REQQ, "num_queues is read-only");
    CHECK_U64(cfg32(16), 16, "event_info_size is read-only");
    CHECK_U64(cfg32(28), 255u << 16, "max_channel is read-only");
    CHECK(strstr(g_last_log, "read-only"), "log: %s", g_last_log);
    virtio_set_status(&g_s.vd, 0);
    CHECK_U64(cfg32(20), 96, "sense_size after a reset");
    CHECK_U64(cfg32(24), 32, "cdb_size after a reset");
}

/* 描述符怎样切分由驱动决定 */
static void case_chain(void)
{
    static const char *const cut[] = {
        "o51 i108 i1024", "o51 i1132", "o8 o11 o32 i12 i96 i1000 i24", "o1 o18 o30 o2 i4 i200 i928",
    };
    struct chain c;
    unsigned i;

    for (i = 0; i < 4; i++) {
        T_CASE(cut[i]);
        start();
        c = RUN(cut[i], A0, READ(2));
        expect(&c, OK, 0, 0, 0);
        CHECK(!memcmp(c.in + 108, g_media[D0] + 512, 1024), "two blocks");
        CHECK_U64(drv_used(2), 1, "used entries");
        CHECK_U64(drv_used_len(2, 0), 1132, "used len");
        CHECK_U64(g_notify[2], 1, "interrupts");
        CHECK_U64(drv_written_after(&c, 1132), 0, "bytes written after the data");
    }
    T_CASE("data out");
    start();
    c = CMD(2, "o51 o700 o324 i108", A0, WRITE(2));
    memset(c.out + 51, 0x5a, 1024);
    c.out[51] = 1;
    c.out[51 + 1023] = 2;
    drv_run(&g_s.vd, 2);
    expect(&c, OK, 0, 0, 0);
    CHECK(!memcmp(g_media[D0] + 512, c.out + 51, 1024), "written");
    CHECK_U64(drv_used_len(2, 0), 108, "used len is the response only");
    CHECK_U64(drv_written_after(&c, 108), 0, "bytes written after the response");

    T_CASE("residual");
    c = RUN("o51 i108 i4096", A0, 0x12, 0, 0, 0, 255);      /* INQUIRY 只有 36 字节 */
    expect(&c, OK, 0, 0, 4096 - 36);
    CHECK_U64(drv_used_len(2, 1), 108 + 36, "used len");
    c = CMD(2, "o51 o2048 i108", A0, WRITE(1));
    drv_run(&g_s.vd, 2);
    expect(&c, OK, 0, 0, 1536);
}

static void case_result(void)
{
    struct chain c;

    T_CASE("overrun");
    start();
    c = RUN("o51 i108 i1023", A0, READ(2));
    expect(&c, OVERRUN, 0, 0, 1023);
    CHECK_U64(drv_written_after(&c, 108), 0, "no data");
    c = RUN("o51 o511 i108", A0, WRITE(1));
    expect(&c, OVERRUN, 0, 0, 511);
    CHECK_U64(g_writes, 0, "nothing written");

    T_CASE("sense data");
    c = RUN("o51 i108 i512", A0, 0x28, 0, 0, 0, 1, 0, 0, 0, 1);     /* 第 256 块 */
    expect(&c, OK, 2, 0x052100, 512);
    CHECK_U64(c.in[12], 0x70, "current error, fixed format");
    CHECK_U64(drv_used_len(2, 2), 108, "used len covers the whole sense area");
    CHECK_U64(drv_written_after(&c, 108), 0, "no data");
    CHECK_U64(c.in[12 + 18] | c.in[107], 0, "the rest of the sense area is cleared");

    T_CASE("data in both directions");
    c = RUN("o51 o512 i108 i512", A0, WRITE(1));
    expect(&c, FAILURE, 0, 0, 1024);
    CHECK_U64(g_writes, 0, "not executed");
    CHECK_U64(g_s.vd.status, 0xF, "device still running");
}

static void case_address(void)
{
    static const struct { const char *name; uint8_t a[8]; uint8_t response, media; } t[] = {
        { "peripheral addressing",       { 1, 0 },              OK, D0 },
        { "flat addressing of LUN 0",    { 1, 0, 0x40, 0 },     OK, D0 },
        { "flat addressing",             { 1, 0, 0x41, 0x2c },  OK, D_FLAT },
        { "last target",                 { 1, 255, 0, 7 },      OK, D_OTHER },
        { "no such target",              { 1, 9, 0, 0 },        BAD_TARGET, 0 },
        { "first byte is not 1",         { 0, 0, 0, 0 },        BAD_TARGET, 0 },
        { "REPORT LUNS logical unit",    { 0xc1, 1, 0, 0 },     BAD_TARGET, 0 },
    };
    static const struct { const char *name; uint8_t a[8]; } absent[] = {
        { "absent LUN",                  { 1, 0, 0, 1 } },
        { "300 in peripheral form",      { 1, 0, 0x01, 0x2c } },
        { "logical unit addressing",     { 1, 0, 0x80, 0 } },
        { "second level",                { 1, 0, 0, 0, 0, 0, 1 } },
        { "fourth level",                { 1, 0, 0, 0, 0, 0, 0, 1 } },
    };
    struct chain c;
    unsigned i;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        T_CASE(t[i].name);
        start();
        c = RUN("o51 i108 i512", t[i].a, READ(1));
        expect(&c, t[i].response, 0, 0, t[i].response ? 512 : 0);
        if (!t[i].response)
            CHECK(!memcmp(c.in + 108, g_media[t[i].media] + 512, 512), "data of disk %u",
                  t[i].media);
    }
    for (i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
        T_CASE(absent[i].name);
        start();
        c = RUN("o51 i108", absent[i].a, TUR);
        expect(&c, OK, 2, 0x052500, 0);
        c = RUN("o51 i108 i16", absent[i].a, 0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 16);
        expect(&c, OK, 0, 0, 0);
        CHECK(!memcmp(c.in + 108, "\0\0\0\x10\0\0\0\0" "\0\0\0\0\0\0\0\0", 16),
              "REPORT LUNS works: two units, LUN 0 first");
    }
}

/* 驱动改过 cdb_size 和 sense_size 之后，chain 的布局跟着变 */
static void case_sizes(void)
{
    uint32_t v = 10;
    struct chain c;

    T_CASE("cdb_size 10, sense_size 8");
    start();
    virtio_config_write(&g_s.vd, 24, 4, &v);
    v = 8;
    virtio_config_write(&g_s.vd, 20, 4, &v);
    c = post_cmd(2, "o29 i20 i512", A0, (const uint8_t[]){ READ(1), 0 }, 10);
    drv_run(&g_s.vd, 2);
    CHECK_U64(le32(c.in + 8), 0, "status and response");
    CHECK(!memcmp(c.in + 20, g_media[D0] + 512, 512), "data follows the shorter sense area");
    c = post_cmd(2, "o29 i20", A0, (const uint8_t[]){ 0x28, 0, 1, 0, 0, 0, 0, 0, 0, 0 }, 10);
    drv_run(&g_s.vd, 2);
    CHECK_U64(c.in[10], 2, "CHECK CONDITION");
    CHECK_U64(le32(c.in), 8, "sense_len is cut to sense_size");
    CHECK_U64(c.in[14], 5, "sense key");
    CHECK_U64(drv_used_len(2, 1), 20, "used len");
    CHECK_U64(drv_written_after(&c, 20), 0, "bytes after the sense area");
    /* 16 字节的命令放不进 10 字节 */
    c = post_cmd(2, "o29 i20", A0, (const uint8_t[]){ 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 10);
    drv_run(&g_s.vd, 2);
    CHECK_U64(c.in[10] << 8 | c.in[14], 0x205, "a CDB cut short is an illegal request");

    T_CASE("sense_size 0, cdb_size 64");
    start();
    v = 64;
    virtio_config_write(&g_s.vd, 24, 4, &v);
    v = 0;
    virtio_config_write(&g_s.vd, 20, 4, &v);
    c = CMD(2, "o83 i12 i512", A0, READ(1));
    drv_run(&g_s.vd, 2);
    CHECK_U64(le32(c.in + 8), 0, "status and response");
    CHECK(!memcmp(c.in + 12, g_media[D0] + 512, 512), "data follows the header");
    c = CMD(2, "o83 i12", A0, 0xff);
    drv_run(&g_s.vd, 2);
    CHECK_U64(c.in[10], 2, "CHECK CONDITION");
    CHECK_U64(le32(c.in), 0, "no sense");
}

/* ------------------------------------------------------------------ */
/* 控制队列                                                            */
/* ------------------------------------------------------------------ */

enum { ABORT_TASK, ABORT_TASK_SET, CLEAR_ACA, CLEAR_TASK_SET, NEXUS_RESET, LUN_RESET,
       QUERY_TASK, QUERY_TASK_SET };

static uint8_t tmf(uint32_t subtype, const uint8_t addr[8])
{
    struct chain c = drv_post(0, "o24 i1");

    memset(c.out, 0, 24);
    memcpy(c.out + 4, &subtype, 4);
    memcpy(c.out + 8, addr, 8);
    drv_run(&g_s.vd, 0);
    CHECK_U64(drv_used_len(0, drv_used(0) - 1u), 1, "used len of the TMF");
    CHECK_U64(drv_written_after(&c, 1), 0, "bytes after the TMF response");
    return c.in[0];
}

static void case_tmf(void)
{
    static const uint8_t absent[8] = { 1, 0, 0, 1 };
    struct chain c;

    T_CASE("logical unit reset");
    start();
    CHECK_U64(tmf(LUN_RESET, A0), OK, "response");
    c = RUN("o51 i108 i512", A0, READ(1));
    expect(&c, OK, 2, 0x062903, 512);
    c = RUN("o51 i108", A0, TUR);
    expect(&c, OK, 0, 0, 0);
    c = RUN("o51 i108", AFLAT, TUR);
    expect(&c, OK, 0, 0, 0);

    T_CASE("I_T nexus reset");
    start();
    CHECK_U64(tmf(NEXUS_RESET, absent), OK, "the LUN does not matter");
    c = RUN("o51 i108", A0, TUR);
    expect(&c, OK, 2, 0x062907, 0);
    c = RUN("o51 i108", AFLAT, TUR);
    expect(&c, OK, 2, 0x062907, 0);
    c = RUN("o51 i108", AOTHER, TUR);
    expect(&c, OK, 0, 0, 0);

    T_CASE("other functions");
    start();
    CHECK_U64(tmf(ABORT_TASK, A0), OK, "ABORT TASK");
    CHECK_U64(tmf(ABORT_TASK_SET, A0), OK, "ABORT TASK SET");
    CHECK_U64(tmf(CLEAR_TASK_SET, A0), OK, "CLEAR TASK SET");
    CHECK_U64(tmf(QUERY_TASK, A0), OK, "QUERY TASK: not there any more");
    CHECK_U64(tmf(QUERY_TASK_SET, A0), OK, "QUERY TASK SET: empty");
    CHECK_U64(tmf(CLEAR_ACA, A0), REJECTED, "CLEAR ACA");
    CHECK_U64(tmf(99, A0), REJECTED, "unknown function");
    CHECK_U64(tmf(LUN_RESET, absent), BAD_LUN, "absent LUN");
    CHECK_U64(tmf(LUN_RESET, ANOBODY), BAD_TARGET, "absent target");
    c = RUN("o51 i108", A0, TUR);
    expect(&c, OK, 0, 0, 0);
}

/* 命令已经在请求队列里，设备还没有取。TMF 完成时它们必须都已完成，而且是在复位之前完成
 * 的：成功，没有 unit attention */
static void case_tmf_order(void)
{
    struct chain c[2][80];
    unsigned i, q;

    T_CASE("a TMF completes the commands sent before it");
    start();
    for (i = 0; i < 80; i++)
        for (q = 0; q < 2; q++)
            c[q][i] = CMD(2 + 2 * q, "o51 i108", A0, TUR);
    CHECK_U64(tmf(LUN_RESET, A0), OK, "response");
    CHECK_U64(drv_used(2), 80, "completed on the first request queue");
    CHECK_U64(drv_used(4), 80, "completed on the last request queue");
    for (i = 0; i < 80; i++)
        for (q = 0; q < 2; q++)
            CHECK_U64(le32(c[q][i].in + 8), 0, "queue %u command %u", 2 + 2 * q, i);

    T_CASE("a TMF meets a broken request queue");
    start();
    drv_post(3, "o51 i20");
    CHECK_U64(tmf(ABORT_TASK, A0), OK, "response");
    CHECK(g_s.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_s.vd.status);

    T_CASE("a TMF with a request queue that is not enabled");
    start();
    virtio_queue_disable(&g_s.vd, 3);
    CHECK_U64(tmf(ABORT_TASK, A0), OK, "response");
    CHECK_U64(g_s.vd.status, 0xF, "device still running");
}

static void case_control(void)
{
    struct chain c;

    T_CASE("asynchronous notification");
    start();
    c = drv_post(0, "o16 i5");
    memset(c.out, 0, 16);
    c.out[0] = 1;                       /* QUERY */
    c.out[4] = 1;
    c.out[12] = 0x10;
    drv_run(&g_s.vd, 0);
    CHECK(!memcmp(c.in, "\0\0\0\0\0", 5), "no event, response OK");
    c = drv_post(0, "o1 o15 i2 i7");
    memset(c.out, 0, 16);
    c.out[0] = 2;                       /* SUBSCRIBE */
    c.out[4] = 1;
    drv_run(&g_s.vd, 0);
    CHECK(!memcmp(c.in, "\0\0\0\0\0", 5), "no event, response OK");
    CHECK_U64(drv_used_len(0, 1), 5, "used len");
    CHECK_U64(drv_written_after(&c, 5), 0, "bytes after the response");

    T_CASE("unknown control request");
    c = drv_post(0, "o4 i3");
    memcpy(c.out, "\x07\0\0\0", 4);
    drv_run(&g_s.vd, 0);
    CHECK(!memcmp(c.in, "\0\0\x09", 3), "FAILURE in the last byte");
    CHECK_U64(drv_used_len(0, 2), 3, "used len");
    CHECK_U64(g_s.vd.status, 0xF, "device still running");
}

static void case_broken(void)
{
    static const struct { unsigned qi; const char *spec; uint8_t type; } t[] = {
        { 2, "o50 i108", 0 }, { 2, "o51 i107", 0 }, { 2, "o51", 0 }, { 2, "i200", 0 },
        { 0, "o3 i1", 0 }, { 0, "o23 i1", 0 }, { 0, "o24", 0 },
        { 0, "o15 i5", 1 }, { 0, "o16 i4", 1 },
    };
    struct chain c;
    unsigned i;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        T_CASE(t[i].spec);
        start();
        c = drv_post(t[i].qi, t[i].spec);
        memset(c.out, 0, c.out_len);
        c.out[0] = t[i].type;
        drv_run(&g_s.vd, t[i].qi);
        CHECK(g_s.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_s.vd.status);
        CHECK_U64(drv_used(t[i].qi), 0, "the chain is not returned");
        start();
        c = RUN("o51 i108", A0, TUR);
        expect(&c, OK, 0, 0, 0);
    }
}

static void case_eventq_and_reset(void)
{
    struct chain c;

    T_CASE("event buffers stay with the device");
    start();
    c = drv_post(1, "i16");
    drv_run(&g_s.vd, 1);
    CHECK_U64(drv_used(1), 0, "nothing to report");
    CHECK_U64(drv_written_after(&c, 0), 0, "not written");
    CHECK_U64(g_s.vd.status, 0xF, "device still running");

    T_CASE("controller reset is a unit attention for every disk");
    drv_start(&g_s.vd, 0);
    c = RUN("o51 i108", A0, TUR);
    expect(&c, OK, 2, 0x062900, 0);
    c = RUN("o51 i108", AFLAT, TUR);
    expect(&c, OK, 2, 0x062900, 0);
    c = RUN("o51 i108", AOTHER, TUR);
    expect(&c, OK, 2, 0x062900, 0);
    c = RUN("o51 i108", A0, TUR);
    expect(&c, OK, 0, 0, 0);
}

int main(int argc, char **argv)
{
    int i;

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    T_CASE("setup");
    setup();
    case_config();
    case_config_waits();
    case_chain();
    case_result();
    case_address();
    case_sizes();
    case_tmf();
    case_tmf_order();
    case_control();
    case_broken();
    case_eventq_and_reset();
    for (i = 0; i < VIRTIO_SCSI_TARGETS; i++)
        free(g_s.targets[i]);
    return T_SUMMARY();
}
