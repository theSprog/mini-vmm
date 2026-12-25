/* tests/unit/virtio_balloon_test.c — virtio 内存气球：队列、配置空间、monitor 命令
 *
 * 链接真实的 virtio/balloon.c、balloon_device.c 和 virtio 层，用例扮演驱动，见
 * virtio_driver.h。内存模型和 monitor 是替身：还掉的范围只记下来，不真的还。
 *
 * 判据取自 VirtIO 1.4 第 5.5 节：设备号 5，队列依次是 inflate、deflate、stats、
 * free_page、reporting；配置空间是四个 le32：num_pages、actual、free_page_hint_cmd_id、
 * poison_val；inflate 和 deflate 的内容是 le32 页号（地址除以 4096）的数组；统计是 10 字
 * 节一项的 le16 tag、le64 val。取值手工写成数字，不引用头文件里的结构体。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <sys/timerfd.h>

#include "memory.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/balloon.h"
#include "virtio/bind.h"
#include "virtio_driver.h"

enum { INFLATE, DEFLATE, STATS, COMPACT, REPORTING };
#define F_STATS     (1u << 1)
#define F_OOM       (1u << 2)
#define F_POISON    (1u << 4)
#define F_REPORTING (1u << 5)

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
/* 内存模型和 transport 的替身                                         */
/* ------------------------------------------------------------------ */

/* 两段在 GPA 上相接的 RAM，4GiB 处一段设备内存 */
static struct vmm_mem_slot g_slots[] = {
    { .gpa = 0, .size = 0x800000, .ram = true }, { .gpa = 0x800000, .size = 0x100000, .ram = true },
    { .gpa = 1ull << 32, .size = 0x100000 },
};
static char g_discards[8192];       /* "起始页+页数 "，十六进制，按先后 */
static int  g_allow_result = VMM_OK, g_discard_result = VMM_OK;
static struct virtio_dev *g_bound;

struct vmm_mem_slot *mem_find_slot(struct vmm_vm *vm, uint64_t gpa)
{
    unsigned i;

    (void)vm;
    for (i = 0; i < 3; i++)
        if (gpa >= g_slots[i].gpa && gpa - g_slots[i].gpa < g_slots[i].size)
            return &g_slots[i];
    return NULL;
}

int mem_discard(struct vmm_vm *vm, uint64_t gpa, uint64_t len)
{
    const struct vmm_mem_slot *s = mem_find_slot(vm, gpa);
    size_t n = strlen(g_discards);

    if (!s || !s->ram || gpa + len > s->gpa + s->size)
        return VMM_ERR_GUEST;
    snprintf(g_discards + n, sizeof(g_discards) - n, "%llx+%llx ", (unsigned long long)gpa >> 12,
             (unsigned long long)len >> 12);
    return g_discard_result;
}

int mem_allow_discard(struct vmm_vm *vm, const char *who)
{
    (void)vm; (void)who;
    return g_allow_result;
}

int virtio_bind_get_opts(struct virtio_bind *b, enum virtio_bind_kind kind, const char *name,
                         const struct opts *o)
{
    (void)o;
    b->kind = kind;
    b->name = name;
    return VMM_OK;
}

int virtio_bind_attach(struct virtio_bind *b, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    (void)b; (void)ctx;
    g_bound = vd;
    return VMM_OK;
}

void virtio_bind_reset(struct virtio_bind *b) { (void)b; }

/* ------------------------------------------------------------------ */
/* monitor 的替身                                                      */
/* ------------------------------------------------------------------ */

struct mon_req {
    FILE         *f;
    char         *text, err[256];
    size_t        len;
    mon_finish_fn finish;
    void         *opaque;
    int           posts;
    bool          orphan;
};

static struct mon_cmd g_cmd, g_info;

FILE *mon_out(struct mon_req *r) { return r->f; }
void *mon_req_defer_opaque(struct mon_req *r) { return r->opaque; }
bool  mon_req_orphaned(struct mon_req *r) { return r->orphan; }
void  mon_req_post(struct mon_req *r) { r->posts++; }

