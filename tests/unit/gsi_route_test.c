/* tests/unit/gsi_route_test.c — KVM GSI 路由表的拼装和提交
 *
 * 判据来自 Documentation/virt/kvm/api.rst：
 *   KVM_SET_GSI_ROUTING 用传入的表替换整张表，所以每次提交都必须带上
 *     全部条目，基础段（PIC/IOAPIC 引脚）和 MSI 段一条都不能少；
 *   KVM_IRQFD 的 flags 为 0 是挂上，KVM_IRQFD_FLAG_DEASSIGN 是摘下。
 * 另一条判据是表的约定（include/devices/platform/gsi_route.h）：内存里的表就是 KVM
 * 手上的那张。内容没变不提交，提交失败时内存里的表也不变，否则下一次用
 * 同一条消息调进来会被当成“没变”，irqfd 挂到 KVM 从没收到过的路由上。
 *
 * ioctl 换成桩：记下最后一次提交的整张表和提交次数、irqfd 的挂摘，按测试
 * 设定让下一次调用失败。真 KVM 看不到这些中间状态。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/kvm.h>

#include "vmm.h"
#include "devices/platform/gsi_route.h"
#include "harness.h"

int vmm_log_level = 0;
static char g_last_log[256];
void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

#define MAX_ROUTES (GSI_ROUTE_MAX_BASE + GSI_ROUTE_MAX_MSI)

static unsigned g_sets;                         /* 成功的 KVM_SET_GSI_ROUTING 次数 */
static unsigned g_nr;                           /* KVM 手上那张表的条数 */
static struct kvm_irq_routing_entry g_table[MAX_ROUTES];
static char     g_irqfd_log[256];               /* "+gsi/fd" 或 "-gsi/fd"，空格分隔 */
static int      g_fail;                         /* 非 0：下一次 ioctl 失败 */

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    (void)fd;
    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (g_fail) {
        g_fail = 0;
        errno = EINVAL;
        return -1;
    }
    if (req == KVM_SET_GSI_ROUTING) {
        const struct kvm_irq_routing *t = arg;

        g_sets++;
        g_nr = t->nr;
        memcpy(g_table, t->entries, t->nr * sizeof(t->entries[0]));
    } else if (req == KVM_IRQFD) {
        const struct kvm_irqfd *f = arg;
        size_t n = strlen(g_irqfd_log);

        snprintf(g_irqfd_log + n, sizeof(g_irqfd_log) - n, "%s%c%u/%u", n ? " " : "",
                 (f->flags & KVM_IRQFD_FLAG_DEASSIGN) ? '-' : '+', f->gsi, f->fd);
    }
    return 0;
}

static struct vmm_vm g_vm;

/* KVM 手上那张表里 gsi 的条目，没有返回 NULL */
static const struct kvm_irq_routing_entry *kvm_route(unsigned gsi)
{
    unsigned i;

    for (i = 0; i < g_nr; i++)
        if (g_table[i].gsi == gsi)
            return &g_table[i];
    return NULL;
}

static void irqchip_entry(struct kvm_irq_routing_entry *e, unsigned gsi, unsigned chip)
{
    memset(e, 0, sizeof(*e));
    e->gsi = gsi;
    e->type = KVM_IRQ_ROUTING_IRQCHIP;
    e->u.irqchip.irqchip = chip;
    e->u.irqchip.pin = gsi;
}

/* 新表：基础段是 GSI 0-23 各一条 IOAPIC 引脚 */
static void fresh(void)
{
    struct kvm_irq_routing_entry base[24];
    unsigned i;

    gsi_route_destroy(&g_vm);
    memset(&g_vm, 0, sizeof(g_vm));
    g_vm.vm_fd = 3;
    g_sets = 0;
    g_nr = 0;
    g_irqfd_log[0] = 0;
    for (i = 0; i < 24; i++)
        irqchip_entry(&base[i], i, KVM_IRQCHIP_IOAPIC);
    CHECK_U64(gsi_route_create(&g_vm, base, 24), VMM_OK, "create");
}

static bool msi_is(const struct kvm_irq_routing_entry *e, uint64_t addr, uint32_t data)
{
    return e && e->type == KVM_IRQ_ROUTING_MSI && e->u.msi.address_lo == (uint32_t)addr &&
           e->u.msi.address_hi == (uint32_t)(addr >> 32) && e->u.msi.data == data;
}

