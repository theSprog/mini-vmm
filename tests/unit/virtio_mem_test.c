/* tests/unit/virtio_mem_test.c — virtio 内存设备：请求、应答、配置空间、属性和 monitor 命令
 *
 * 链接真实的 virtio/mem.c、mem_device.c、virtio 层和内存模型，用例扮演驱动，见
 * virtio_driver.h。桩只有 KVM 的 ioctl、transport 的挂载和 monitor。
 *
 * 判据取自 VirtIO 1.4 第 5.15 节：设备号 24，一个队列；请求 24 字节：le16 type、6 字节填充、
 * le64 addr、le16 nb_blocks、6 字节填充；应答 10 字节：le16 type、6 字节填充、le16 state；
 * 配置空间依次是 le64 block_size、le16 node_id、6 字节填充、le64 addr、region_size、
 * usable_region_size、plugged_size、requested_size。取值手工写成数字，不引用头文件里的结构体。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>

#include "kvm_wrappers.h"
#include "mem_plug.h"
#include "memory.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/mem.h"
#include "virtio_driver.h"

enum { PLUG, UNPLUG, UNPLUG_ALL, STATE };
enum { ACK, NACK, BUSY, ERROR };
enum { PLUGGED, UNPLUGGED, MIXED };

#define MIB(n) ((uint64_t)(n) << 20)
#define BASE   (5ULL << 30)             /* 4 GiB 以上的第一个 1 GiB 边界之后，见 main */
#define BLK    MIB(4)
#define NBLK   8u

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

int kvm_set_user_memory_region(int vm_fd, uint32_t slot, uint32_t flags, uint64_t gpa,
                               uint64_t size, uint64_t hva)
{
    (void)vm_fd; (void)slot; (void)flags; (void)gpa; (void)size; (void)hva;
    return VMM_OK;
}

static struct virtio_dev *g_bound;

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

/* 整机复位时 transport 先复位设备 */
void virtio_bind_reset(struct virtio_bind *b) { (void)b; virtio_set_status(g_bound, 0); }

/* ------------------------------------------------------------------ */
/* monitor 的替身                                                      */
/* ------------------------------------------------------------------ */

struct mon_req { FILE *f; char *text; size_t len; char err[256]; };

static struct mon_cmd g_cmd, g_info;

FILE *mon_out(struct mon_req *r) { return r->f; }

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

/* 执行 "virtio-mem id mib"，或者 id 是 NULL 时执行 "info virtio-mem"。返回输出或者错误 */
static const char *mon(const char *id, const char *mib)
{
    static char text[1024];
    char name[] = "virtio-mem", *argv[] = { name, (char *)id, (char *)mib };
    struct mon_req r = { 0 };
    int rc;

    r.f = open_memstream(&r.text, &r.len);
    rc = id ? g_cmd.fn(&r, 3, argv) : g_info.fn(&r, 1, argv);
    fclose(r.f);
    snprintf(text, sizeof(text), "%s", rc == MON_OK ? r.text : r.err);
    free(r.text);
    return text;
}

/* ------------------------------------------------------------------ */
/* 驱动                                                                */
/* ------------------------------------------------------------------ */

static struct virtio_mem g_m;
static int               g_refuse;      /* 内存监听者拒绝插上 */

static int changed(void *opaque, uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    (void)opaque; (void)gpa; (void)len; (void)block; (void)plugged;
    return g_refuse ? VMM_ERR_SYS : VMM_OK;
}

/* 发一个请求，应答一共 10 字节；返回应答的类型，state 非空时放 state 字段 */
static unsigned ask_state(unsigned type, uint64_t addr, uint16_t n, unsigned *state)
{
    struct chain c = drv_post(0, "o24 i10");
    uint16_t t = (uint16_t)type, used = drv_used(0), rt, st;

    memset(c.out, 0xEE, 24);            /* 填充的内容不能有影响 */
    memcpy(c.out, &t, 2);
    memcpy(c.out + 8, &addr, 8);
    memcpy(c.out + 16, &n, 2);
    drv_run(&g_m.vd, 0);
    CHECK_U64(drv_used(0), (uint16_t)(used + 1), "completed");
    CHECK_U64(drv_used_len(0, used), 10, "used length");
    CHECK_U64(drv_written_after(&c, 10), 0, "nothing beyond the response");
    memcpy(&rt, c.in, 2);
    memcpy(&st, c.in + 8, 2);
    if (state)
        *state = st;
    return rt;
}

