/* src/vhost/user_dev.c — 整台设备交给 vhost-user 后端，见 include/vhost/user_dev.h */
#include <linux/virtio_config.h>

#include "vmm.h"
#include "vhost/user_dev.h"

static struct vhost_user *to_vu(struct virtio_dev *vd)
{
    return &((struct vhost_user_dev *)vd)->vu;
}

/* ------------------------------------------------------------------ */
/* virtio_dev_ops                                                      */
/* ------------------------------------------------------------------ */

static bool dev_accept_features(struct virtio_dev *vd, uint64_t features)
{
    struct vhost_user *vu = to_vu(vd);

    if (vu->dead) {
        vmm_guest_warn("%s: FEATURES_OK refused: the vhost-user back end %s is gone", vd->name,
                       vu->path);
        return false;
    }
    return vhost_user_set_features(vu, features) == VMM_OK;
}

static void dev_driver_ok(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        if (vd->queues[qi].enabled && vhost_user_ring_start(to_vu(vd), qi, true) != VMM_OK) {
            virtio_device_error(vd, "the vhost-user back end did not take a ring");
            return;
        }
}

static void dev_reset(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        vhost_user_ring_stop(to_vu(vd), qi);
}

static void dev_irq_routing_changed(struct virtio_dev *vd)
{
    vhost_user_irq_routing_changed(to_vu(vd));
}

static const struct virtio_dev_ops dev_ops = {
    .accept_features     = dev_accept_features,
    .driver_ok           = dev_driver_ok,
    .reset               = dev_reset,
    .irq_routing_changed = dev_irq_routing_changed,
};

static void dev_lost(struct vhost_user *vu)
{
    virtio_device_error(vu->vd, "the vhost-user back end is gone");
}

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

static int choose_queues(struct vhost_user_dev *d, unsigned fixed, unsigned want, unsigned nr_vcpus)
{
    const char *name = d->vd.name, *path = d->vu.path;
    uint64_t max;

    if (vhost_user_max_queues(&d->vu, &max) != VMM_OK)
        return VMM_ERR_SYS;
    if (max <= fixed) {
        vmm_err("%s: the vhost-user back end %s has %llu queues, the device needs at least %u",
                name, path, (unsigned long long)max, fixed + 1);
        return VMM_ERR_INVAL;
    }
    if (max > VIRTIO_MAX_QUEUES)
        max = VIRTIO_MAX_QUEUES;
    max -= fixed;
    if (want > max) {
        vmm_err("%s: %u queues requested, the vhost-user back end %s has %llu", name, want,
                path, (unsigned long long)max);
        return VMM_ERR_INVAL;
    }
    if (!want)
        want = nr_vcpus < max ? nr_vcpus : (unsigned)max;
    d->vd.nr_queues = fixed + want;
    return VMM_OK;
}

int vhost_user_dev_open(struct vhost_user_dev *d, const char *path,
                        const struct vhost_user_class *cls, unsigned nr_queues, void *config,
                        const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    struct virtio_dev *vd = &d->vd;
    struct vhost_user *vu = &d->vu;
    int r;

    vd->name       = name;
    vd->device_id  = cls->device_id;
    vd->ops        = &dev_ops;
    vd->offloaded  = true;
    vd->queue_size = cls->queue_size;
    vd->config     = config;
    vd->config_len = cls->config_len;
    vu->vd         = vd;
    vu->completes  = true;
    vu->lost       = dev_lost;
    r = vhost_user_connect(vu, path, vm, cls->backend_config);
    if (r != VMM_OK)
        return r;
    r = choose_queues(d, cls->fixed_queues, nr_queues, (unsigned)vm->nr_vcpus);
    if (r == VMM_OK && cls->backend_config)
        r = vhost_user_read_config(vu, config, cls->config_len);
    if (r == VMM_OK)
        r = vhost_user_attach(vu, vd->nr_queues, vm, loop);
    if (r != VMM_OK) {
        vhost_user_disconnect(vu);
        return r;
    }
    vd->dev_features = vu->features & (cls->features | VHOST_RING_FEATURES);
    vmm_info("%s: vhost-user back end %s (pid %d), features 0x%llx (offered 0x%llx), "
             "%u queues of %u", name, path, (int)vu->pid, (unsigned long long)vu->features,
             (unsigned long long)vd->dev_features, vd->nr_queues, vd->queue_size);
    return VMM_OK;
}
