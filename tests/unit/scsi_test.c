/* tests/unit/scsi_test.c — SCSI 磁盘和 target：每条命令的结果逐字节核对
 *
 * 链接真实的 scsi/ 和 blockdev.c，没有 transport：用例直接填 CDB 和数据区。数据区总是
 * 切成几段，前后有哨兵。读写结果用另一个 fd 核对镜像；fdatasync 换成替身，记下执行时
 * 镜像里已经有什么，由此看出落盘与读写的先后，也能假装失败。
 *
 * 期望值取自 SPC-4（INQUIRY、MODE SENSE、REPORT LUNS、REQUEST SENSE、sense 格式）和
 * SBC-3（READ CAPACITY、READ、WRITE、SYNCHRONIZE CACHE），手工按表格写成字节，不引用
 * 实现里的常量。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>

#include "vmm.h"
#include "block/blockdev.h"
#include "scsi/disk.h"
#include "scsi/target.h"
#include "harness.h"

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
/* 镜像                                                                */
/* ------------------------------------------------------------------ */

#define BLOCKS  2048u
#define TAIL    100u            /* 镜像末尾凑不满一块的字节 */

static char             g_img[] = "/tmp/scsi-test-XXXXXX";
static int              g_fd;           /* 核对用，和后端的 fd 无关 */
static struct blockdev  g_bd;
static struct scsi_disk g_disk;
static struct scsi_target g_t;

static int      g_syncs, g_sync_errno;
static uint8_t  g_at_sync[512];         /* fdatasync 时 g_watch 处的内容 */
static uint64_t g_watch;

int fdatasync(int fd)
{
    (void)fd;
    g_syncs++;
    if (pread(g_fd, g_at_sync, 512, (off_t)g_watch) != 512)
        exit(2);
    errno = g_sync_errno;
    return g_sync_errno ? -1 : 0;
}

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 7 + (i >> 9) + 1); }

static void image(void)
{
    static uint8_t b[BLOCKS * 512 + TAIL];
    size_t i;

    for (i = 0; i < sizeof(b); i++)
        b[i] = pattern(i);
    if (ftruncate(g_fd, 0) < 0 || pwrite(g_fd, b, sizeof(b), 0) != (ssize_t)sizeof(b))
        exit(2);
}

/* 重新接上一块盘，没有待报告的 unit attention */
static void disk(bool read_only)
{
    image();
    if (g_bd.fd > 0)
        close(g_bd.fd);
    memset(&g_bd, 0, sizeof(g_bd));
    strcpy(g_bd.id, "disk0");
    g_bd.filename  = g_img;
    g_bd.read_only = read_only;
    g_bd.arg       = "test";
    if (blockdev_open(&g_bd) != VMM_OK || scsi_disk_init(&g_disk, &g_bd) != VMM_OK)
        exit(2);
    g_disk.ua = 0;
    memset(&g_t, 0, sizeof(g_t));
    scsi_target_add(&g_t, 0, &g_disk);
    g_syncs = g_sync_errno = 0;
}

/* ------------------------------------------------------------------ */
/* 命令                                                                */
/* ------------------------------------------------------------------ */

#define DATA_MAX 65536u
#define FILL     0xCC
static uint8_t g_out[DATA_MAX], g_in_raw[DATA_MAX + 128], *const g_in = g_in_raw + 64;
static struct scsi_req g_r;

/* 三段，前两段很短 */
static int pieces(struct iovec *v, uint8_t *p, size_t len)
{
    const size_t a = len < 3 ? len : 3, b = len - a < 510 ? len - a : 510;

    v[0] = (struct iovec){ p, a };
    v[1] = (struct iovec){ p + a, b };
    v[2] = (struct iovec){ p + a + b, len - a - b };
    return len ? 3 : 0;
}

static void run(unsigned lun, const uint8_t *cdb, unsigned cdb_len, size_t out, size_t in)
{
    static struct iovec vo[3], vi[3];

    memset(g_in_raw, FILL, sizeof(g_in_raw));
    memset(&g_r, 0xEE, sizeof(g_r));    /* 输出字段都要由被测代码填 */
    memset(g_r.cdb, 0xEE, sizeof(g_r.cdb));
    memcpy(g_r.cdb, cdb, cdb_len);
    g_r.cdb_len = cdb_len;
    g_r.out   = vo;
    g_r.in    = vi;
    g_r.n_out = pieces(vo, g_out, out);
    g_r.n_in  = pieces(vi, g_in, in);
    scsi_target_execute(&g_t, lun, &g_r);
}

