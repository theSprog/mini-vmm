/* tests/unit/virtio_9p_test.c — virtio 9P 设备：chain 与配置空间
 *
 * 链接真实的 p9.c、msgq.c、p9_server.c、hostdir.c 和 virtio 层，用例扮演驱动，见
 * virtio_driver.h。
 *
 * 判据取自 Linux 的驱动 net/9p/trans_virtio.c：没有 VIRTIO_9P_MOUNT_TAG 就不认设备，
 * 先读 2 字节的 tag_len 再读 tag；收到回复后只看消息头里的长度。请求怎样切成描述符由
 * 驱动决定。协议本身由 p9_server_test 覆盖，这里只用几种消息当载荷。
 */
#define _GNU_SOURCE
#include <errno.h>

#include "fs/hostdir.h"
#include "fs/p9_server.h"
#include "virtio/p9.h"
#include "share_dir.h"
#include "virtio_driver.h"

static struct virtio_p9 g_p;

/* 一条消息写进请求部分。body 里的整数由用例按小端写好 */
static struct chain message(const char *spec, uint8_t type, const void *body, uint32_t len)
{
    struct chain c = drv_post(0, spec);
    uint8_t hdr[7] = { (uint8_t)(len + 7), 0, 0, 0, type, 0x34, 0x12 };

    memcpy(c.out, hdr, 7);
    memcpy(c.out + 7, body, len);
    return c;
}

#define TVERSION(msize) "\0\0\x02\0" "\x08\0" "9P2000.L", 14
#define TATTACH         "\1\0\0\0" "\xff\xff\xff\xff" "\0\0" "\0\0" "\0\0\0\0", 16
#define TWALK_FILE      "\1\0\0\0" "\2\0\0\0" "\1\0" "\4\0file", 16
#define TLOPEN          "\2\0\0\0" "\0\0\0\0", 8
#define TGETATTR        "\1\0\0\0" "\0\0\0\0\0\0\0\0", 12

/* 每次启用之后都要先开始会话，并让 fid 1 指向根目录 */
static void start(void)
{
    struct chain c;

    drv_start(&g_p.vd, 1);
    message("o21 i100", 100, TVERSION());
    c = message("o23 i100", 104, TATTACH);
    drv_run(&g_p.vd, 0);
    CHECK_U64(drv_used(0), 2, "Tversion and Tattach");
    CHECK_U64(c.in[4], 105, "Rattach");
}

static void case_config(void)
{
    static char tag[300];
    const uint8_t *cfg = g_p.vd.config;

    T_CASE("configuration space");
    CHECK_U64(virtio_p9_init(&g_p, "9p", g_share, 0, "share"), VMM_OK, "init");
    CHECK_U64(g_p.vd.device_id, 9, "device ID");
    CHECK_U64(g_p.vd.nr_queues, 1, "queues");
    drv_check_one_group(&g_p.vd);
    CHECK_U64(g_p.vd.dev_features & 1, 1, "VIRTIO_9P_MOUNT_TAG");
    cfg = g_p.vd.config;
    CHECK_U64(g_p.vd.config_len, 7, "2 bytes of length and the tag");
    CHECK(!memcmp(cfg, "\x05\0share", 7), "little endian, no final zero");
    p9_server_free(g_p.server);

    T_CASE("tag length");
    memset(tag, 'x', 256);
    CHECK_U64(-virtio_p9_init(&g_p, "9p", g_share, 0, tag), -VMM_ERR_INVAL, "256 bytes");
    CHECK(strstr(g_last_log, "256"), "log: %s", g_last_log);
    CHECK_U64(-virtio_p9_init(&g_p, "9p", g_share, 0, ""), -VMM_ERR_INVAL, "empty tag");
    tag[255] = 0;
    CHECK_U64(virtio_p9_init(&g_p, "9p", g_share, 0, tag), VMM_OK, "255 bytes");
    CHECK_U64(g_p.vd.config_len, 257, "config length");
    CHECK(((const uint8_t *)g_p.vd.config)[0] == 255, "tag_len");
    p9_server_free(g_p.server);
    T_CASE("directory that cannot be shared");
    CHECK(virtio_p9_init(&g_p, "9p", "/nonexistent", 0, "t") != VMM_OK, "missing directory");
    CHECK(strstr(g_last_log, "/nonexistent"), "the message names it: %s", g_last_log);
}

