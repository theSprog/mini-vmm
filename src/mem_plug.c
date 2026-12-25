/* src/mem_plug.c — 按块插拔的 guest 内存，见 include/mem_plug.h */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "vmm.h"
#include "mem_backend.h"
#include "mem_plug.h"

/* 设备的数据面不持 io_lock 就会查，所以读写都用原子操作。relaxed 就够：驱动插拔之后再把
 * 这段内存交给设备，中间要经过队列，次序由队列保证 */
static bool is_plugged(const struct mem_blocks *b, uint64_t i)
{
    return __atomic_load_n(&b->plugged[i], __ATOMIC_RELAXED);
}

uint64_t mem_plug_run(const struct vmm_mem_slot *s, uint64_t gpa, uint64_t max, bool *plugged)
{
    const struct mem_blocks *b = s->blocks;
    uint64_t end = s->gpa + s->size, i, stop;

    if (max > end - gpa)
        max = end - gpa;
    if (!b) {
        *plugged = true;
        return max;
    }
    i = (gpa - s->gpa) / b->block_size;
    *plugged = is_plugged(b, i);
    /* 第一块可能从中间开始，最后一块可能只要前一半 */
    for (stop = s->gpa + (i + 1) * b->block_size;
         stop < gpa + max && is_plugged(b, (stop - s->gpa) / b->block_size) == *plugged;
         stop += b->block_size)
        ;
    return stop - gpa < max ? stop - gpa : max;
}

bool mem_next_range(struct vmm_vm *vm, uint64_t gpa, struct mem_range *r)
{
    const struct vmm_mem_slot *s = mem_find_slot(vm, gpa);
    uint64_t len;
    bool plugged;

    for (;;) {
        if (!s) {
            s = mem_next_slot(vm, gpa);
            if (!s)
                return false;
            gpa = s->gpa;
        }
        len = mem_plug_run(s, gpa, s->size, &plugged);
        if (plugged) {
            *r = (struct mem_range){
                .gpa = gpa, .len = len, .hva = (uint8_t *)s->hva + (gpa - s->gpa),
                .block = s->blocks ? s->blocks->block_size : 0,
            };
            return true;
        }
        gpa += len;
        s = mem_find_slot(vm, gpa);
    }
}

void mem_add_listener(struct vmm_vm *vm, struct mem_listener *l)
{
    l->next = vm->mem.listeners;
    vm->mem.listeners = l;
}

static int check_block_size(const struct vmm_vm *vm, int fd, uint64_t block_size)
{
    struct stat st;

    if (!vm->cfg.mem_backend.hugetlb)
        return VMM_OK;
    /* hugetlb 的页不能拆开还 */
    if (fstat(fd, &st) < 0) {
        vmm_err("fstat pluggable memory: %s", strerror(errno));
        return VMM_ERR_SYS;
    }
    if (block_size % (uint64_t)st.st_blksize) {
        vmm_err("a memory block of %llu MiB is not a multiple of the huge page size (%lld KiB) "
                "of --mem-backend hugetlb=on", (unsigned long long)block_size >> 20,
                (long long)st.st_blksize >> 10);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

int mem_plug_add(struct vmm_vm *vm, uint64_t gpa, uint64_t size, uint64_t block_size)
{
    struct mem_blocks *b = calloc(1, sizeof(*b) + size / block_size * sizeof(b->plugged[0]));
    struct vmm_mem_slot *s;
    void *hva;
    int fd, r;

    if (!b)
        return VMM_ERR_NOMEM;
    b->block_size = block_size;
    r = mem_backend_reserve(&vm->cfg.mem_backend, size, &hva, &fd);
    if (r != VMM_OK) {
        free(b);
        return r;
    }
    r = check_block_size(vm, fd, block_size);
    if (r == VMM_OK)
        r = mem_add_region(vm, gpa, size, hva, 0, true);
    if (r != VMM_OK) {
        munmap(hva, size);
        if (fd >= 0)
            close(fd);
        free(b);
        return r;
    }
    s = mem_find_slot(vm, gpa);
    s->fd       = fd;
    s->fd_owned = fd >= 0;
    s->blocks   = b;
    return VMM_OK;
}

static void set_plugged(struct vmm_mem_slot *s, uint64_t gpa, uint64_t len, bool plugged)
{
    struct mem_blocks *b = s->blocks;
    uint64_t i = (gpa - s->gpa) / b->block_size, n = len / b->block_size;

    for (; n; i++, n--)
        __atomic_store_n(&b->plugged[i], plugged, __ATOMIC_RELAXED);
    b->plugged_size += plugged ? len : -len;
}

/* until 之前的监听者都通知一遍，返回第一个拒绝的 */
static struct mem_listener *notify(struct vmm_vm *vm, const struct mem_listener *until,
                                   uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    struct mem_listener *l;

    for (l = vm->mem.listeners; l != until; l = l->next)
        if (l->changed(l->opaque, gpa, len, block, plugged) != VMM_OK && plugged)
            return l;
    return NULL;
}

int mem_plug(struct vmm_vm *vm, uint64_t gpa, uint64_t len)
{
    struct vmm_mem_slot *s = mem_find_slot(vm, gpa);
    uint8_t *hva = (uint8_t *)s->hva + (gpa - s->gpa);
    const struct mem_listener *refused;

    if (mem_backend_commit(&vm->cfg.mem_backend, hva, len) != VMM_OK) {
        /* 可能已经分配了前面一部分 */
        mem_backend_uncommit(&vm->cfg.mem_backend, hva, len);
        mem_release(vm, s, gpa, len);
        return VMM_ERR_NOMEM;
    }
    set_plugged(s, gpa, len, true);
    refused = notify(vm, NULL, gpa, len, s->blocks->block_size, true);
    if (!refused)
        return VMM_OK;
    set_plugged(s, gpa, len, false);
    notify(vm, refused, gpa, len, s->blocks->block_size, false);
    mem_backend_uncommit(&vm->cfg.mem_backend, hva, len);
    mem_release(vm, s, gpa, len);
    return VMM_ERR_NOMEM;
}

void mem_unplug(struct vmm_vm *vm, uint64_t gpa, uint64_t len)
{
    struct vmm_mem_slot *s = mem_find_slot(vm, gpa);
    uint64_t run;
    bool plugged;

    for (; len; gpa += run, len -= run) {
        run = mem_plug_run(s, gpa, len, &plugged);
        if (!plugged)
            continue;
        set_plugged(s, gpa, run, false);
        notify(vm, NULL, gpa, run, s->blocks->block_size, false);
        mem_backend_uncommit(&vm->cfg.mem_backend, (uint8_t *)s->hva + (gpa - s->gpa), run);
        mem_release(vm, s, gpa, run);
    }
}