static void case_create(void)
{
    struct kvm_irq_routing_entry bad[2];

    T_CASE("create: the base segment is committed once, a bad base is refused");
    fresh();
    CHECK_U64(g_sets, 1, "one commit");
    CHECK_U64(g_nr, 24, "24 base entries");
    CHECK(g_vm.gsi != NULL, "vm->gsi set");

    irqchip_entry(&bad[0], 0, KVM_IRQCHIP_IOAPIC);
    irqchip_entry(&bad[1], GSI_ROUTE_MSI_BASE, KVM_IRQCHIP_IOAPIC);
    CHECK_U64(gsi_route_set_base(&g_vm, bad, 2), VMM_ERR_INVAL,
              "a base entry inside the MSI segment is refused");
    CHECK_U64(g_sets, 1, "and nothing committed");
    CHECK_U64(gsi_route_set_base(&g_vm, bad, GSI_ROUTE_MAX_BASE + 1), VMM_ERR_INVAL,
              "too many base entries are refused");

    gsi_route_destroy(&g_vm);
    memset(&g_vm, 0, sizeof(g_vm));
    g_fail = 1;
    CHECK_U64(gsi_route_create(&g_vm, bad, 1), VMM_ERR_SYS, "a failed first commit fails create");
    CHECK(g_vm.gsi == NULL, "and leaves no table behind");
    CHECK(strstr(g_last_log, "KVM_SET_GSI_ROUTING") != NULL, "logged: %s", g_last_log);
}

static void case_msi_alloc(void)
{
    int gsi = 0;
    unsigned i;

    T_CASE("msi_alloc: GSIs from 24 up without a commit, until the segment is full");
    fresh();
    CHECK_U64(gsi_route_msi_alloc(&g_vm), GSI_ROUTE_MSI_BASE, "first GSI");
    CHECK_U64(gsi_route_msi_alloc(&g_vm), GSI_ROUTE_MSI_BASE + 1, "second GSI");
    CHECK_U64(g_sets, 1, "allocating commits nothing");
    for (i = 2; i < GSI_ROUTE_MAX_MSI; i++)
        gsi = gsi_route_msi_alloc(&g_vm);
    CHECK_U64(gsi, GSI_ROUTE_MSI_BASE + GSI_ROUTE_MAX_MSI - 1, "last GSI");
    CHECK_U64(gsi_route_msi_alloc(&g_vm), VMM_ERR_NOMEM, "full");

    gsi_route_destroy(&g_vm);
    CHECK_U64(gsi_route_msi_alloc(&g_vm), VMM_ERR_UNSUPPORTED,
              "no table (no in-kernel irqchip)");
}

static void case_msi_set(void)
{
    int a, b;

    T_CASE("msi_set: every commit carries the whole table, an unchanged message commits nothing");
    fresh();
    a = gsi_route_msi_alloc(&g_vm);
    b = gsi_route_msi_alloc(&g_vm);
    CHECK_U64(gsi_route_msi_set(&g_vm, b, 0xFEE01000u, 0x41), VMM_OK, "set b");
    CHECK_U64(g_sets, 2, "committed");
    CHECK_U64(g_nr, 26, "24 base + 2 MSI entries");
    CHECK(kvm_route(5) && kvm_route(5)->type == KVM_IRQ_ROUTING_IRQCHIP,
          "the base segment is still in KVM's table");
    CHECK(msi_is(kvm_route((unsigned)b), 0xFEE01000u, 0x41), "b routes to its message");
    CHECK(msi_is(kvm_route((unsigned)a), 0, 0), "a is a placeholder MSI route");

    CHECK_U64(gsi_route_msi_set(&g_vm, b, 0xFEE01000u, 0x41), VMM_OK, "same message again");
    CHECK_U64(g_sets, 2, "no commit");
    CHECK_U64(gsi_route_msi_set(&g_vm, b, 0x1FEE02000ull, 0x41), VMM_OK, "new high address");
    CHECK(msi_is(kvm_route((unsigned)b), 0x1FEE02000ull, 0x41), "address_hi committed too");
    CHECK_U64(gsi_route_msi_set(&g_vm, b, 0x1FEE02000ull, 0x42), VMM_OK, "new data");
    CHECK_U64(g_sets, 4, "each change is one commit");

    CHECK_U64(gsi_route_msi_set(&g_vm, b + 1, 0xFEE00000u, 0x20), VMM_ERR_INVAL,
              "an unallocated GSI is refused");
    CHECK_U64(gsi_route_msi_set(&g_vm, 5, 0xFEE00000u, 0x20), VMM_ERR_INVAL,
              "a base GSI is refused");
}

