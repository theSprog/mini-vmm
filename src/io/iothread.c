/* src/io/iothread.c — --iothread 的解析、引用和启停，见 include/io/iothread.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "devices/device.h"
#include "io/iothread.h"

static const char *const iothread_props[] = { "id", NULL };

int iothread_parse(const char *arg, struct iothread **out)
{
    struct iothread *t;
    const char *id;
    struct opts o;
    int r = opts_parse(&o, "--iothread", arg, NULL);

    if (r != VMM_OK)
        return r;
    r = VMM_ERR_INVAL;
    if (opts_check_keys(&o, iothread_props) != VMM_OK)
        goto out;
    id = opts_require(&o, "id");
    if (!id || backend_check_id("--iothread", arg, id) != VMM_OK)
        goto out;
    t = calloc(1, sizeof(*t));
    if (!t) {
        r = VMM_ERR_NOMEM;
        goto out;
    }
    memcpy(t->id, id, strlen(id) + 1);
    t->arg = arg;
    t->loop.epfd = t->loop.stop_fd = -1;
    *out = t;
    r = VMM_OK;
out:
    opts_free(&o);
    return r;
}

static struct iothread *find(struct iothread *const *its, int nr, const char *id, size_t len)
{
    int i;

    for (i = 0; i < nr; i++)
        if (strlen(its[i]->id) == len && !memcmp(its[i]->id, id, len))
            return its[i];
    return NULL;
}

static bool listed(const struct vmm_device *d, const struct event_loop *loop)
{
    unsigned i;

    for (i = 0; i < d->nr_iothreads; i++)
        if (d->iothreads[i] == loop)
            return true;
    return false;
}

/* 解析一个设备的列表 "io0:io1"。id 里不会有冒号（opts_id_wellformed） */
static int link_device(struct vmm_device *d, struct iothread *const *its, int nr)
{
    const char *p = d->iothread_ids;
    struct iothread *t;
    size_t len;

    /* 不重复，所以不会比线程总数更长 */
    d->iothreads = calloc((size_t)nr + 1, sizeof(d->iothreads[0]));
    if (!d->iothreads)
        return VMM_ERR_NOMEM;
    for (;; p += len + 1) {
        len = strcspn(p, ":");
        t = find(its, nr, p, len);
        if (!t) {
            vmm_err("--device %s: no --iothread with id '%.*s'", d->arg, (int)len, p);
            return VMM_ERR_INVAL;
        }
        if (listed(d, &t->loop)) {
            vmm_err("--device %s: iothread '%s' is listed twice", d->arg, t->id);
            return VMM_ERR_INVAL;
        }
        d->iothreads[d->nr_iothreads++] = &t->loop;
        if (!p[len])
            return VMM_OK;
    }
}

int iothread_link(struct vmm_device *devs, int nr_devs, struct iothread *const *its, int nr)
{
    int i, r = VMM_OK;

    for (i = 0; i < nr; i++)
        if (find(its, i, its[i]->id, strlen(its[i]->id))) {
            vmm_err("--iothread %s: duplicate id '%s'", its[i]->arg, its[i]->id);
            r = VMM_ERR_INVAL;
        }
    for (i = 0; i < nr_devs; i++)
        if (devs[i].iothread_ids && link_device(&devs[i], its, nr) != VMM_OK)
            r = VMM_ERR_INVAL;
    return r;
}

int iothread_init_all(struct iothread *const *its, int nr)
{
    int i, r = VMM_OK;

    for (i = 0; i < nr && r == VMM_OK; i++)
        r = evl_init(&its[i]->loop);
    return r;
}

int iothread_start_all(struct iothread *const *its, int nr)
{
    char name[BACKEND_ID_MAX + 4];
    int i, r = VMM_OK;

    for (i = 0; i < nr && r == VMM_OK; i++) {
        snprintf(name, sizeof(name), "io-%s", its[i]->id);
        r = evl_start(&its[i]->loop, name);
    }
    return r;
}

void iothread_stop_all(struct iothread *const *its, int nr)
{
    int i;

    for (i = 0; i < nr; i++)
        evl_stop(&its[i]->loop);
}

void iothread_destroy_all(struct iothread *const *its, int nr)
{
    int i;

    for (i = 0; i < nr; i++)
        evl_destroy(&its[i]->loop);
}