static void case_chain(void)
{
    static const char *const cut[] = {
        "o19 i8192", "o7 o12 i11 i149", "o1 o18 i160", "o3 o3 o3 o10 i5 i2 i4 i300",
    };
    struct chain c;
    uint64_t ino;
    unsigned i;

    memset(&g_p, 0, sizeof(g_p));
    if (virtio_p9_init(&g_p, "9p", g_share, 0, "t") != VMM_OK)
        exit(2);
    drv_attach(&g_p.vd);
    for (i = 0; i < 4; i++) {
        T_CASE(cut[i]);
        start();
        c = message(cut[i], 24, TGETATTR);
        drv_run(&g_p.vd, 0);
        CHECK_U64(drv_used(0), 3, "used entries");
        CHECK_U64(drv_used_len(0, 2), 160, "used len is the reply, not the buffer");
        CHECK(!memcmp(c.in, "\xa0\0\0\0\x19\x34\x12", 7), "size, type and tag of the reply");
        memcpy(&ino, c.in + 7 + 13, 8);
        CHECK_U64(ino, host(".").st_ino, "inode of the shared directory");
        CHECK_U64(g_notify[0], 3, "one interrupt for each");
        CHECK_U64(drv_written_after(&c, 160), 0, "bytes written after the reply");
    }
    T_CASE("an error is a reply too");
    start();
    c = message("o18 i7 i4", 12, "\7\0\0\0" "\0\0\0\0" "x", 9);    /* 多一个字节 */
    memcpy(c.out, "\x0f", 1);
    drv_run(&g_p.vd, 0);
    CHECK_U64(drv_used_len(0, 2), 11, "fits the smallest buffer");
    CHECK_U64(c.in[4], 7, "Rlerror");
    CHECK_U64(g_p.vd.status, 0xF, "device still running");
}

/* 没有地方写回复的 chain：设备要求复位，复位后恢复 */
static void case_broken(void)
{
    static const char *const bad[] = { "o6 i200", "i200", "o19", "o19 i10" };
    unsigned i;

    for (i = 0; i < 4; i++) {
        T_CASE(bad[i]);
        start();
        drv_post(0, bad[i]);
        drv_run(&g_p.vd, 0);
        CHECK(g_p.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_p.vd.status);
        CHECK_U64(drv_used(0), 2, "the chain is not returned");
        CHECK(strstr(g_last_log, "broken") || strstr(g_last_log, "9P message"), "log: %s",
              g_last_log);
        start();
    }
}

static void case_reset(void)
{
    unsigned base;
    struct chain c;

    T_CASE("reset closes what the guest left open");
    start();
    base = hostdir_fds();
    message("o23 i100", 110, TWALK_FILE);
    c = message("o15 i100", 12, TLOPEN);
    drv_run(&g_p.vd, 0);
    CHECK_U64(c.in[4], 13, "Rlopen");
    CHECK_U64(hostdir_fds(), base + 2, "node and open file");
    virtio_set_status(&g_p.vd, 0);
    CHECK_U64(hostdir_fds(), base, "after the reset");
    drv_start(&g_p.vd, 1);
    c = message("o19 i200", 24, TGETATTR);
    drv_run(&g_p.vd, 0);
    CHECK_U64(c.in[4], 7, "a new session has to begin with Tversion");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    share_begin();
    share_fresh();
    case_config();
    case_chain();
    case_broken();
    case_reset();
    p9_server_free(g_p.server);
    share_end();
    return T_SUMMARY();
}
