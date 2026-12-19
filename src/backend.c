/* src/backend.c — --device 对后端的引用，规则见 include/backend.h */
#include <string.h>

#include "vmm.h"
#include "opts.h"
#include "backend.h"
#include "devices/device.h"

static int check_unique_ids(const struct backend_kind *k,
                            struct backend_hdr *const *bes, int nr)
{
    int r = VMM_OK;
    int i, j;

    for (i = 0; i < nr; i++)
        for (j = 0; j < i; j++)
            if (!strcmp(bes[i]->id, bes[j]->id)) {
                vmm_err("%s %s: duplicate id '%s' (also used by %s %s)",
                        k->opt, bes[i]->arg, bes[i]->id,
                        k->opt, bes[j]->arg);
                r = VMM_ERR_INVAL;
            }
    return r;
}

int backend_link(const struct backend_kind *k, struct vmm_device *devs,
                 int nr_devs, struct backend_hdr *const *bes, int nr)
{
    int r = check_unique_ids(k, bes, nr);
    int i, j;

    if (r != VMM_OK)
        return r;

    for (i = 0; i < nr_devs; i++) {
        struct vmm_device *d = &devs[i];
        const char *ref = k->ref(d);
        struct backend_hdr *be = NULL;

        if (!ref)
            continue;
        for (j = 0; j < nr; j++)
            if (!strcmp(bes[j]->id, ref))
                be = bes[j];
        if (!be) {
            vmm_err("--device %s: no %s with id '%s'", d->arg, k->opt, ref);
            r = VMM_ERR_INVAL;
            continue;
        }
        if (be->user) {
            vmm_err("--device %s: %s '%s' is already used by --device %s",
                    d->arg, k->prop, be->id, be->user);
            r = VMM_ERR_INVAL;
            continue;
        }
        be->user = d->arg;
        k->bind(d, be);
    }

    for (i = 0; i < nr; i++)
        if (!bes[i]->user && !k->optional) {
            vmm_err("%s %s: not used by any --device (%s needs %s=%s)",
                    k->opt, bes[i]->arg, k->frontend, k->prop,
                    bes[i]->id);
            r = VMM_ERR_INVAL;
        }
    return r;
}

int backend_check_id(const char *opt, const char *arg, const char *id)
{
    if (opts_id_wellformed(id) && strlen(id) < BACKEND_ID_MAX)
        return VMM_OK;
    vmm_err("%s %s: invalid id '%s' (a letter followed by letters, "
            "digits, '-', '.' or '_', at most %d characters)",
            opt, arg, id, BACKEND_ID_MAX - 1);
    return VMM_ERR_INVAL;
}