static unsigned ask(unsigned type, uint64_t addr, uint16_t n)
{
    return ask_state(type, addr, n, NULL);
}

static uint64_t blk(unsigned i) { return BASE + i * BLK; }

static uint64_t cfg64(unsigned off)
{
    uint64_t v = 0;

    virtio_config_read(&g_m.vd, off, 8, &v);
    return v;
}

#define PLUGGED_SIZE() cfg64(40)

/* 从没有插任何块、目标是 mib 的状态开始 */
static void start(unsigned mib)
{
    g_refuse = 0;
    virtio_mem_system_reset(&g_m);
    virtio_mem_request(&g_m, MIB(mib));
    drv_start(&g_m.vd, 1 << 1);        /* UNPLUGGED_INACCESSIBLE */
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void case_identity(void)
{
    T_CASE("device type, queue, features and config space");
    CHECK_U64(g_m.vd.device_id, 24, "device ID");
    CHECK_U64(g_m.vd.nr_queues, 1, "queues");
    CHECK_U64(g_m.vd.config_len, 56, "config size");
    CHECK_U64(g_m.vd.dev_features, 1 << 1, "UNPLUGGED_INACCESSIBLE");
    CHECK_U64(cfg64(0), BLK, "block_size");
    CHECK_U64(cfg64(8), 0, "node_id and padding");
    CHECK_U64(cfg64(16), BASE, "addr");
    CHECK_U64(cfg64(24), NBLK * BLK, "region_size");
    CHECK_U64(cfg64(32), NBLK * BLK, "usable_region_size");
    CHECK_U64(cfg64(40), 0, "plugged_size");
    CHECK_U64(cfg64(48), BLK, "requested_size");
}

static void case_requests(void)
{
    unsigned st = 99;
    void *p;

    T_CASE("plug, state, unplug");
    start(32);
    CHECK_U64(ask(PLUG, blk(1), 3), ACK, "plug three blocks");
    CHECK_U64(PLUGGED_SIZE(), 3 * BLK, "plugged_size");
    CHECK(gpa_to_hva(&g_vm, blk(1), 3 * BLK, &p) == GPA_OK, "the guest can use them");
    CHECK_U64(g_notify[0], 1, "one interrupt");
    CHECK_U64(g_notify_config, 0, "no config interrupt for plugged_size");

    CHECK_U64(ask_state(STATE, blk(1), 3, &st), ACK, "state");
    CHECK_U64(st, PLUGGED, "all plugged");
    CHECK_U64(ask_state(STATE, blk(4), 4, &st), ACK, "state");
    CHECK_U64(st, UNPLUGGED, "all unplugged");
    CHECK_U64(ask_state(STATE, blk(3), 2, &st), ACK, "state");
    CHECK_U64(st, MIXED, "both");

    CHECK_U64(ask(UNPLUG, blk(2), 1), ACK, "unplug the middle");
    CHECK_U64(PLUGGED_SIZE(), 2 * BLK, "plugged_size");
    CHECK(gpa_to_hva(&g_vm, blk(2), 1, &p) != GPA_OK, "the guest cannot use it");
    CHECK_U64(ask(UNPLUG_ALL, 0, 0), ACK, "unplug all, the arguments mean nothing");
    CHECK_U64(PLUGGED_SIZE(), 0, "plugged_size");
    CHECK_U64(ask(UNPLUG_ALL, 0, 0), ACK, "and again, with nothing plugged");
}

static void case_errors(void)
{
    static const struct { const char *name; uint64_t addr; uint16_t n; } bad[] = {
        { "no blocks",                 BASE,                      0 },
        { "address inside a block",    BASE + MIB(2),             1 },
        { "below the region",          BASE - BLK,                1 },
        { "starts below",              BASE - BLK,                2 },
        { "behind the region",         BASE + NBLK * BLK,         1 },
        { "ends behind",               BASE + (NBLK - 1) * BLK,   2 },
        { "too many blocks",           BASE,                      0xffff },
        { "the end wraps around 2^64", 0 - BLK,                   2 },
    };
    static const unsigned types[] = { PLUG, UNPLUG, STATE };
    unsigned i, t;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        T_CASE(bad[i].name);
        start(32);
        for (t = 0; t < 3; t++)
            CHECK_U64(ask(types[t], bad[i].addr, bad[i].n), ERROR, "request type %u", types[t]);
        CHECK_U64(PLUGGED_SIZE(), 0, "nothing plugged");
        CHECK_U64(g_m.vd.status, 0xF, "the device keeps running");
    }

    T_CASE("blocks in the wrong state: nothing happens to any of them");
    start(32);
    CHECK_U64(ask(PLUG, blk(2), 1), ACK, "plug");
    CHECK_U64(ask(PLUG, blk(2), 1), ERROR, "plug a plugged one");
    CHECK_U64(ask(PLUG, blk(1), 2), ERROR, "one of two is plugged");
    CHECK_U64(ask(UNPLUG, blk(2), 2), ERROR, "one of two is not");
    CHECK_U64(ask(UNPLUG, blk(3), 1), ERROR, "unplug an unplugged one");
    CHECK_U64(PLUGGED_SIZE(), BLK, "still one");
    CHECK_U64(ask(4, blk(3), 1), ERROR, "a type that does not exist");
    CHECK_U64(ask(0x100, blk(3), 1), ERROR, "the type has 16 bits");

    T_CASE("the last block can be used");
    CHECK_U64(ask(PLUG, blk(NBLK - 1), 1), ACK, "plug");
    CHECK_U64(ask(UNPLUG, blk(NBLK - 1), 1), ACK, "unplug");
}