/* CDB 写成逐个字节，OUT/IN 是数据区长度 */
#define RUN(lun, out, in, ...)                                                \
    do {                                                                      \
        const uint8_t cdb_[] = { __VA_ARGS__ };                               \
        run(lun, cdb_, sizeof(cdb_), out, in);                                \
    } while (0)

static bool untouched(size_t from)
{
    for (; from < DATA_MAX + 64; from++)
        if (g_in[from] != FILL)
            return false;
    return true;
}

/* 成功，返回了这些字节，后面的没动 */
#define EXPECT_DATA(what, ...)                                                \
    do {                                                                      \
        const uint8_t want_[] = { __VA_ARGS__ };                              \
        CHECK(!g_r.overrun, "%s: overrun", what);                             \
        CHECK_U64(g_r.status, 0, "%s: status", what);                         \
        CHECK_U64(g_r.done, sizeof(want_), "%s: bytes returned", what);       \
        CHECK(!memcmp(g_in, want_, sizeof(want_)), "%s: data differs", what); \
        CHECK(untouched(sizeof(want_)), "%s: bytes after the data were written", what); \
    } while (0)

static void expect_good(const char *what, size_t done)
{
    CHECK(!g_r.overrun, "%s: overrun", what);
    CHECK_U64(g_r.status, 0, "%s: status (sense %x/%02x/%02x)", what, g_r.sense[2],
              g_r.sense[12], g_r.sense[13]);
    CHECK_U64(g_r.done, done, "%s: bytes transferred", what);
}

/* CHECK CONDITION，没有传输任何数据。field >= 0 时 sense 指向 CDB 的这个字节 */
static void expect_sense(const char *what, unsigned key, unsigned asc, unsigned ascq, int field)
{
    uint8_t want[18] = { 0x70, 0, (uint8_t)key, 0, 0, 0, 0, 10, 0, 0, 0, 0, (uint8_t)asc,
                         (uint8_t)ascq };

    if (field >= 0) {
        want[15] = 0xC0;
        want[17] = (uint8_t)field;
    }
    CHECK(!g_r.overrun, "%s: overrun", what);
    CHECK_U64(g_r.status, 2, "%s: status", what);
    CHECK_U64(g_r.done, 0, "%s: bytes transferred", what);
    CHECK(!memcmp(g_r.sense, want, 18), "%s: sense is %x/%02x/%02x field %02x %02x%02x", what,
          g_r.sense[2], g_r.sense[12], g_r.sense[13], g_r.sense[15], g_r.sense[16],
          g_r.sense[17]);
    CHECK(untouched(0), "%s: data was written", what);
}

static void expect_overrun(const char *what)
{
    CHECK(g_r.overrun, "%s: no overrun", what);
    CHECK_U64(g_r.done, 0, "%s: bytes transferred", what);
    CHECK(untouched(0), "%s: data was written", what);
}

/* ------------------------------------------------------------------ */
/* logical unit 的清单                                                 */
/* ------------------------------------------------------------------ */

