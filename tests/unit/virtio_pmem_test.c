/* tests/unit/virtio_pmem_test.c — virtio 持久内存：配置空间、flush 请求、挂载时的检查
 *
 * 链接真实的 virtio/pmem.c、msgq.c 和 virtio 层，用例扮演驱动，见 virtio_driver.h。磁盘
 * 后端、内存模型和 transport 的绑定是替身，只记下被怎样调用。
 *
 * 判据取自 VirtIO 1.4 第 5.19 节：设备号 27，一个队列，配置空间是 le64 start、le64
 * size；请求是 le32 type（0 是 flush），回复是 le32 ret（0 成功，-1 失败）；flush 完成
 * 之前，此前的写必须已经落盘。取值手工写成数字，不引用头文件里的结构体。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <sys/mman.h>

#include "block/blockdev.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/pmem.h"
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
/* 替身                                                                */
/* ------------------------------------------------------------------ */

#define MIB2 0x200000ull

static unsigned g_flushes, g_done_at_flush;
static int      g_flush_result = VMM_OK, g_add_result = VMM_OK;
static uint8_t *g_mapped;
static struct { uint64_t gpa, size; void *hva; int fd; } g_added;
static struct virtio_dev *g_bound;

/* 记下这时已经还给驱动的请求数：flush 在做的时候，它自己还不能算完成 */
int blk_flush(struct blockdev *bd)
{
    (void)bd;
    g_flushes++;
    g_done_at_flush = drv_used(0);
    return g_flush_result;
}