void mon_req_defer(struct mon_req *r, mon_finish_fn finish, void *opaque)
{
    r->finish = finish;
    r->opaque = opaque;
}

int mon_err(struct mon_req *r, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(r->err, sizeof(r->err), fmt, ap);
    va_end(ap);
    return MON_ERR;
}

int monitor_register(struct monitor *m, enum mon_table t, const struct mon_cmd *c)
{
    (void)m;
    *(t == MON_TOP ? &g_cmd : &g_info) = *c;
    return VMM_OK;
}

/* 执行一条命令；异步的那些之后由 mon_done 收尾 */
static int mon_run(struct mon_req *r, const struct mon_cmd *c, const char *arg)
{
    char name[] = "balloon", *argv[] = { name, (char *)arg };

    memset(r, 0, sizeof(*r));
    r->f = open_memstream(&r->text, &r->len);
    return c->fn(r, arg ? 2 : 1, argv);
}

static const char *mon_done(struct mon_req *r)
{
    static char text[4096];

    if (r->finish)
        CHECK_U64(r->finish(r), MON_OK, "finish");
    fclose(r->f);
    snprintf(text, sizeof(text), "%s", r->text);
    free(r->text);
    return text;
}

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static struct virtio_balloon g_b;
static unsigned g_fresh, g_gone;

static void stats_done(void *opaque, bool fresh)
{
    CHECK(opaque == &g_fresh, "opaque");
    fresh ? g_fresh++ : g_gone++;
}

static void start(uint32_t features)
{
    drv_start(&g_b.vd, features);
    g_discards[0] = 0;
    g_fresh = g_gone = 0;
    g_b.inflated = g_b.reported = 0;
    g_discard_result = VMM_OK;
}

/* 放一个请求，内容是 -1 结尾的页号 */
static void post_pfns(unsigned qi, const char *spec, ...)
{
    struct chain c = drv_post(qi, spec);
    unsigned pfn, n = 0;
    va_list ap;

    va_start(ap, spec);
    while ((pfn = va_arg(ap, unsigned)) != -1u) {
        memcpy(c.out + n, &pfn, 4);
        n += 4;
    }
    va_end(ap);
    CHECK_U64(n, c.out_len, "test bug: chain shape");
}

#define CHECK_DISCARDS(want) CHECK(!strcmp(g_discards, want), "gave back '%s'", g_discards)

static void case_identity(void)
{
    static struct virtio_balloon b;

    T_CASE("device type, queues, features and config space");
    virtio_balloon_init(&b, "x", false, false);
    CHECK_U64(b.vd.device_id, 5, "device ID");
    CHECK_U64(b.vd.nr_queues, 5, "queues");
    CHECK_U64(b.vd.config_len, 16, "config size");
    CHECK_U64(b.vd.dev_features, F_STATS, "features by default");
    virtio_balloon_init(&b, "x", true, false);
    CHECK_U64(b.vd.dev_features, F_STATS | F_OOM, "deflate on OOM");
    virtio_balloon_init(&b, "x", false, true);
    CHECK_U64(b.vd.dev_features, F_STATS | F_REPORTING | F_POISON, "free page reporting");
}