static void case_limits(void)
{
    T_CASE("never more than requested_size");
    start(12);
    CHECK_U64(ask(PLUG, blk(0), 4), NACK, "four blocks for three");
    CHECK_U64(PLUGGED_SIZE(), 0, "nothing plugged");
    CHECK_U64(ask(PLUG, blk(0), 3), ACK, "exactly as much");
    CHECK_U64(ask(PLUG, blk(5), 1), NACK, "one more");
    virtio_mem_request(&g_m, MIB(4));
    CHECK_U64(PLUGGED_SIZE(), 3 * BLK, "asking for less takes nothing away");
    CHECK_U64(ask(PLUG, blk(5), 1), NACK, "nor allows more");
    CHECK_U64(ask(UNPLUG, blk(0), 3), ACK, "the driver may go below");
    CHECK_U64(ask(PLUG, blk(5), 1), ACK, "and come back up");

    T_CASE("the host cannot do it now: BUSY, and it works later");
    start(32);
    g_refuse = 1;
    CHECK_U64(ask(PLUG, blk(0), 1), BUSY, "refused");
    CHECK_U64(PLUGGED_SIZE(), 0, "nothing plugged");
    g_refuse = 0;
    CHECK_U64(ask(PLUG, blk(0), 1), ACK, "later");
}

static void case_config(void)
{
    uint64_t v = ~0ull;
    unsigned gen;

    T_CASE("a new requested_size: config interrupt and generation");
    start(8);
    gen = g_m.vd.config_generation;
    virtio_mem_request(&g_m, MIB(16));
    CHECK_U64(cfg64(48), MIB(16), "requested_size");
    CHECK_U64(g_notify_config, 1, "the driver is told");
    CHECK((uint8_t)(gen + 1) == g_m.vd.config_generation, "generation");

    T_CASE("the driver cannot write the config space");
    virtio_config_write(&g_m.vd, 40, 8, &v);
    virtio_config_write(&g_m.vd, 48, 8, &v);
    CHECK_U64(cfg64(40), 0, "plugged_size");
    CHECK_U64(cfg64(48), MIB(16), "requested_size");

    T_CASE("a device reset keeps the blocks, a system reset does not");
    CHECK_U64(ask(PLUG, blk(1), 2), ACK, "plug");
    drv_start(&g_m.vd, 0);
    CHECK_U64(PLUGGED_SIZE(), 2 * BLK, "the next driver sees them");
    CHECK_U64(ask(UNPLUG, blk(1), 1), ACK, "and can unplug them, without the feature too");
    virtio_mem_system_reset(&g_m);
    CHECK_U64(PLUGGED_SIZE(), 0, "a system starts without");
    CHECK_U64(cfg64(48), MIB(16), "what the host wants stays");
}

