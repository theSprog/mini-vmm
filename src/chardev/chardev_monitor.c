/* src/chardev/chardev_monitor.c — monitor 的 chardev-add、chardev-remove、info chardev
 *
 * 和 chardev.c 分开放：chardev.c 被单元测试单独链接，那里没有 monitor。
 * 命令在 I/O 线程上运行，可以直接注册和注销 fd。 */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "chardev/chardev.h"

static int cmd_chardev_add(struct mon_req *req, int argc, char **argv)
{
    struct event_loop *loop = mon_req_opaque(req);
    struct chardev *c;
    char *arg = strdup(argv[1]);
    char why[256];
    int r = MON_OK;

    (void)argc;
    if (!arg)
        return mon_err(req, "out of memory");
    vmm_log_capture(why, sizeof(why));
    if (chardev_parse("chardev-add", arg, true, &c) != VMM_OK) {
        free(arg);
        r = mon_err(req, "%s", why[0] ? why : "invalid chardev");
    } else if (chardev_open(c, loop) != VMM_OK) {
        chardev_remove(c);
        r = mon_err(req, "%s", why[0] ? why : "cannot open the chardev");
    }
    vmm_log_capture(NULL, 0);
    return r;
}

static int cmd_chardev_remove(struct mon_req *req, int argc, char **argv)
{
    struct chardev *c = chardev_find(argv[1]);

    (void)argc;
    if (!c)
        return mon_err(req, "chardev '%s' not found", argv[1]);
    if (c->user)
        return mon_err(req, "chardev '%s' is busy (used by %s)", argv[1], c->user);
    /* 终端只有一个，删掉之后 Ctrl-A x 也没了 */
    if (c == chardev_stdio())
        return mon_err(req, "the stdio chardev cannot be removed");
    chardev_remove(c);
    return MON_OK;
}

static int info_chardev(struct mon_req *req, int argc, char **argv)
{
    FILE *f = mon_out(req);
    struct chardev *c;

    (void)argc; (void)argv;
    for (c = chardev_next(NULL); c; c = chardev_next(c))
        fprintf(f, "%s: %s connected=%d user=%s rx %llu tx %llu tx-dropped %llu "
                "connects %llu\n", c->id, c->arg, chardev_connected(c),
                c->user ? c->user : "-", (unsigned long long)c->stats.rx_bytes,
                (unsigned long long)c->stats.tx_bytes,
                (unsigned long long)c->stats.tx_dropped,
                (unsigned long long)c->stats.connects);
    return MON_OK;
}

int chardev_monitor_register(struct monitor *m, struct event_loop *loop)
{
    const struct mon_cmd top[] = {
        { "chardev-add", "TYPE,id=ID[,PROP=VALUE...]", "add a chardev (same syntax as --chardev)",
          1, 1, cmd_chardev_add, loop },
        { "chardev-remove", "ID", "remove a chardev that no device uses",
          1, 1, cmd_chardev_remove, NULL },
    };
    const struct mon_cmd info = {
        "chardev", "", "chardevs with their peers and byte counts", 0, 0, info_chardev, NULL,
    };
    size_t i;
    int r = monitor_register(m, MON_INFO, &info);

    for (i = 0; r == VMM_OK && i < sizeof(top) / sizeof(top[0]); i++)
        r = monitor_register(m, MON_TOP, &top[i]);
    return r;
}
