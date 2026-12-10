/* src/devices/gsi_route.c — KVM GSI 路由表的唯一主人，约定见 include/devices/gsi_route.h */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "vmm.h"
#include "devices/gsi_route.h"

/* 拼整表提交。持 lock */
static int commit(struct gsi_router *r)
{
    struct kvm_irq_routing *t;
    unsigned n = r->nr_base + r->nr_msi;
    int ret;

    t = calloc(1, sizeof(*t) + n * sizeof(t->entries[0]));
    if (!t)
        return VMM_ERR_NOMEM;
    t->nr = n;
    memcpy(t->entries, r->base, r->nr_base * sizeof(r->base[0]));
    memcpy(t->entries + r->nr_base, r->msi, r->nr_msi * sizeof(r->msi[0]));
    ret = ioctl(r->vm_fd, KVM_SET_GSI_ROUTING, t);
    free(t);
    if (ret < 0) {
        vmm_err("ioctl(KVM_SET_GSI_ROUTING %u base + %u MSI entries) failed: %s",
                r->nr_base, r->nr_msi, strerror(errno));
        return VMM_ERR_SYS;
    }
    r->commits++;
    return VMM_OK;
}

/* 基础段只能占 GSI 0-23：编号落进 MSI 段会和设备的 irqfd 撞上 */
static bool base_ok(const struct kvm_irq_routing_entry *base, unsigned nr)
{
    unsigned i;

    if (nr > GSI_ROUTE_MAX_BASE)
        return false;
    for (i = 0; i < nr; i++)
        if (base[i].gsi >= GSI_ROUTE_MSI_BASE)
            return false;
    return true;
}

int gsi_route_set_base(struct vmm_vm *vm, const struct kvm_irq_routing_entry *base,
                       unsigned nr)
{
    struct gsi_router *r = vm->gsi;
    struct kvm_irq_routing_entry old[GSI_ROUTE_MAX_BASE];
    unsigned old_nr;
    int ret;

    if (!base_ok(base, nr)) {
        vmm_err("gsi-route: base routes must be at most %u entries below GSI %u",
                GSI_ROUTE_MAX_BASE, GSI_ROUTE_MSI_BASE);
        return VMM_ERR_INVAL;
    }
    pthread_mutex_lock(&r->lock);
    memcpy(old, r->base, sizeof(old));
    old_nr = r->nr_base;
    memcpy(r->base, base, nr * sizeof(base[0]));
    r->nr_base = nr;
    ret = commit(r);
    if (ret != VMM_OK) {
        memcpy(r->base, old, sizeof(old));
        r->nr_base = old_nr;
    }
    pthread_mutex_unlock(&r->lock);
    return ret;
}

int gsi_route_create(struct vmm_vm *vm, const struct kvm_irq_routing_entry *base,
                     unsigned nr)
{
    struct gsi_router *r;
    int ret;

    r = calloc(1, sizeof(*r));
    if (!r)
        return VMM_ERR_NOMEM;
    pthread_mutex_init(&r->lock, NULL);
    r->vm_fd = vm->vm_fd;
    vm->gsi = r;
    ret = gsi_route_set_base(vm, base, nr);
    if (ret != VMM_OK)
        gsi_route_destroy(vm);
    return ret;
}

void gsi_route_destroy(struct vmm_vm *vm)
{
    struct gsi_router *r = vm->gsi;

    if (!r)
        return;
    pthread_mutex_destroy(&r->lock);
    free(r);
    vm->gsi = NULL;
}

int gsi_route_msi_alloc(struct vmm_vm *vm)
{
    struct gsi_router *r = vm->gsi;
    struct kvm_irq_routing_entry *e;
    int gsi;

    if (!r)
        return VMM_ERR_UNSUPPORTED;
    pthread_mutex_lock(&r->lock);
    if (r->nr_msi == GSI_ROUTE_MAX_MSI) {
        pthread_mutex_unlock(&r->lock);
        vmm_err("gsi-route: all %u MSI routes are in use", GSI_ROUTE_MAX_MSI);
        return VMM_ERR_NOMEM;
    }
    gsi = GSI_ROUTE_MSI_BASE + (int)r->nr_msi;
    e = &r->msi[r->nr_msi++];
    memset(e, 0, sizeof(*e));
    e->gsi  = (uint32_t)gsi;
    e->type = KVM_IRQ_ROUTING_MSI;
    pthread_mutex_unlock(&r->lock);
    return gsi;
}

int gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data)
{
    struct gsi_router *r = vm->gsi;
    struct kvm_irq_routing_entry *e;
    int ret = VMM_OK;

    pthread_mutex_lock(&r->lock);
    if (gsi < GSI_ROUTE_MSI_BASE || gsi >= GSI_ROUTE_MSI_BASE + (int)r->nr_msi) {
        pthread_mutex_unlock(&r->lock);
        vmm_err("gsi-route: GSI %d is not an allocated MSI route", gsi);
        return VMM_ERR_INVAL;
    }
    e = &r->msi[gsi - GSI_ROUTE_MSI_BASE];
    if (e->u.msi.address_lo != (uint32_t)addr ||
        e->u.msi.address_hi != (uint32_t)(addr >> 32) || e->u.msi.data != data) {
        struct kvm_irq_routing_entry old = *e;

        e->u.msi.address_lo = (uint32_t)addr;
        e->u.msi.address_hi = (uint32_t)(addr >> 32);
        e->u.msi.data       = data;
        ret = commit(r);
        if (ret != VMM_OK)
            *e = old;
    }
    pthread_mutex_unlock(&r->lock);
    return ret;
}

int gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign)
{
    struct kvm_irqfd irqfd;

    memset(&irqfd, 0, sizeof(irqfd));
    irqfd.fd    = (uint32_t)fd;
    irqfd.gsi   = (uint32_t)gsi;
    irqfd.flags = assign ? 0 : KVM_IRQFD_FLAG_DEASSIGN;
    if (ioctl(vm->vm_fd, KVM_IRQFD, &irqfd) < 0) {
        vmm_err("ioctl(KVM_IRQFD %s gsi=%d eventfd=%d) failed: %s",
                assign ? "assign" : "deassign", gsi, fd, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

void gsi_route_report(struct vmm_vm *vm, FILE *out)
{
    struct gsi_router *r = vm->gsi;

    pthread_mutex_lock(&r->lock);
    fprintf(out, "gsi routing: %u base entries, %u MSI routes (GSI %u-), %llu commits\n",
            r->nr_base, r->nr_msi, GSI_ROUTE_MSI_BASE, (unsigned long long)r->commits);
    pthread_mutex_unlock(&r->lock);
}