static void case_malformed(void)
{
    static const char *const bad[] = { "o24", "o23 i10", "o24 i9", "i10", "o8 o8 i10" };
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct chain c;

        T_CASE(bad[i]);
        start(32);
        c = drv_post(0, bad[i]);
        if (c.out_len)
            memset(c.out, 0, c.out_len);
        drv_run(&g_m.vd, 0);
        CHECK(g_m.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_m.vd.status);
        CHECK_U64(PLUGGED_SIZE(), 0, "nothing plugged");
    }

    T_CASE("any split into descriptors is fine");
    start(32);
    {
        static const uint8_t req[24] = { [8] = 0, [12] = 1, [11] = 0x40, [16] = 1 };
        struct chain c = drv_post(0, "o1 o9 o14 i3 i7");

        memcpy(c.out, req, 24);         /* addr = 0x1_4000_0000 */
        drv_run(&g_m.vd, 0);
        CHECK(c.in[0] == ACK && c.in[1] == 0, "response 0x%x", c.in[0]);
        CHECK_U64(PLUGGED_SIZE(), BLK, "plugged");
    }

    T_CASE("many requests at once are all answered, in order");
    start(32);
    {
        struct chain c[64];             /* 每个用两个描述符，队列正好满 */

        for (i = 0; i < 64; i++) {
            uint64_t addr = blk(3);
            uint16_t head[4] = { (uint16_t)(i % 2 ? UNPLUG : PLUG) }, n = 1;

            c[i] = drv_post(0, "o24 i10");
            memcpy(c[i].out, head, 8);
            memcpy(c[i].out + 8, &addr, 8);
            memcpy(c[i].out + 16, &n, 2);
        }
        drv_run(&g_m.vd, 0);
        CHECK_U64(drv_used(0), 64, "completed");
        for (i = 0; i < 64; i++)
            CHECK(c[i].in[0] == ACK, "request %u: %u", i, c[i].in[0]);
    }
}

/* ------------------------------------------------------------------ */
/* --device 和 monitor                                                 */
/* ------------------------------------------------------------------ */

static struct vmm_device g_dev[2];

static int create(const struct vmm_device_type *type, const char *props, struct vmm_device *dev)
{
    struct opts o;
    int r;

    g_last_log[0] = 0;
    *dev = (struct vmm_device){ .type = type, .arg = "ARG" };
    if (opts_parse(&o, "--device", props, "driver") != VMM_OK)
        exit(2);
    r = type->create(&o, &dev->dev);
    dev->id = strdup(opts_get(&o, "id") ? opts_get(&o, "id") : "");
    opts_free(&o);
    return r;
}

static void case_properties(void)
{
    static const struct { const char *props, *says; } bad[] = {
        { "X,size=128M", "id" },
        { "X,id=m", "size" },
        { "X,id=m,size=0", "must not be 0" },
        { "X,id=m,size=12Q", "size" },
        { "X,id=m,size=129M", "multiples of block-size" },
        { "X,id=m,size=128M,requested-size=3M", "multiples of block-size" },
        { "X,id=m,size=128M,requested-size=130M", "larger than size" },
        { "X,id=m,size=128M,block-size=1M", "at least 2 MiB" },
        { "X,id=m,size=126M,block-size=6M", "power of two" },
        { "X,id=m,size=128M,block-size=0", "power of two" },
    };
    struct vmm_device dev;
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        T_CASE(bad[i].props);
        CHECK(create(&virtio_mem_pci_device_type, bad[i].props, &dev) != VMM_OK, "accepted");
        CHECK(strstr(g_last_log, bad[i].says), "log: %s", g_last_log);
        free((char *)dev.id);
    }

    T_CASE("a size that Linux cannot use completely");
    CHECK_U64(create(&virtio_mem_pci_device_type, "X,id=m,size=200M", &dev), VMM_OK, "accepted");
    CHECK(strstr(g_last_log, "128 MiB"), "log: %s", g_last_log);
    free(dev.dev);
    free((char *)dev.id);
}

