/* 只记录最后一次 attach 交给 transport 的设备。复位的作用范围由用例定义。 */
#ifndef TEST_FAKE_BIND_H
#define TEST_FAKE_BIND_H

#include "vmm.h"
#include "virtio/bind.h"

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

#endif /* TEST_FAKE_BIND_H */