static void case_set_base_keeps_msi(void)
{
    struct kvm_irq_routing_entry base[16];
    unsigned i;
    int gsi;

    T_CASE("set_base: replacing the base segment keeps the MSI routes in KVM's table");
    fresh();
    gsi = gsi_route_msi_alloc(&g_vm);
    gsi_route_msi_set(&g_vm, gsi, 0xFEE00000u, 0x30);
    for (i = 0; i < 16; i++)
        irqchip_entry(&base[i], i, KVM_IRQCHIP_PIC_MASTER);
    CHECK_U64(gsi_route_set_base(&g_vm, base, 16), VMM_OK, "set base");
    CHECK_U64(g_nr, 17, "16 base + 1 MSI");
    CHECK(kvm_route(20) == NULL, "old base entries are gone");
    CHECK(msi_is(kvm_route((unsigned)gsi), 0xFEE00000u, 0x30), "the MSI route survives");
}

static void case_failed_commit(void)
{
    struct kvm_irq_routing_entry base[1];
    int gsi;

    T_CASE("failed commit: the table stays what KVM has, the same request commits on retry");
    fresh();
    gsi = gsi_route_msi_alloc(&g_vm);
    gsi_route_msi_set(&g_vm, gsi, 0xFEE00000u, 0x30);
    g_fail = 1;
    CHECK_U64(gsi_route_msi_set(&g_vm, gsi, 0xFEE01000u, 0x31), VMM_ERR_SYS, "commit fails");
    CHECK_U64(g_vm.gsi->commits, 2, "not counted");
    CHECK_U64(gsi_route_msi_set(&g_vm, gsi, 0xFEE01000u, 0x31), VMM_OK, "retry");
    CHECK(msi_is(kvm_route((unsigned)gsi), 0xFEE01000u, 0x31),
          "the retry reaches KVM instead of being taken as unchanged");

    irqchip_entry(&base[0], 0, KVM_IRQCHIP_IOAPIC);
    g_fail = 1;
    CHECK_U64(gsi_route_set_base(&g_vm, base, 1), VMM_ERR_SYS, "base commit fails");
    CHECK_U64(g_vm.gsi->nr_base, 24, "the old base segment is kept");
    CHECK_U64(gsi_route_msi_set(&g_vm, gsi, 0xFEE02000u, 0x31), VMM_OK, "next MSI commit");
    CHECK_U64(g_nr, 25, "carries the old base, not the refused one");
}

static void case_irqfd(void)
{
    T_CASE("irqfd: assign and deassign flags, failures reported");
    fresh();
    CHECK_U64(gsi_route_irqfd(&g_vm, 24, 7, true), VMM_OK, "assign");
    CHECK_U64(gsi_route_irqfd(&g_vm, 24, 7, false), VMM_OK, "deassign");
    CHECK(!strcmp(g_irqfd_log, "+24/7 -24/7"), "KVM_IRQFD log \"%s\"", g_irqfd_log);
    g_fail = 1;
    CHECK_U64(gsi_route_irqfd(&g_vm, 25, 8, true), VMM_ERR_SYS, "failed assign");
    CHECK(strstr(g_last_log, "KVM_IRQFD assign gsi=25 eventfd=8") != NULL, "logged: %s",
          g_last_log);
}

static void case_report(void)
{
    char buf[256] = "";
    FILE *f;

    T_CASE("report: entry counts and commits");
    fresh();
    gsi_route_msi_set(&g_vm, gsi_route_msi_alloc(&g_vm), 0xFEE00000u, 0x30);
    f = fmemopen(buf, sizeof(buf), "w");
    gsi_route_report(&g_vm, f);
    fclose(f);
    CHECK(!strcmp(buf, "gsi routing: 24 base entries, 1 MSI routes (GSI 24-), 2 commits\n"),
          "report \"%s\"", buf);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_create();
    case_msi_alloc();
    case_msi_set();
    case_set_base_keeps_msi();
    case_failed_commit();
    case_irqfd();
    case_report();
    gsi_route_destroy(&g_vm);
    return T_SUMMARY();
}