static void case_devices(void)
{
    const struct vmm_attach_ctx ctx = { .vm = &g_vm };
    struct virtio_mem *a, *b;

    T_CASE("two devices, each behind the memory before it");
    CHECK(strstr(mon(NULL, NULL), "no virtio-mem device"), "none yet");
    CHECK_U64(create(&virtio_mem_pci_device_type, "X,id=a,size=128M,requested-size=16M",
                     &g_dev[0]), VMM_OK, "create a");
    CHECK_U64(g_dev[0].type->attach(&g_dev[0], &ctx), VMM_OK, "attach a");
    a = (struct virtio_mem *)g_bound;
    CHECK_U64(create(&virtio_mem_mmio_device_type, "X,id=b,size=4G,block-size=2G", &g_dev[1]),
              VMM_OK, "create b");
    CHECK_U64(g_dev[1].type->attach(&g_dev[1], &ctx), VMM_OK, "attach b");
    b = (struct virtio_mem *)g_bound;
    CHECK_U64(a->slot->gpa, 6ULL << 30, "a behind the region of the test");
    CHECK_U64(b->slot->gpa, 8ULL << 30, "b at a multiple of its block size");
    CHECK(!strcmp(mon(NULL, NULL),
                  "  a: requested 16 MiB, plugged 0 MiB, of 128 MiB in blocks of 2 MiB at GPA "
                  "0x180000000\n"
                  "  b: requested 0 MiB, plugged 0 MiB, of 4096 MiB in blocks of 2048 MiB at GPA "
                  "0x200000000\n"), "%s", mon(NULL, NULL));

    T_CASE("the monitor command");
    CHECK(!*mon("b", "2048"), "accepted");
    CHECK_U64(le64toh(b->cfg.requested_size), 2ULL << 30, "b");
    CHECK_U64(le64toh(a->cfg.requested_size), MIB(16), "a is left alone");
    CHECK(!*mon("a", "128"), "all of it");
    CHECK(!*mon("a", "0"), "nothing");
    CHECK(!strcmp(mon("a", "3"), "virtio-mem: '3' is not a multiple of 2 MiB from 0 to 128"),
          "%s", mon("a", "3"));
    CHECK(strstr(mon("a", "130"), "from 0 to 128"), "too much");
    CHECK(strstr(mon("a", "-2"), "'-2' is not"), "negative");
    CHECK(strstr(mon("a", "2x"), "'2x' is not"), "garbage behind the number");
    CHECK(strstr(mon("a", "18446744073709551618"), "is not"), "overflow");
    CHECK(strstr(mon("c", "2"), "no virtio-mem device 'c'"), "unknown device");
    CHECK_U64(le64toh(a->cfg.requested_size), 0, "errors change nothing");

    T_CASE("system reset through the device type");
    drv_attach(&b->vd);
    CHECK_U64(mem_plug(&g_vm, b->slot->gpa, 2ULL << 30), VMM_OK, "plug");
    CHECK(strstr(mon(NULL, NULL), "b: requested 2048 MiB, plugged 2048 MiB"), "%s", mon(NULL, NULL));
    g_dev[1].type->reset(g_dev[1].dev);
    CHECK(strstr(mon(NULL, NULL), "b: requested 2048 MiB, plugged 0 MiB"), "%s", mon(NULL, NULL));
}

int main(int argc, char **argv)
{
    static struct mem_listener l = { .changed = changed };

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    g_vm.vm_fd = -1;
    /* 用例的环和 buffer 在 virtio_driver.h 的数组里，这里的 RAM 只用来占住地址 */
    if (mem_init(&g_vm, MIB(16)) != VMM_OK ||
        mem_plug_add(&g_vm, BASE, NBLK * BLK, BLK) != VMM_OK) {
        printf("no memory: %s\n", g_last_log);
        return 2;
    }
    mem_add_listener(&g_vm, &l);
    virtio_mem_init(&g_m, "mem", &g_vm, BASE, BLK);
    drv_attach(&g_m.vd);
    CHECK_U64((uint64_t)virtio_mem_pci_device_type.monitor(NULL), VMM_OK, "register");

    case_identity();
    case_requests();
    case_errors();
    case_limits();
    case_config();
    case_malformed();
    case_properties();
    case_devices();
    free((char *)g_dev[0].id);
    free((char *)g_dev[1].id);
    mem_destroy(&g_vm);
    return T_SUMMARY();
}