static void case_report_luns(void)
{
    static struct scsi_disk more[SCSI_TARGET_UNITS];
    unsigned i;

    T_CASE("REPORT LUNS");
    disk(false);
    memset(&g_t, 0, sizeof(g_t));
    CHECK(scsi_target_add(&g_t, 300, &g_disk), "lun 300");
    CHECK(scsi_target_add(&g_t, 2, &g_disk), "lun 2");
    CHECK(scsi_target_add(&g_t, 255, &g_disk), "lun 255");
    CHECK(!scsi_target_add(&g_t, 2, &g_disk), "lun 2 is taken");
    /* 1 2 3 对应 LUN 2、255（一个字节的写法）和 300（最高两位 01） */
#define LUNS_3 0, 0, 0, 24, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 255, 0, 0, 0, 0, 0, 0, \
               0x41, 0x2c, 0, 0, 0, 0, 0, 0
    RUN(2, 0, 256, 0xa0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    EXPECT_DATA("ascending order", LUNS_3);
    RUN(2, 0, 256, 0xa0, 0, 2, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    EXPECT_DATA("select 02h", LUNS_3);
    RUN(0, 0, 256, 0xa0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    EXPECT_DATA("sent to a unit that does not exist", LUNS_3);
    RUN(2, 0, 256, 0xa0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    EXPECT_DATA("no well known units", 0, 0, 0, 0, 0, 0, 0, 0);
    RUN(2, 0, 16, 0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0);
    EXPECT_DATA("truncated, the length is not adjusted",
                0, 0, 0, 24, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0);
    RUN(2, 0, 256, 0xa0, 0, 3, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    expect_sense("select 03h", 5, 0x24, 0, 2);
    g_disk.ua = SCSI_UA_RESET;
    RUN(2, 0, 256, 0xa0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0);
    EXPECT_DATA("does not report a unit attention", LUNS_3);
    CHECK_U64(g_disk.ua, SCSI_UA_RESET, "and does not clear it");

    T_CASE("a target has a limited number of units");
    memset(&g_t, 0, sizeof(g_t));
    for (i = 0; i < SCSI_TARGET_UNITS; i++)
        CHECK(scsi_target_add(&g_t, i, &more[i]), "unit %u", i);
    CHECK(!scsi_target_add(&g_t, i, &more[0]), "no room");
    RUN(0, 0, 4096, 0xa0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0);
    expect_good("all units", 8 + 8 * SCSI_TARGET_UNITS);
    CHECK_U64(g_in[8 + 8 * 63 + 1], 63, "the last one");
    scsi_target_attention(&g_t, SCSI_UA_NEXUS_LOSS);
    for (i = 0; i < SCSI_TARGET_UNITS; i++)
        CHECK_U64(more[i].ua, SCSI_UA_NEXUS_LOSS, "unit %u is told", i);
}

static void case_no_unit(void)
{
    T_CASE("a unit that does not exist");
    disk(false);
    RUN(7, 0, 36, 0x12, 0, 0, 0, 36, 0);
    expect_good("INQUIRY", 36);
    CHECK_U64(g_in[0], 0x7f, "no device can be here");
    CHECK_U64(g_in[4], 31, "additional length");
    RUN(7, 0, 5, 0x12, 0, 0, 0, 5, 0);
    EXPECT_DATA("truncated INQUIRY", 0x7f, 0, 6, 2, 31);
    RUN(7, 0, 36, 0x12, 1, 0, 0, 36, 0);
    expect_sense("VPD page", 5, 0x24, 0, 1);
    RUN(7, 0, 18, 0x03, 0, 0, 0, 18, 0);
    EXPECT_DATA("REQUEST SENSE", 0x70, 0, 5, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x25, 0, 0, 0, 0, 0);
    RUN(7, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_sense("TEST UNIT READY", 5, 0x25, 0, -1);
    RUN(SCSI_LUN_INVALID, 0, 512, 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_sense("READ(10)", 5, 0x25, 0, -1);
}

/* ------------------------------------------------------------------ */
/* 设备信息                                                            */
/* ------------------------------------------------------------------ */

static void case_inquiry(void)
{
    static uint8_t page[64];

    T_CASE("INQUIRY");
    disk(false);
    RUN(0, 0, 255, 0x12, 0, 0, 0, 255, 0);
    EXPECT_DATA("standard data", 0, 0, 6, 0x12, 31, 0, 0, 2,
                'M', 'I', 'N', 'I', '-', 'V', 'M', 'M',
                'V', 'I', 'R', 'T', 'U', 'A', 'L', ' ', 'D', 'I', 'S', 'K', ' ', ' ', ' ', ' ',
                '1', '.', '0', ' ');
    RUN(0, 0, 0, 0x12, 0, 0, 0, 0, 0);
    expect_good("allocation length 0", 0);
    RUN(0, 0, 255, 0x12, 0, 0, 0, 5, 0);
    EXPECT_DATA("no more than the allocation length, in a larger buffer", 0, 0, 6, 0x12, 31);
    RUN(0, 0, 300, 0x12, 0, 0, 1, 0, 0);
    expect_good("the allocation length has two bytes", 36);
    RUN(0, 0, 36, 0x12, 0, 0x80, 0, 36, 0);
    expect_sense("page code without EVPD", 5, 0x24, 0, 2);

    T_CASE("vital product data");
    RUN(0, 0, 255, 0x12, 1, 0, 0, 255, 0);
    EXPECT_DATA("supported pages", 0, 0, 0, 4, 0, 0x80, 0x83, 0xb1);
    RUN(0, 0, 255, 0x12, 1, 0x80, 0, 255, 0);
    EXPECT_DATA("serial number", 0, 0x80, 0, 5, 'd', 'i', 's', 'k', '0');
    RUN(0, 0, 255, 0x12, 1, 0x83, 0, 255, 0);
    EXPECT_DATA("identification", 0, 0x83, 0, 17, 2, 1, 0, 13,
                'M', 'I', 'N', 'I', '-', 'V', 'M', 'M', 'd', 'i', 's', 'k', '0');
    page[1] = 0xb1;
    page[3] = 0x3c;
    page[5] = 1;                        /* 不是旋转介质 */
    RUN(0, 0, 255, 0x12, 1, 0xb1, 0, 255, 0);
    expect_good("block device characteristics", 64);
    CHECK(!memcmp(g_in, page, 64), "medium rotation rate 1, the rest 0");
    RUN(0, 0, 255, 0x12, 1, 0xb0, 0, 255, 0);
    expect_sense("a page that is not in the list", 5, 0x24, 0, 2);
    RUN(0, 0, 6, 0x12, 1, 0x80, 0, 6, 0);
    EXPECT_DATA("truncated, the length is not adjusted", 0, 0x80, 0, 5, 'd', 'i');
    /* id 最长 31 个字符 */
    memset(g_bd.id, 'x', BACKEND_ID_MAX - 1);
    RUN(0, 0, 255, 0x12, 1, 0x83, 0, 255, 0);
    expect_good("the longest id", 4 + 4 + 8 + 31);
    CHECK_U64(g_in[7], 8 + 31, "designator length");
}

static void case_capacity(void)
{
    T_CASE("READ CAPACITY");
    disk(false);
    /* 2048 块，尾部的 100 字节不算 */
    RUN(0, 0, 8, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    EXPECT_DATA("(10)", 0, 0, 7, 0xff, 0, 0, 2, 0);
    RUN(0, 0, 32, 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0);
    EXPECT_DATA("(16)", 0, 0, 0, 0, 0, 0, 7, 0xff, 0, 0, 2, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    RUN(0, 0, 12, 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 0, 0);
    EXPECT_DATA("(16) truncated", 0, 0, 0, 0, 0, 0, 7, 0xff, 0, 0, 2, 0);
    RUN(0, 0, 7, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_overrun("(10) into 7 bytes");
    RUN(0, 0, 8, 0x25, 0, 0, 0, 0, 1, 0, 0, 0, 0);
    expect_sense("(10) with an address", 5, 0x24, 0, 2);
    RUN(0, 0, 32, 0x9e, 0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0);
    expect_sense("another service action", 5, 0x24, 0, 1);

    T_CASE("READ CAPACITY of large disks");
    g_disk.blocks = 0xffffffffull;
    RUN(0, 0, 8, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    EXPECT_DATA("the last address that fits", 0xff, 0xff, 0xff, 0xfe, 0, 0, 2, 0);
    g_disk.blocks = 0x123456789aull;
    RUN(0, 0, 8, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    EXPECT_DATA("(10) says: use (16)", 0xff, 0xff, 0xff, 0xff, 0, 0, 2, 0);
    RUN(0, 0, 12, 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 0, 0);
    EXPECT_DATA("(16)", 0, 0, 0, 0x12, 0x34, 0x56, 0x78, 0x99, 0, 0, 2, 0);
}

#define CACHING(wce) 0x08, 0x12, wce, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
#define CONTROL_PAGE 0x0a, 0x0a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0

static void case_mode_sense(void)
{
    T_CASE("MODE SENSE");
    disk(false);
    RUN(0, 0, 192, 0x1a, 0, 0x08, 0, 192, 0);
    EXPECT_DATA("(6) caching", 23, 0, 0x10, 0, CACHING(4));
    RUN(0, 0, 192, 0x1a, 0, 0x0a, 0, 192, 0);
    EXPECT_DATA("(6) control", 15, 0, 0x10, 0, CONTROL_PAGE);
    RUN(0, 0, 192, 0x1a, 8, 0x3f, 0, 192, 0);
    EXPECT_DATA("(6) all pages", 35, 0, 0x10, 0, CACHING(4), CONTROL_PAGE);
    RUN(0, 0, 192, 0x1a, 8, 0x3f, 0xff, 192, 0);
    EXPECT_DATA("(6) all pages and subpages", 35, 0, 0x10, 0, CACHING(4), CONTROL_PAGE);
    RUN(0, 0, 4, 0x1a, 0, 0x3f, 0, 4, 0);
    EXPECT_DATA("(6) header only, the length is not adjusted", 35, 0, 0x10, 0);
    RUN(0, 0, 300, 0x5a, 0, 0x3f, 0, 0, 0, 0, 1, 0, 0);
    EXPECT_DATA("(10) all pages", 0, 38, 0, 0x10, 0, 0, 0, 0, CACHING(4), CONTROL_PAGE);
    RUN(0, 0, 192, 0x1a, 0, 0x40 | 0x08, 0, 192, 0);
    EXPECT_DATA("nothing can be changed", 23, 0, 0x10, 0, CACHING(0));
    RUN(0, 0, 192, 0x1a, 0, 0x80 | 0x08, 0, 192, 0);
    EXPECT_DATA("default values", 23, 0, 0x10, 0, CACHING(4));
    RUN(0, 0, 192, 0x1a, 0, 0xc0 | 0x08, 0, 192, 0);
    expect_sense("saved values", 5, 0x39, 0, -1);
    RUN(0, 0, 192, 0x1a, 0, 0x1c, 0, 192, 0);
    expect_sense("unknown page", 5, 0x24, 0, 2);
    RUN(0, 0, 192, 0x1a, 0, 0x0a, 1, 192, 0);
    expect_sense("unknown subpage", 5, 0x24, 0, 3);
    disk(true);
    RUN(0, 0, 4, 0x1a, 0, 0x3f, 0, 4, 0);
    EXPECT_DATA("(6) read-only disk", 35, 0, 0x90, 0);
    RUN(0, 0, 8, 0x5a, 0, 0x3f, 0, 0, 0, 0, 0, 8, 0);
    EXPECT_DATA("(10) read-only disk", 0, 38, 0, 0x90, 0, 0, 0, 0);
}

static void case_unit_attention(void)
{
    T_CASE("unit attention");
    disk(false);
    if (scsi_disk_init(&g_disk, &g_bd) != VMM_OK)
        exit(2);
    RUN(0, 0, 36, 0x12, 0, 0, 0, 36, 0);
    expect_good("INQUIRY works before it is reported", 36);
    RUN(0, 0, 512, 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_sense("the first other command fails", 6, 0x29, 0, -1);
    RUN(0, 0, 512, 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_good("sent again", 512);
    g_disk.ua = SCSI_UA_LUN_RESET;
    RUN(0, 0, 17, 0x03, 0, 0, 0, 18, 0);
    expect_overrun("REQUEST SENSE into too few bytes");
    RUN(0, 0, 18, 0x03, 1, 0, 0, 18, 0);
    expect_sense("descriptor format", 5, 0x24, 0, 1);
    RUN(0, 0, 252, 0x03, 0, 0, 0, 252, 0);
    EXPECT_DATA("REQUEST SENSE", 0x70, 0, 6, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x29, 3, 0, 0, 0, 0);
    RUN(0, 0, 252, 0x03, 0, 0, 0, 252, 0);
    EXPECT_DATA("and nothing after that", 0x70, 0, 0, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    RUN(0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_good("TEST UNIT READY", 0);
}

/* ------------------------------------------------------------------ */
/* 读写                                                                */
/* ------------------------------------------------------------------ */

static bool image_is(uint64_t block, const uint8_t *want, size_t len)
{
    static uint8_t b[DATA_MAX];

    if (pread(g_fd, b, len, (off_t)block * 512) != (ssize_t)len)
        exit(2);
    return !memcmp(b, want, len);
}

static bool image_unchanged(uint64_t from, uint64_t to)
{
    uint8_t b[512];
    uint64_t i;

    for (; from < to; from++) {
        if (pread(g_fd, b, 512, (off_t)from * 512) != 512)
            exit(2);
        for (i = 0; i < 512; i++)
            if (b[i] != pattern(from * 512 + i))
                return false;
    }
    return true;
}

static bool in_is_pattern(uint64_t block, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++)
        if (g_in[i] != pattern(block * 512 + i))
            return false;
    return true;
}

static void case_read(void)
{
    T_CASE("READ");
    disk(false);
    RUN(0, 0, 1536, 0x28, 0, 0, 0, 1, 2, 0, 0, 3, 0);
    expect_good("(10) 3 blocks at 0x102", 1536);
    CHECK(in_is_pattern(0x102, 1536) && untouched(1536), "data");
    RUN(0, 0, 1024, 0x88, 0, 0, 0, 0, 0, 0, 0, 7, 0xfe, 0, 0, 0, 2, 0, 0);
    expect_good("(16) the last 2 blocks", 1024);
    CHECK(in_is_pattern(2046, 1024), "data");
    RUN(0, 0, 2000, 0x28, 0, 0, 0, 0, 5, 0, 0, 1, 0);
    expect_good("into a larger buffer", 512);
    CHECK(in_is_pattern(5, 512) && untouched(512), "only the block was written");
    RUN(0, 0, 0, 0x28, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_good("0 blocks is not 256", 0);
    RUN(0, 0, 511, 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_overrun("one byte too few");
    RUN(0, 512, 0, 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_overrun("a buffer in the other direction");
    RUN(0, 0, 512, 0x28, 0x20, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_sense("RDPROTECT", 5, 0x24, 0, 1);

    T_CASE("addresses out of range");
    RUN(0, 0, 512, 0x28, 0, 0, 0, 8, 0, 0, 0, 1, 0);
    expect_sense("the first block after the end", 5, 0x21, 0, -1);
    RUN(0, 0, 1024, 0x28, 0, 0, 0, 7, 0xff, 0, 0, 2, 0);
    expect_sense("one block over the end", 5, 0x21, 0, -1);
    RUN(0, 0, 1024, 0x88, 0, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 2, 0, 0);
    expect_sense("address and length wrap around", 5, 0x21, 0, -1);
    RUN(0, 0, 512, 0x88, 0, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0);
    expect_sense("the byte offset would wrap around", 5, 0x21, 0, -1);
}

static void case_write(void)
{
    unsigned i;

    for (i = 0; i < DATA_MAX; i++)
        g_out[i] = (uint8_t)(i * 13 + 5);
    T_CASE("WRITE");
    disk(false);
    RUN(0, 1024, 0, 0x2a, 0, 0, 0, 1, 0, 0, 0, 2, 0);
    expect_good("(10) 2 blocks at 256", 1024);
    CHECK(image_is(256, g_out, 1024), "data");
    CHECK(image_unchanged(0, 256) && image_unchanged(258, BLOCKS), "other blocks");
    RUN(0, 512, 0, 0x8a, 0, 0, 0, 0, 0, 0, 0, 7, 0xff, 0, 0, 0, 1, 0, 0);
    expect_good("(16) the last block", 512);
    CHECK(image_is(2047, g_out, 512), "data");
    RUN(0, 2000, 0, 0x2a, 0, 0, 0, 0, 9, 0, 0, 1, 0);
    expect_good("from a larger buffer", 512);
    CHECK(image_is(9, g_out, 512) && image_unchanged(10, 256), "one block");
    CHECK_U64(g_syncs, 0, "a write does not wait for the medium");
    RUN(0, 1000, 0, 0x2a, 0, 0, 0, 0, 20, 0, 0, 2, 0);
    expect_overrun("too little data");
    RUN(0, 0, 512, 0x2a, 0, 0, 0, 0, 20, 0, 0, 1, 0);
    expect_overrun("a buffer in the other direction");
    RUN(0, 1024, 0, 0x2a, 0, 0, 0, 7, 0xff, 0, 0, 2, 0);
    expect_sense("over the end", 5, 0x21, 0, -1);
    RUN(0, 512, 0, 0x2a, 0x20, 0, 0, 0, 20, 0, 0, 1, 0);
    expect_sense("WRPROTECT", 5, 0x24, 0, 1);
    CHECK(image_unchanged(10, 256), "none of these wrote anything");

    T_CASE("WRITE to a read-only disk");
    disk(true);
    RUN(0, 512, 0, 0x2a, 0, 0, 0, 0, 0, 0, 0, 1, 0);
    expect_sense("WRITE(10)", 7, 0x27, 0, -1);
    CHECK(image_unchanged(0, 1), "image");
    CHECK_U64(g_bd.stats.errors, 0, "the back end is not asked");
}

static void case_stable_storage(void)
{
    T_CASE("force unit access");
    disk(false);
    g_watch = 30 * 512;
    RUN(0, 512, 0, 0x2a, 0x08, 0, 0, 0, 30, 0, 0, 1, 0);
    expect_good("WRITE(10)", 512);
    CHECK_U64(g_syncs, 1, "one flush");
    CHECK(!memcmp(g_at_sync, g_out, 512), "after the data was written");
    CHECK(g_r.slow, "it may have waited for the disk");
    RUN(0, 0, 512, 0x88, 0x08, 0, 0, 0, 0, 0, 0, 0, 30, 0, 0, 0, 1, 0, 0);
    expect_good("READ(16)", 512);
    CHECK_U64(g_syncs, 2, "what is returned is on the medium");
    g_sync_errno = EIO;
    RUN(0, 512, 0, 0x2a, 0x08, 0, 0, 0, 31, 0, 0, 1, 0);
    expect_sense("WRITE(10), the flush fails", 3, 0x0c, 0, -1);
    RUN(0, 0, 512, 0x28, 0x08, 0, 0, 0, 30, 0, 0, 1, 0);
    expect_sense("READ(10), the flush fails", 3, 0x0c, 0, -1);

    T_CASE("SYNCHRONIZE CACHE");
    disk(false);
    RUN(0, 0, 0, 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_good("(10) everything", 0);
    CHECK_U64(g_syncs, 1, "flushed");
    CHECK(g_r.slow, "it may have waited for the disk");
    RUN(0, 0, 0, 0x91, 0, 0, 0, 0, 0, 0, 0, 7, 0xff, 0, 0, 0, 1, 0, 0);
    expect_good("(16) a range", 0);
    CHECK_U64(g_syncs, 2, "flushed");
    RUN(0, 0, 0, 0x35, 2, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_sense("IMMED", 5, 0x24, 0, 1);
    RUN(0, 0, 0, 0x35, 0, 0, 0, 8, 0, 0, 0, 1, 0);
    expect_sense("out of range", 5, 0x21, 0, -1);
    CHECK_U64(g_syncs, 2, "neither flushed");
    g_sync_errno = EIO;
    RUN(0, 0, 0, 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_sense("the flush fails", 3, 0x0c, 0, -1);
}

static void case_errors(void)
{
    T_CASE("errors of the back end");
    disk(false);
    if (ftruncate(g_fd, 512 * 100) < 0)
        exit(2);
    RUN(0, 0, 512, 0x28, 0, 0, 0, 0, 200, 0, 0, 1, 0);
    CHECK_U64(g_r.status, 2, "status");
    CHECK(!memcmp(g_r.sense, "\x70\0\3\0\0\0\0\x0a\0\0\0\0\x11\0\0\0\0\0", 18),
          "MEDIUM ERROR, unrecovered read error");
    close(g_bd.fd);
    g_bd.fd = open(g_img, O_RDONLY);
    RUN(0, 512, 0, 0x2a, 0, 0, 0, 0, 1, 0, 0, 1, 0);
    expect_sense("write", 3, 0x0c, 0, -1);
    CHECK_U64(g_bd.stats.errors, 2, "both counted");

    T_CASE("commands that are not implemented");
    disk(false);
    RUN(0, 0, 0, 0x1b, 0, 0, 0, 1, 0);
    expect_sense("START STOP UNIT", 5, 0x20, 0, -1);
    RUN(0, 0, 0, 0x7f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    expect_sense("a variable length CDB", 5, 0x20, 0, -1);
    CHECK(!g_r.slow, "nothing waited");

    T_CASE("a CDB that is too short");
    RUN(0, 0, 512, 0x28, 0, 0, 0, 0, 0, 0, 0, 1);
    expect_sense("READ(10) in 9 bytes", 5, 0x24, 0, 9);
    RUN(0, 0, 256, 0xa0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0);
    expect_sense("REPORT LUNS in 11 bytes", 5, 0x24, 0, 11);
    run(0, g_out, 0, 0, 0);
    expect_sense("no CDB at all", 5, 0x24, 0, 0);
}

static void case_small_image(void)
{
    struct blockdev bd = { .size = 511 };
    struct scsi_disk d;

    T_CASE("an image of less than one block");
    strcpy(bd.id, "tiny");
    CHECK_U64(-scsi_disk_init(&d, &bd), -VMM_ERR_INVAL, "refused");
    CHECK(strstr(g_last_log, "tiny") && strstr(g_last_log, "511"), "log: %s", g_last_log);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    g_fd = mkstemp(g_img);
    if (g_fd < 0)
        return 2;
    case_report_luns();
    case_no_unit();
    case_inquiry();
    case_capacity();
    case_mode_sense();
    case_unit_attention();
    case_read();
    case_write();
    case_stable_storage();
    case_errors();
    case_small_image();
    unlink(g_img);
    return T_SUMMARY();
}