static void case_inflate(void)
{
    T_CASE("inflate");
    start(0);
    post_pfns(INFLATE, "o4", 0x123, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("123+1 ");
    CHECK_U64(drv_used(INFLATE), 1, "completed");
    CHECK_U64(drv_used_len(INFLATE, 0), 0, "nothing was written");
    CHECK_U64(g_notify[INFLATE], 1, "notification");
    CHECK_U64(g_b.inflated, 4096, "bytes");

    T_CASE("neighbours are given back in one go, in either direction");
    start(0);
    post_pfns(INFLATE, "o44", 0x10, 0x11, 0x12, 0x20, 0x33, 0x32, 0x31, 0x30, 0x34, 0x50, 0x52, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("10+3 20+1 30+5 50+1 52+1 ");
    CHECK_U64(g_b.inflated, 11 * 4096, "bytes");

    T_CASE("page numbers do not follow descriptor boundaries");
    start(0);
    post_pfns(INFLATE, "o3 o6 o3", 0x7, 0x100, 0x101, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("7+1 100+2 ");

    T_CASE("a run ends at the end of a RAM slot, in either direction");
    start(0);
    post_pfns(INFLATE, "o32", 0x7fe, 0x7ff, 0x800, 0x801, 0x801, 0x800, 0x7ff, 0x7fe, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("7fe+2 800+2 800+2 7fe+2 ");

    T_CASE("pages that are not RAM are skipped");
    start(0);
    post_pfns(INFLATE, "o28", 0x5, 0x900, 0xffffffffu - 1, 0x100000, 0x100001, 0x8ff, 0x6, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("5+1 8ff+1 6+1 ");
    CHECK_U64(g_b.inflated, 3 * 4096, "only RAM is counted");
    CHECK_U64(drv_used(INFLATE), 1, "completed");
    CHECK_U64(g_b.vd.status, 0xF, "the device keeps running");

    T_CASE("the host refuses");
    start(0);
    g_discard_result = VMM_ERR_SYS;
    post_pfns(INFLATE, "o4", 0x5, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_U64(g_b.inflated, 0, "not counted");
    CHECK_U64(drv_used(INFLATE), 1, "completed");
}

static void case_deflate(void)
{
    unsigned i;

    T_CASE("deflate only acknowledges");
    start(0);
    post_pfns(DEFLATE, "o8", 0x10, 0x11, -1);
    drv_run(&g_b.vd, DEFLATE);
    CHECK_DISCARDS("");
    CHECK_U64(drv_used(DEFLATE), 1, "completed");
    CHECK_U64(g_notify[DEFLATE], 1, "notification");

    T_CASE("more requests than one round handles");
    start(0);
    for (i = 0; i < 100; i++)
        post_pfns(INFLATE, "o4", 2 * i, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_U64(drv_used(INFLATE), 100, "completed");
    CHECK_U64(g_b.inflated, 100 * 4096, "bytes");
}

/* 整个请求都要能处理，或者整个不处理 */
static void case_malformed(void)
{
    static const struct { unsigned qi; const char *spec; } bad[] = {
        { INFLATE, "o3" }, { INFLATE, "o4 o1" }, { INFLATE, "i4" }, { INFLATE, "o4 i4" },
        { INFLATE, "o0" }, { INFLATE, "o262148" }, { DEFLATE, "o3" }, { DEFLATE, "i4" },
        { STATS, "i10" }, { STATS, "o10 i10" }, { REPORTING, "o4096" }, { REPORTING, "o4 i4096" },
        { COMPACT, "o4" },
    };
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        T_CASE(bad[i].spec);
        start(F_REPORTING);
        drv_post(bad[i].qi, bad[i].spec);
        drv_run(&g_b.vd, bad[i].qi);
        CHECK(g_b.vd.status & DRV_NEEDS_RESET, "queue %u: status 0x%x", bad[i].qi, g_b.vd.status);
        CHECK_DISCARDS("");
        CHECK_U64(g_fresh, 0, "no statistics");
        CHECK(g_notify_config == 1, "%u config notifications", g_notify_config);
    }

    T_CASE("a report without the feature");
    start(F_STATS);
    drv_post(COMPACT, "i4096");
    drv_run(&g_b.vd, COMPACT);
    CHECK(g_b.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_b.vd.status);
    CHECK_DISCARDS("");

    T_CASE("the largest request");
    start(0);
    memset(drv_post(INFLATE, "o262144").out, 0, 262144);
    drv_run(&g_b.vd, INFLATE);
    CHECK_U64(drv_used(INFLATE), 1, "completed");
    CHECK_U64(g_b.vd.status, 0xF, "the device keeps running");
}

/* ------------------------------------------------------------------ */
/* 上报和 poison                                                       */
/* ------------------------------------------------------------------ */

/* poison 不为 NULL 时按驱动的顺序协商 PAGE_POISON：FEATURES_OK 之后、DRIVER_OK 之前写 */
static void start_reporting(const uint32_t *poison)
{
    start(poison ? F_REPORTING | F_POISON : F_REPORTING);
    if (poison) {
        g_b.vd.status = 0xB;
        virtio_config_write(&g_b.vd, 12, 4, poison);
        g_b.vd.status = 0xF;
    }
}

static void case_reporting(void)
{
    static const uint32_t zero = 0, aa = 0xAAAAAAAA;
    uint32_t v = 0;
    struct chain c;

    T_CASE("the buffers of a report are the free memory");
    start_reporting(NULL);
    g_buf = 0x200000;
    c = drv_post(REPORTING, "i4096 i12288");
    drv_run(&g_b.vd, REPORTING);
    CHECK_DISCARDS("200+1 201+3 ");
    CHECK_U64(g_b.reported, 4 * 4096, "bytes");
    CHECK_U64(drv_used(REPORTING), 1, "completed");
    CHECK_U64(drv_used_len(REPORTING, 0), 0, "nothing was written");
    CHECK_U64(drv_written_after(&c, 0), 0, "really nothing");

    T_CASE("the queue number that Linux uses without FREE_PAGE_HINT");
    start_reporting(NULL);
    drv_post(COMPACT, "i4096");
    drv_run(&g_b.vd, COMPACT);
    CHECK_U64(g_b.reported, 4096, "bytes");
    CHECK_U64(drv_used(COMPACT), 1, "completed");

    T_CASE("free pages are zero: a page that comes back fits");
    start_reporting(&zero);
    drv_post(REPORTING, "i4096");
    drv_run(&g_b.vd, REPORTING);
    CHECK_U64(g_b.reported, 4096, "bytes");

    T_CASE("free pages are poisoned: their content must stay");
    start_reporting(&aa);
    drv_post(REPORTING, "i4096");
    drv_run(&g_b.vd, REPORTING);
    CHECK_DISCARDS("");
    CHECK_U64(g_b.reported, 0, "bytes");
    CHECK_U64(drv_used(REPORTING), 1, "completed");
    post_pfns(INFLATE, "o4", 0x10, -1);
    drv_run(&g_b.vd, INFLATE);
    CHECK_DISCARDS("10+1 ");

    T_CASE("when poison_val may be written");
    start_reporting(&zero);
    virtio_config_write(&g_b.vd, 12, 4, &aa);
    virtio_config_read(&g_b.vd, 12, 4, &v);
    CHECK_U64(v, 0, "not after DRIVER_OK");
    start(F_REPORTING);
    g_b.vd.status = 0xB;
    virtio_config_write(&g_b.vd, 12, 4, &aa);
    g_b.vd.status = 0xF;
    virtio_config_read(&g_b.vd, 12, 4, &v);
    CHECK_U64(v, 0, "not without the feature");
    start_reporting(&aa);
    virtio_config_read(&g_b.vd, 12, 4, &v);
    CHECK_U64(v, aa, "otherwise it is");
    start(F_REPORTING);
    virtio_config_read(&g_b.vd, 12, 4, &v);
    CHECK_U64(v, 0, "a reset forgets it");
}

static void case_config(void)
{
    uint32_t cfg[4], v = 0x1234;
    unsigned gen;

    T_CASE("the target");
    start(0);
    gen = g_b.vd.config_generation;
    virtio_balloon_set_target(&g_b, 0x5678);
    virtio_config_read(&g_b.vd, 0, 16, cfg);
    CHECK_U64(cfg[0], 0x5678, "num_pages");
    CHECK_U64(cfg[1], 0, "actual");
    CHECK_U64(g_notify_config, 1, "the driver is told");
    CHECK((uint8_t)(gen + 1) == g_b.vd.config_generation, "generation");

    T_CASE("the driver writes actual, and nothing else");
    virtio_config_write(&g_b.vd, 4, 4, &v);
    CHECK_U64(virtio_balloon_actual(&g_b), 0x1234, "actual");
    CHECK_U64(g_notify_config, 1, "no notification for its own write");
    v = 0xffffffff;
    virtio_config_write(&g_b.vd, 0, 4, &v);
    virtio_config_write(&g_b.vd, 8, 4, &v);
    virtio_config_write(&g_b.vd, 4, 1, &v);
    virtio_config_write(&g_b.vd, 6, 2, &v);
    virtio_config_read(&g_b.vd, 0, 16, cfg);
    CHECK(cfg[0] == 0x5678 && cfg[1] == 0x1234 && !cfg[2] && !cfg[3], "%x %x %x %x", cfg[0],
          cfg[1], cfg[2], cfg[3]);

    T_CASE("a reset empties the balloon and keeps the target");
    start(0);
    CHECK_U64(virtio_balloon_actual(&g_b), 0, "actual");
    CHECK_U64(virtio_balloon_target(&g_b), 0x5678, "target");
    virtio_balloon_set_target(&g_b, 0);
}

/* ------------------------------------------------------------------ */
/* 统计                                                                */
/* ------------------------------------------------------------------ */

/* 放一个统计 buffer，内容是 -1 结尾的 (tag, val) */
static void post_stats(const char *spec, ...)
{
    struct chain c = drv_post(STATS, spec);
    va_list ap;
    int tag;

    va_start(ap, spec);
    while ((tag = va_arg(ap, int)) != -1) {
        uint64_t val = va_arg(ap, unsigned long long);

        memcpy(c.out, &tag, 2);
        memcpy(c.out + 2, &val, 8);
        c.out += 10;
    }
    va_end(ap);
}

static void case_stats(void)
{
    T_CASE("the device keeps the buffer until it wants new numbers");
    start(F_STATS);
    post_stats("o30", 5, 0x1122334455667788ull, 0x7777, 1ull, 4, 42ull, -1);
    drv_run(&g_b.vd, STATS);
    CHECK_U64(drv_used(STATS), 0, "not returned");
    CHECK_U64(g_fresh, 1, "reported");
    CHECK_U64(g_b.stats_have, 1 << 5 | 1 << 4, "unknown tags are ignored");
    CHECK_U64(g_b.stats[5], 0x1122334455667788ull, "total");
    CHECK_U64(g_b.stats[4], 42, "free");

    CHECK(virtio_balloon_request_stats(&g_b), "ask");
    CHECK_U64(drv_used(STATS), 1, "the buffer goes back");
    CHECK_U64(drv_used_len(STATS, 0), 0, "nothing was written");
    CHECK_U64(g_notify[STATS], 1, "the driver is told");
    CHECK_U64(g_fresh, 1, "nothing new yet");
    CHECK(virtio_balloon_request_stats(&g_b), "ask again before the answer");
    CHECK_U64(drv_used(STATS), 1, "there is nothing to give back");
    CHECK_U64(g_notify[STATS], 1, "and nothing to tell");

    T_CASE("entries across descriptors, an incomplete one at the end, a tag that is gone");
    post_stats("o7 o6 o12", 15, 9ull, 0, 8ull, -1);
    drv_run(&g_b.vd, STATS);
    CHECK_U64(g_fresh, 2, "reported");
    CHECK_U64(g_b.stats_have, 1u << 15 | 1, "only what this buffer has");
    CHECK(g_b.stats[15] == 9 && g_b.stats[0] == 8, "values");
    CHECK_U64(drv_used(STATS), 1, "kept");

    T_CASE("a second buffer replaces the first");
    post_stats("o10", 4, 1ull, -1);
    drv_run(&g_b.vd, STATS);
    CHECK_U64(drv_used(STATS), 2, "the old one goes back");
    CHECK_U64(((uint32_t *)(g_ram + DRV_RING(STATS, 2) + 4))[2], 1, "by its own number");
    CHECK_U64(g_b.stats[4], 1, "new numbers");

    T_CASE("reset");
    virtio_set_status(&g_b.vd, 0);
    CHECK_U64(g_gone, 1, "nobody will answer");
    CHECK(!virtio_balloon_request_stats(&g_b), "not running");
    CHECK_U64(g_b.stats_have, 0, "old numbers are gone");
    start(F_STATS);
    CHECK(virtio_balloon_request_stats(&g_b), "running, but there is no buffer yet");
    CHECK_U64(drv_used(STATS), 0, "the buffer from before the reset is forgotten");
}

/* ------------------------------------------------------------------ */
/* --device 和 monitor                                                 */
/* ------------------------------------------------------------------ */

static int attach(const struct vmm_device_type *type, const char *props)
{
    struct vmm_device dev = { .type = type, .arg = "ARG" };
    const struct vmm_attach_ctx ctx = { .vm = &g_vm };
    struct opts o;
    int r;

    g_bound = NULL;
    if (opts_parse(&o, "--device", props, "driver") != VMM_OK)
        exit(2);
    CHECK_U64(type->create(&o, &dev.dev), VMM_OK, "create");
    opts_free(&o);
    r = type->attach(&dev, &ctx);
    /* 挂上的那个一直用到最后；失败时设备对象按约定由进程退出释放，这里替它收尾 */
    if (r != VMM_OK)
        free(dev.dev);
    return r;
}

/* 定时器是最后登记的 fd 之一：把它剩下的时间清掉，不必真的等 */
static void expire_timer(int fd)
{
    const struct itimerspec now = { .it_value = { 0, 1 } };
    struct pollfd p = { .fd = fd, .events = POLLIN };
    struct itimerspec left;

    timerfd_gettime(fd, &left);
    CHECK(left.it_value.tv_sec <= 1 && (left.it_value.tv_sec || left.it_value.tv_nsec),
          "armed: %ld s left", (long)left.it_value.tv_sec);
    timerfd_settime(fd, 0, &now, NULL);
    CHECK_U64((uint64_t)poll(&p, 1, 1000), 1, "expired");
    drv_io_run();
}

static void case_no_device(void)
{
    struct mon_req r;

    T_CASE("commands without a device");
    CHECK_U64((uint64_t)virtio_balloon_pci_device_type.monitor(NULL), VMM_OK, "register");
    CHECK_U64((uint64_t)mon_run(&r, &g_cmd, "5"), MON_ERR, "balloon");
    CHECK(strstr(r.err, "no virtio-balloon device"), "%s", r.err);
    mon_done(&r);
    CHECK_U64((uint64_t)mon_run(&r, &g_info, NULL), MON_ERR, "info balloon");
    CHECK(strstr(r.err, "no virtio-balloon device"), "%s", r.err);
    mon_done(&r);
    virtio_balloon_stop();

    T_CASE("guest pages are pinned");
    g_allow_result = VMM_ERR_INVAL;
    CHECK(attach(&virtio_balloon_pci_device_type, "X") != VMM_OK, "refused");
    CHECK(!g_bound, "nothing was set up");
    g_allow_result = VMM_OK;
}

static void case_balloon_command(struct virtio_dev *vd)
{
    static const char *const bad[] = { "0", "9", "", "x", "4M", "-1", "+4", " 4",
                                       "18446744073709551617" };
    struct mon_req r;
    uint32_t v;
    unsigned i;

    T_CASE("balloon <MiB> sets what the guest keeps");
    drv_start(vd, 0);
    CHECK_U64((uint64_t)mon_run(&r, &g_cmd, "3"), MON_OK, "3 of 8 MiB");
    mon_done(&r);
    virtio_config_read(vd, 0, 4, &v);
    CHECK_U64(v, 5 * 256, "the balloon takes the rest");
    CHECK_U64(g_notify_config, 1, "the driver is told");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64((uint64_t)mon_run(&r, &g_cmd, bad[i]), MON_ERR, bad[i]);
        CHECK(strstr(r.err, "from 1 to 8"), "%s", r.err);
        mon_done(&r);
    }
    virtio_config_read(vd, 0, 4, &v);
    CHECK_U64(v, 5 * 256, "unchanged");
}

static void case_info(struct virtio_dev *vd)
{
    struct mon_req r[3];
    const char *s;
    uint32_t v = 256;
    int timer = g_evl[g_nr_evl - 6].fd;     /* 之后登记的是五个队列 */

    T_CASE("info balloon without a driver answers at once");
    virtio_set_status(vd, 0);
    CHECK_U64((uint64_t)mon_run(&r[0], &g_info, NULL), MON_OK, "no waiting");
    s = mon_done(&r[0]);
    CHECK(strstr(s, "target 3 MiB, actual 8 MiB, of 8 MiB"), "%s", s);
    CHECK(strstr(s, "no driver"), "%s", s);

    T_CASE("info balloon waits for numbers taken after the request");
    drv_start(vd, F_STATS);
    virtio_config_write(vd, 4, 4, &v);
    post_stats("o10", 4, 1ull, -1);
    drv_run(vd, STATS);
    CHECK_U64((uint64_t)mon_run(&r[0], &g_info, NULL), MON_PENDING, "pending");
    CHECK_U64((uint64_t)mon_run(&r[1], &g_info, NULL), MON_PENDING, "a second client");
    CHECK_U64(drv_used(STATS), 1, "one request to the driver");
    CHECK(!r[0].posts && !r[1].posts, "the old numbers are not an answer");
    post_stats("o20", 4, 77ull, 5, 88ull, -1);
    drv_run(vd, STATS);
    CHECK(r[0].posts == 1 && r[1].posts == 1, "%d %d", r[0].posts, r[1].posts);
    r[1].orphan = true;
    CHECK(!*mon_done(&r[1]), "a client that left gets nothing");
    s = mon_done(&r[0]);
    CHECK(strstr(s, "actual 7 MiB"), "%s", s);
    CHECK(strstr(s, "  free-memory          77\n  total-memory         88\n"), "%s", s);

    T_CASE("info balloon when the driver does not answer");
    CHECK_U64((uint64_t)mon_run(&r[0], &g_info, NULL), MON_PENDING, "pending");
    expire_timer(timer);
    CHECK_U64((uint64_t)r[0].posts, 1, "gave up");
    s = mon_done(&r[0]);
    CHECK(strstr(s, "did not answer") && !strstr(s, "free-memory"), "%s", s);
    CHECK_U64((uint64_t)mon_run(&r[0], &g_info, NULL), MON_PENDING, "the next one waits again");
    post_stats("o10", 4, 5ull, -1);
    drv_run(vd, STATS);
    CHECK(strstr(mon_done(&r[0]), "free-memory          5\n"), "a late answer is an answer");

    T_CASE("info balloon when the device is reset or the VM stops");
    mon_run(&r[0], &g_info, NULL);
    virtio_set_status(vd, 0);
    CHECK_U64((uint64_t)r[0].posts, 1, "reset");
    CHECK(strstr(mon_done(&r[0]), "did not answer"), "no numbers");
    drv_start(vd, F_STATS);
    mon_run(&r[0], &g_info, NULL);
    virtio_balloon_stop();
    CHECK_U64((uint64_t)r[0].posts, 1, "stop");
    mon_done(&r[0]);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    g_vm.mem.ram_size = 8 << 20;
    virtio_balloon_init(&g_b, "balloon", true, true);
    g_b.stats_done = stats_done;
    g_b.stats_opaque = &g_fresh;
    drv_attach(&g_b.vd);
    case_identity();
    case_inflate();
    case_deflate();
    case_malformed();
    case_reporting();
    case_config();
    case_stats();
    case_no_device();

    CHECK_U64(attach(&virtio_balloon_mmio_device_type, "X,free-page-reporting=on"), VMM_OK, "attach");
    CHECK(g_bound && (g_bound->dev_features & F_REPORTING) && !(g_bound->dev_features & F_OOM),
          "properties");
    drv_attach(g_bound);
    case_balloon_command(g_bound);
    case_info(g_bound);
    CHECK(attach(&virtio_balloon_pci_device_type, "X,deflate-on-oom=on") != VMM_OK, "a second one");
    CHECK(strstr(g_last_log, "already has a balloon"), "%s", g_last_log);
    return T_SUMMARY();
}
