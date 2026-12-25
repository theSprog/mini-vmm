/* tests/unit/device_test.c — --device 的类型登记、参数解析和挂载
 *
 * 类型由这个文件自己定义，和真实的设备一样用 VMM_DEVICE_TYPE 登记。判据来自
 * include/devices/device.h 写明的约定。
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "reset.h"
#include "devices/device.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_log, sizeof(g_log), fmt, ap);
    va_end(ap);
}

static const char *g_reset_name;
static void (*g_reset_fn)(void *);
static void *g_reset_dev;

int vmm_register_reset(struct vmm_vm *vm, const char *name, void (*fn)(void *), void *opaque)
{
    (void)vm;
    g_reset_name = name;
    g_reset_fn = fn;
    g_reset_dev = opaque;
    return VMM_OK;
}

/* ---- 类型 ---- */

static int g_dev, g_attach_result;
static char g_size[16];
static const struct vmm_device *g_attached;

static int t_create(const struct opts *o, void **dev)
{
    const char *size = opts_get(o, "size");

    if (size && !strcmp(size, "bad"))
        return VMM_ERR_INVAL;
    snprintf(g_size, sizeof(g_size), "%s", size ? size : "(none)");
    *dev = &g_dev;
    return VMM_OK;
}

static int t_attach(const struct vmm_device *d, const struct vmm_attach_ctx *ctx)
{
    (void)ctx;
    g_attached = d;
    return g_attach_result;
}

static void t_reset(void *dev) { (void)dev; }

static struct monitor *g_mon;
static int g_mon_calls, g_mon_result;

static int t_monitor(struct monitor *m)
{
    g_mon = m;
    g_mon_calls++;
    return g_mon_result;
}

static void t_unplug(const struct vmm_device *d) { (void)d; }

static const char *const t_props[] = { "driver", "size", "drive", "netdev", "chardev", "iothreads", NULL };

VMM_DEVICE_TYPE(zeta_type) = {
    .name = "zeta", .desc = "last in the list", .props = t_props,
    .create = t_create, .attach = t_attach, .reset = t_reset, .monitor = t_monitor,
};
VMM_DEVICE_TYPE(alpha_type) = {
    .name = "alpha", .desc = "can be unplugged", .props = t_props,
    .create = t_create, .attach = t_attach, .unplug = t_unplug, .monitor = t_monitor,
};
VMM_DEVICE_TYPE(twin_a_type) = { .name = "twin", .desc = "one", .props = t_props, .create = t_create };
VMM_DEVICE_TYPE(twin_b_type) = { .name = "twin", .desc = "other", .props = t_props, .create = t_create };

/* ---- 用例 ---- */

static struct vmm_device g_d;

static int parse(const char *arg, bool hotplug)
{
    g_log[0] = '\0';
    memset(&g_d, 0, sizeof(g_d));
    return vmm_device_parse(arg, &g_d, hotplug);
}

static void case_help(void)
{
    char *text = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&text, &len);

    T_CASE("help lists every registered type, sorted by name");
    vmm_device_list_types(f);
    fclose(f);
    CHECK(!strcmp(text, "Available --device drivers:\n"
                        "  alpha              can be unplugged\n"
                        "  twin               one\n  twin               other\n"
                        "  zeta               last in the list\n") ||
          !strcmp(text, "Available --device drivers:\n"
                        "  alpha              can be unplugged\n"
                        "  twin               other\n  twin               one\n"
                        "  zeta               last in the list\n"), "%s", text);
    free(text);
}

static void case_parse(void)
{
    T_CASE("properties go to the device, references are kept by name");
    CHECK_U64(parse("zeta,size=7,id=z0,drive=d,netdev=n,chardev=c,iothreads=a:b", false), VMM_OK, "%s", g_log);
    CHECK_PTR(g_d.type, &zeta_type, "type");
    CHECK_PTR(g_d.dev, &g_dev, "device");
    CHECK(!strcmp(g_size, "7"), "size %s", g_size);
    CHECK(!strcmp(g_d.id, "z0") && !strcmp(g_d.drive_id, "d") && !strcmp(g_d.netdev_id, "n") &&
          !strcmp(g_d.chardev_id, "c") && !strcmp(g_d.iothread_ids, "a:b"), "references");
    vmm_device_free_props(&g_d);
    CHECK_U64(parse("driver=alpha", false), VMM_OK, "%s", g_log);
    CHECK_PTR(g_d.type, &alpha_type, "driver= names the type as well");
    CHECK(!g_d.id && !g_d.drive_id && !g_d.netdev_id && !g_d.chardev_id && !g_d.iothread_ids,
          "absent references are NULL");
}

static void case_errors(void)
{
    static const struct { const char *arg, *says; } bad[] = {
        { "size=7",             "missing driver" },
        { "beta",               "unknown driver 'beta'" },
        { "zet",                "unknown driver 'zet'" },
        { "zeta,sise=7",        "sise" },
        { "zeta,id=0a",         "invalid id '0a'" },
        { "twin",               "two device types are named 'twin'" },
    };
    size_t i;

    T_CASE("mistakes are reported before anything is created");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_size[0] = '\0';
        CHECK(parse(bad[i].arg, false) != VMM_OK, "%s: accepted", bad[i].arg);
        CHECK(strstr(g_log, bad[i].says), "%s: %s", bad[i].arg, g_log);
        CHECK(!g_size[0], "%s: created", bad[i].arg);
    }
    CHECK_U64(parse("zeta,id=x,size=bad", false), VMM_ERR_INVAL, "the device refuses");
}

static void case_hotplug(void)
{
    T_CASE("only types with unplug can be added at run time");
    CHECK_U64(parse("alpha,id=a", true), VMM_OK, "%s", g_log);
    vmm_device_free_props(&g_d);
    CHECK_U64(parse("zeta,id=z", true), VMM_ERR_UNSUPPORTED, "zeta");
    CHECK(strstr(g_log, "'zeta' does not support hotplug"), "%s", g_log);
}

static void case_attach(void)
{
    struct vmm_attach_ctx ctx = { 0 };

    T_CASE("attach registers the reset, unless it failed or there is none");
    parse("zeta", false);
    g_attach_result = VMM_ERR_INVAL;
    CHECK_U64(vmm_device_attach(&g_d, &ctx), VMM_ERR_INVAL, "the error is passed on");
    CHECK(!g_reset_fn, "reset registered after a failed attach");
    g_attach_result = VMM_OK;
    CHECK_U64(vmm_device_attach(&g_d, &ctx), VMM_OK, "attach");
    CHECK_PTR(g_attached, &g_d, "the device");
    CHECK(g_reset_fn == t_reset && g_reset_dev == &g_dev && !strcmp(g_reset_name, "zeta"), "reset");
    g_reset_fn = NULL;
    parse("alpha", false);
    CHECK_U64(vmm_device_attach(&g_d, &ctx), VMM_OK, "attach");
    CHECK(!g_reset_fn, "a type without reset");
}

static void case_monitor(void)
{
    struct monitor *const m = (struct monitor *)&g_dev;

    T_CASE("commands shared by two types are registered once, a failure is reported");
    CHECK_U64(vmm_device_monitor_register(m), VMM_OK, "register");
    CHECK_U64((uint64_t)g_mon_calls, 1, "calls");
    CHECK_PTR(g_mon, m, "monitor");
    g_mon_result = VMM_ERR_INVAL;
    CHECK_U64(vmm_device_monitor_register(m), VMM_ERR_INVAL, "the error is passed on");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_help();
    case_parse();
    case_errors();
    case_hotplug();
    case_attach();
    case_monitor();
    return T_SUMMARY();
}
