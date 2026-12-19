/* src/devices/hotplug.c — 运行中的设备表与 device_add / device_del，见 devices/hotplug.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "chardev/chardev.h"
#include "devices/device.h"
#include "devices/hotplug.h"

/* 启动时的设备最多 VMM_MAX_DEVICES 个，运行时再加的受端口数限制，这个上限
 * 只是为了定长存储 */
#define MAX_LIVE 128

struct live {
    struct vmm_device *d;
    bool owned;             /* device_add 分配的，删除时释放 */
};

static struct vmm_attach_ctx g_ctx;
static struct live g_live[MAX_LIVE];
static int g_nr_live;

int vmm_device_check_ids(const struct vmm_device *devs, int nr)
{
    int i, j, r = VMM_OK;

    for (i = 0; i < nr; i++)
        for (j = 0; j < i && devs[i].id; j++)
            if (devs[j].id && !strcmp(devs[i].id, devs[j].id)) {
                vmm_err("--device %s: duplicate id '%s' (also used by --device %s)",
                        devs[i].arg, devs[i].id, devs[j].arg);
                r = VMM_ERR_INVAL;
            }
    return r;
}

int hotplug_init(const struct vmm_attach_ctx *ctx, struct vmm_device *devs, int nr)
{
    int i;

    if (nr > MAX_LIVE)
        return VMM_ERR_INVAL;
    g_ctx = *ctx;
    for (i = 0; i < nr; i++) {
        g_live[i].d = &devs[i];
        g_live[i].owned = false;
    }
    g_nr_live = nr;
    return VMM_OK;
}

static int find(const char *id)
{
    int i;

    for (i = 0; i < g_nr_live; i++)
        if (g_live[i].d->id && !strcmp(g_live[i].d->id, id))
            return i;
    return -1;
}

static void free_device(struct vmm_device *d)
{
    vmm_device_free_props(d);
    free((char *)d->arg);
    free(d);
}

/* 失败原因写进 why，除非之前已经有一条 ERR 日志被 vmm_log_capture 记下：
 * 那条更具体 */
#define FAIL(why, n, ...) \
    do { if (!(why)[0]) snprintf((why), (n), __VA_ARGS__); } while (0)

/* 解析、检查并挂上一个设备 */
static bool add_device(struct vmm_device *d, char *arg, char *why, size_t n)
{
    int r = vmm_device_parse(arg, d, true);

    if (r != VMM_OK) {
        FAIL(why, n, "invalid device");
        return false;
    }
    if (g_nr_live == MAX_LIVE)
        FAIL(why, n, "too many devices (max %d)", MAX_LIVE);
    else if (d->id && find(d->id) >= 0)
        FAIL(why, n, "duplicate id '%s'", d->id);
    /* 可热插拔的类型都没有 netdev=、drive= 属性，create 不会接受；这里只是
     * 防止以后加了这类类型却忘了在运行时解析后端 */
    else if (d->netdev_id || d->drive_id)
        FAIL(why, n, "netdev= and drive= cannot be hot-plugged");
    else if (d->chardev_id && !(d->chr = chardev_claim("device_add", d->chardev_id, arg)))
        FAIL(why, n, "chardev '%s' does not exist or is in use", d->chardev_id);
    else if (vmm_device_attach(d, &g_ctx) == VMM_OK)
        return true;
    else
        FAIL(why, n, "cannot add the device");
    if (d->chr)
        chardev_release(d->chr);
    /* 没有挂上任何东西，unplug 只剩释放 create 分配的状态 */
    d->type->unplug(d);
    return false;
}

static int cmd_device_add(struct mon_req *req, int argc, char **argv)
{
    struct vmm_device *d = calloc(1, sizeof(*d));
    char *arg = strdup(argv[1]);
    char why[256];
    bool ok;

    (void)argc;
    if (!d || !arg) {
        free(d);
        free(arg);
        return mon_err(req, "out of memory");
    }
    vmm_log_capture(why, sizeof(why));
    ok = add_device(d, arg, why, sizeof(why));
    vmm_log_capture(NULL, 0);
    if (!ok) {
        vmm_device_free_props(d);
        free(arg);
        free(d);
        return mon_err(req, "%s", why);
    }
    g_live[g_nr_live].d = d;
    g_live[g_nr_live++].owned = true;
    return MON_OK;
}

static int cmd_device_del(struct mon_req *req, int argc, char **argv)
{
    struct vmm_device *d;
    int i;

    (void)argc;
    i = find(argv[1]);
    if (i < 0)
        return mon_err(req, "device '%s' not found", argv[1]);
    d = g_live[i].d;
    if (!d->type->unplug)
        return mon_err(req, "device '%s' (%s) does not support hot-unplug",
                       argv[1], d->type->name);
    d->type->unplug(d);
    d->dev = NULL;
    if (d->chr)
        chardev_release(d->chr);
    d->chr = NULL;
    if (g_live[i].owned)
        free_device(d);
    else
        vmm_device_free_props(d);   /* id 不再占用 */
    g_live[i] = g_live[--g_nr_live];
    return MON_OK;
}

int hotplug_monitor_register(struct monitor *m)
{
    static const struct mon_cmd cmds[] = {
        { "device_add", "DRIVER[,PROP=VALUE...]",
          "add a device (only types that support hotplug)", 1, 1, cmd_device_add, NULL },
        { "device_del", "ID", "remove a device added with id=", 1, 1, cmd_device_del, NULL },
    };
    size_t i;
    int r;

    for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        r = monitor_register(m, MON_TOP, &cmds[i]);
        if (r != VMM_OK)
            return r;
    }
    return VMM_OK;
}
