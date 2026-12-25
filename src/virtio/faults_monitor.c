/* src/virtio/faults_monitor.c — monitor 的 virtio-fault、info virtio-fault
 *
 * 和 faults.c 分开放：faults.c 被单元测试单独链接，那里没有 monitor。 */
#include <string.h>

#include "vmm.h"
#include "monitor.h"
#include "opts.h"
#include "virtio/bind.h"
#include "virtio/faults.h"

static const char *const fault_props[] = {
    "seed", "delay", "batch", "reorder", "irq-delay", "irq-extra", "config", "at", "do", "stall",
    "wrong", "log", NULL
};

/* key 的值在 names 里的下标，没有给时是 0 */
static int parse_choice(const struct opts *o, const char *key, const char *const *names, unsigned n,
                        unsigned *out)
{
    const char *v = opts_get(o, key);
    unsigned i;

    *out = 0;
    if (!v)
        return VMM_OK;
    for (i = 0; i < n; i++)
        if (!strcmp(v, names[i])) {
            *out = i;
            return VMM_OK;
        }
    vmm_err("%s=%s: unknown, see 'help'", key, v);
    return VMM_ERR_INVAL;
}

static int parse_choices(const struct opts *o, struct virtio_fault_config *c)
{
    static const char *const actions[] = { "nothing", "irq", "config", "release" };
    static const char *const wrongs[] = { "nothing", "len", "id", "repeat" };
    unsigned action, wrong;

    if (parse_choice(o, "do", actions, 4, &action) != VMM_OK ||
        parse_choice(o, "wrong", wrongs, 4, &wrong) != VMM_OK)
        return VMM_ERR_INVAL;
    c->action = (enum virtio_fault_action)action;
    c->wrong = (enum virtio_fault_wrong)wrong;
    return VMM_OK;
}

/* c->log 指向 o 里的字符串 */
static int parse(const struct opts *o, struct virtio_fault_config *c)
{
    const unsigned max_us = VIRTIO_FAULT_MAX_DELAY_US;
    unsigned seed;

    memset(c, 0, sizeof(*c));
    if (opts_check_keys(o, fault_props) != VMM_OK ||
        opts_get_uint(o, "seed", 0, UINT32_MAX, 1, &seed) != VMM_OK ||
        opts_get_uint(o, "delay", 0, max_us, 0, &c->delay_us) != VMM_OK ||
        opts_get_uint(o, "batch", 0, UINT32_MAX, 0, &c->batch) != VMM_OK ||
        opts_get_bool(o, "reorder", false, &c->reorder) != VMM_OK ||
        opts_get_uint(o, "irq-delay", 0, max_us, 0, &c->irq_delay_us) != VMM_OK ||
        opts_get_uint(o, "irq-extra", 0, 100, 0, &c->irq_extra) != VMM_OK ||
        opts_get_uint(o, "config", 0, 100, 0, &c->config) != VMM_OK ||
        opts_get_uint(o, "at", 1, UINT32_MAX, 0, &c->at) != VMM_OK ||
        opts_get_uint(o, "stall", 0, max_us, 0, &c->stall_us) != VMM_OK ||
        parse_choices(o, c) != VMM_OK)
        return VMM_ERR_INVAL;
    if (!c->at && (c->action != VIRTIO_FAULT_NOTHING || c->stall_us)) {
        vmm_err("do= and stall= say what happens at the register access at=, which is missing");
        return VMM_ERR_INVAL;
    }
    c->seed = seed;
    c->log = opts_get(o, "log");
    return VMM_OK;
}

static int start(struct vmm_vm *vm, struct virtio_dev *vd, const char *arg)
{
    struct virtio_fault_config c;
    struct opts o;
    int r = opts_parse(&o, "virtio-fault", arg, NULL);

    if (r != VMM_OK)
        return r;
    r = parse(&o, &c);
    if (r == VMM_OK) {
        lock_take(&vm->io_lock);
        r = virtio_faults_start(vd, &c);
        lock_release(&vm->io_lock);
    }
    opts_free(&o);
    return r;
}

static int cmd_virtio_fault(struct mon_req *req, int argc, char **argv)
{
    struct vmm_vm *vm = mon_req_opaque(req);
    struct virtio_dev *vd = virtio_bind_find(argv[1]);
    char why[256];
    int r;

    (void)argc;
    if (!vd)
        return mon_err(req, "there is no virtio device with id '%s'", argv[1]);
    if (!strcmp(argv[2], "off")) {
        lock_take(&vm->io_lock);
        virtio_faults_stop(vd);
        lock_release(&vm->io_lock);
        return MON_OK;
    }
    vmm_log_capture(why, sizeof(why));
    r = start(vm, vd, argv[2]);
    vmm_log_capture(NULL, 0);
    return r == VMM_OK ? MON_OK : mon_err(req, "%s", why[0] ? why : "out of memory");
}

static int info_virtio_fault(struct mon_req *req, int argc, char **argv)
{
    struct vmm_vm *vm = mon_req_opaque(req);

    (void)argc; (void)argv;
    lock_take(&vm->io_lock);
    virtio_faults_report(mon_out(req));
    lock_release(&vm->io_lock);
    return MON_OK;
}

int virtio_faults_monitor_register(struct monitor *m, struct vmm_vm *vm)
{
    const struct mon_cmd cmd = {
        "virtio-fault", "ID off|KEY=VALUE[,...]",
        "make a virtio device slow, out of order or noisy within the spec: seed, delay (us), "
        "batch, reorder=on, irq-delay (us), irq-extra (%), config (%), log=FILE; at=N "
        "do=irq|config|release stall=US acts once, at the driver's N-th register access; "
        "wrong=len|id|repeat breaks the spec once, to see what the driver checks",
        2, 2, cmd_virtio_fault, vm,
    };
    const struct mon_cmd info = {
        "virtio-fault", "", "what virtio-fault has done to each device so far",
        0, 0, info_virtio_fault, vm,
    };
    int r = monitor_register(m, MON_TOP, &cmd);

    return r == VMM_OK ? monitor_register(m, MON_INFO, &info) : r;
}