int blk_map(struct blockdev *bd, void **hva)
{
    g_mapped = mmap(NULL, bd->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *hva = g_mapped;
    return VMM_OK;
}

uint64_t mem_free_gpa(struct vmm_vm *vm) { (void)vm; return 0x240000000ull; }

int mem_add_file(struct vmm_vm *vm, uint64_t gpa, uint64_t size, void *hva, int fd)
{
    (void)vm;
    if (g_add_result == VMM_OK) {
        g_added.gpa = gpa;
        g_added.size = size;
        g_added.hva = hva;
        g_added.fd = fd;
    }
    return g_add_result;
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
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static struct blockdev g_blk = { .size = 0x123400000ull, .fd = 77 };
static struct virtio_pmem g_p;

static void start(void)
{
    drv_start(&g_p.vd, 0);
    g_flushes = 0;
    g_flush_result = VMM_OK;
}

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* 放一条请求：type 写在开头，其余的可读字节是 0xCC */
static struct chain post(const char *spec, uint32_t type)
{
    struct chain c = drv_post(0, spec);

    memcpy(c.out, &type, c.out_len < 4 ? c.out_len : 4);
    return c;
}

static void case_config(void)
{
    uint64_t v[2];

    T_CASE("device type, queues, features and config space");
    CHECK_U64(g_p.vd.device_id, 27, "device ID");
    CHECK_U64(g_p.vd.nr_queues, 1, "one queue");
    drv_check_one_group(&g_p.vd);
    CHECK_U64(g_p.vd.dev_features & 0xffffff, 0, "no device features");
    CHECK_U64(g_p.vd.config_len, 16, "config size");
    memcpy(v, g_p.vd.config, sizeof(v));
    CHECK_U64(v[0], 0x240000000ull, "start");
    CHECK_U64(v[1], 0x123400000ull, "size");
}

static void case_flush(void)
{
    static const char *const shapes[] = { "o4 i4", "o1 o3 i2 i2", "o64 i64" };
    struct chain c;
    unsigned i;

    for (i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        T_CASE(shapes[i]);
        start();
        c = post(shapes[i], 0);
        drv_run(&g_p.vd, 0);
        CHECK_U64(g_flushes, 1, "one flush of the back end");
        CHECK_U64(g_done_at_flush, 0, "not completed before the flush is");
        CHECK_U64(drv_used(0), 1, "completed");
        CHECK_U64(drv_used_len(0, 0), 4, "used length");
        CHECK_U64(le32(c.in), 0, "success");
        CHECK_U64(drv_written_after(&c, 4), 0, "nothing after the response");
        CHECK(g_notify[0] == 1, "%u notifications", g_notify[0]);
    }

    T_CASE("every request is its own flush");
    start();
    for (i = 0; i < 60; i++)            /* 每条两个描述符，队列里有 128 个 */
        post("o4 i4", 0);
    drv_run(&g_p.vd, 0);
    CHECK_U64(g_flushes, 60, "flushes");
    CHECK_U64(g_done_at_flush, 59, "the earlier ones were given back first");
    CHECK_U64(drv_used(0), 60, "completed");
}

static void case_errors(void)
{
    struct chain c;

    T_CASE("the back end cannot flush");
    start();
    g_flush_result = VMM_ERR_SYS;
    c = post("o4 i4", 0);
    drv_run(&g_p.vd, 0);
    CHECK_U64(le32(c.in), 0xffffffffu, "failure is reported");
    CHECK_U64(g_p.vd.status, 0xF, "the device keeps running");
    g_flush_result = VMM_OK;
    c = post("o4 i4", 0);
    drv_run(&g_p.vd, 0);
    CHECK_U64(le32(c.in), 0, "the next one works");

    T_CASE("an unknown request type");
    start();
    c = post("o4 i4", 1);
    drv_run(&g_p.vd, 0);
    CHECK_U64(le32(c.in), 0xffffffffu, "failure is reported");
    CHECK_U64(g_flushes, 0, "no flush");
    CHECK_U64(g_p.vd.status, 0xF, "the device keeps running");
}

static void case_broken(void)
{
    static const char *const shapes[] = { "o3 i4", "o4 i3", "o4", "i4" };
    unsigned i;

    for (i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        T_CASE(shapes[i]);
        start();
        post(shapes[i], 0);
        drv_run(&g_p.vd, 0);
        CHECK(g_p.vd.status & DRV_NEEDS_RESET, "status 0x%x", g_p.vd.status);
        CHECK_U64(g_flushes, 0, "no flush");
    }
}

/* 新建一个设备并挂载在大小为 size 的盘上 */
static int attach(const struct vmm_device_type *type, struct blockdev *blk)
{
    struct vmm_device dev = { .type = type, .arg = "ARG", .blk = blk };
    const struct vmm_attach_ctx ctx = { .vm = &g_vm };
    struct opts o;
    int r;

    g_bound = NULL;
    memset(&g_added, 0, sizeof(g_added));
    if (opts_parse(&o, "--device", "X,drive=d0", "driver") != VMM_OK)
        exit(2);
    CHECK_U64(type->create(&o, &dev.dev), VMM_OK, "create");
    opts_free(&o);
    r = type->attach(&dev, &ctx);
    /* 设备对象按约定不释放，测试里替进程退出收尾 */
    free(dev.dev);
    return r;
}

static void case_attach(void)
{
    static const uint64_t bad[] = { 0, 4096, MIB2 - 4096, MIB2 + 4096, 3 * MIB2 / 2 };
    static const struct vmm_device_type *const types[] = {
        &virtio_pmem_pci_device_type, &virtio_pmem_mmio_device_type,
    };
    struct blockdev blk = { .size = 2 * MIB2, .fd = 77 };
    unsigned i;

    strcpy(blk.id, "d0");
    for (i = 0; i < 2; i++) {
        T_CASE(types[i]->name);
        CHECK_U64(attach(types[i], &blk), VMM_OK, "attach");
        CHECK(g_bound != NULL, "given to the transport");
        CHECK_U64(g_added.gpa, 0x240000000ull, "GPA");
        CHECK_U64(g_added.size, 2 * MIB2, "the whole file");
        CHECK_PTR(g_added.hva, g_mapped, "HVA");
        CHECK_U64(g_added.fd, 77, "file");
        munmap(g_mapped, blk.size);
    }

    T_CASE("sizes the guest cannot hotplug");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        blk.size = bad[i];
        CHECK(attach(types[0], &blk) != VMM_OK, "size %llu", (unsigned long long)bad[i]);
        CHECK(strstr(g_last_log, "multiple of 2 MiB"), "%s", g_last_log);
        CHECK(!g_added.size && !g_bound, "nothing was set up");
    }

    T_CASE("a read-only drive");
    blk.size = MIB2;
    blk.read_only = true;
    CHECK(attach(types[0], &blk) != VMM_OK, "refused");
    CHECK(strstr(g_last_log, "read-only"), "%s", g_last_log);
    CHECK(!g_added.size && !g_bound, "nothing was set up");

    T_CASE("the memory cannot be added");
    blk.read_only = false;
    g_add_result = VMM_ERR_INVAL;
    CHECK(attach(types[0], &blk) != VMM_OK, "fails");
    CHECK(!g_bound, "no device without its memory");
    CHECK(msync(g_mapped, 4096, MS_ASYNC) < 0 && errno == ENOMEM, "the mapping is released");
    g_add_result = VMM_OK;
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    virtio_pmem_init(&g_p, "pmem", &g_blk, 0x240000000ull);
    drv_attach(&g_p.vd);
    case_config();
    case_flush();
    case_errors();
    case_broken();
    case_attach();
    return T_SUMMARY();
}
