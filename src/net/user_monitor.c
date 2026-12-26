/* src/net/user_monitor.c — 用户态网络的 monitor 命令，见 include/net/user.h
 *
 * 命令在主循环上运行，协议栈可能在别的线程上：处理函数只把事情交过去，回复等做完了再写。
 */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "net/user.h"

struct command {
    struct user_job job;        /* 第一个成员 */
    struct mon_req *req;
    struct user_forward_rule rule;
    int           (*forward)(struct netdev_user *u, const struct user_forward_rule *r);
    bool            ok;
    char            why[256];   /* 失败的原因 */
    char           *text;       /* 要输出的正文 */
    size_t          len;
};

static int command_finish(struct mon_req *req)
{
    struct command *c = mon_req_defer_opaque(req);
    int r = MON_OK;

    if (!c->ok)
        r = mon_err(req, "%s", c->why[0] ? c->why : "failed");
    else if (c->text)
        fwrite(c->text, 1, c->len, mon_out(req));
    free(c->text);
    free(c);
    return r;
}

/* 交给 id 的线程去做，NULL 表示唯一的那一个。c 从此归这里 */
static int submit(struct mon_req *req, struct command *c, const char *id)
{
    struct netdev_user *u = netdev_user_find(id);

    if (!u) {
        free(c);
        return id ? mon_err(req, "no --netdev user with id '%s'", id)
                  : mon_err(req, "name the netdev: there is not exactly one of type user");
    }
    c->req = req;
    mon_req_defer(req, command_finish, c);
    netdev_user_submit(u, &c->job);
    return MON_PENDING;
}

/* ------------------------------------------------------------------ */
/* hostfwd_add、hostfwd_remove                                         */
/* ------------------------------------------------------------------ */

static void run_forward(struct user_job *j, struct netdev_user *u)
{
    struct command *c = (struct command *)j;

    vmm_log_capture(c->why, sizeof(c->why));
    c->ok = c->forward(u, &c->rule) == VMM_OK;
    vmm_log_capture(NULL, 0);
    if (!c->ok && !c->why[0])
        snprintf(c->why, sizeof(c->why), "no such hostfwd");
    mon_req_post(c->req);
}

static int forward_command(struct mon_req *req, int argc, char **argv,
                           int (*parse)(const char *, const char *, struct user_forward_rule *),
                           int (*forward)(struct netdev_user *, const struct user_forward_rule *))
{
    struct command *c = calloc(1, sizeof(*c));
    int r;

    if (!c)
        return mon_err(req, "out of memory");
    vmm_log_capture(c->why, sizeof(c->why));
    r = parse(argv[0], argv[argc - 1], &c->rule);
    vmm_log_capture(NULL, 0);
    if (r != VMM_OK) {
        r = mon_err(req, "%s", c->why);
        free(c);
        return r;
    }
    c->job.run = run_forward;
    c->forward = forward;
    return submit(req, c, argc == 3 ? argv[1] : NULL);
}

static int cmd_hostfwd_add(struct mon_req *req, int argc, char **argv)
{
    return forward_command(req, argc, argv, user_forward_parse, netdev_user_forward_add);
}

static int cmd_hostfwd_remove(struct mon_req *req, int argc, char **argv)
{
    return forward_command(req, argc, argv, user_forward_parse_host, netdev_user_forward_remove);
}

/* ------------------------------------------------------------------ */
/* info usernet                                                        */
/* ------------------------------------------------------------------ */

static void run_report(struct user_job *j, struct netdev_user *u)
{
    struct command *c = (struct command *)j;
    FILE *f = open_memstream(&c->text, &c->len);

    if (f)
        netdev_user_report(u, f);
    c->ok = f && fclose(f) == 0;
    mon_req_post(c->req);
}

static int info_usernet(struct mon_req *req, int argc, char **argv)
{
    struct command *c = calloc(1, sizeof(*c));

    if (!c)
        return mon_err(req, "out of memory");
    c->job.run = run_report;
    return submit(req, c, argc == 2 ? argv[1] : NULL);
}

int user_monitor_register(struct monitor *m)
{
    static const struct mon_cmd top[] = {
        { "hostfwd_add", "[NETDEV] (tcp|udp):[HOSTADDR]:HOSTPORT-[GUESTADDR]:GUESTPORT",
          "forward a port of the host to the guest", 1, 2, cmd_hostfwd_add, NULL },
        { "hostfwd_remove", "[NETDEV] (tcp|udp):[HOSTADDR]:HOSTPORT",
          "stop forwarding, open connections go on", 1, 2, cmd_hostfwd_remove, NULL },
    };
    static const struct mon_cmd info = {
        "usernet", "[NETDEV]", "forwards, connections, flows and counters of --netdev user",
        0, 1, info_usernet, NULL,
    };
    size_t i;
    int r = monitor_register(m, MON_INFO, &info);

    for (i = 0; r == VMM_OK && i < sizeof(top) / sizeof(top[0]); i++)
        r = monitor_register(m, MON_TOP, &top[i]);
    return r;
}
