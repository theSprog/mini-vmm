/* src/mem.c — guest 物理内存管理 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "vmm.h"
#include "memory.h"
#include "mem_backend.h"
#include "mem_plug.h"
#include "kvm_wrappers.h"

#define PAGE_SIZE 4096ULL
#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))

/* Linux 5.18 加入；取值来自 include/uapi/asm-generic/mman-common.h，头文件比运行的内核
 * 旧时补上 */
#ifndef MADV_DONTNEED_LOCKED
#define MADV_DONTNEED_LOCKED 24
#endif

int mem_add_region(struct vmm_vm *vm, uint64_t gpa, uint64_t size,
                   void *hva, uint32_t flags, bool mmap_owned)
{
    struct vmm_mem *m = &vm->mem;
    struct vmm_mem_slot *s;
    uint32_t i;

    if (!size || (gpa & (PAGE_SIZE - 1)) || (size & (PAGE_SIZE - 1))) {
        vmm_err("mem_add_region: gpa/size must be page aligned (gpa=0x%llx size=0x%llx)",
                (unsigned long long)gpa, (unsigned long long)size);
        return VMM_ERR_INVAL;
    }
    if ((uintptr_t)hva & (PAGE_SIZE - 1)) {
        vmm_err("mem_add_region: hva is not page aligned");
        return VMM_ERR_INVAL;
    }

    if (m->shared_with) {
        vmm_err("mem_add_region: %s already got its copy of the guest memory layout; "
                "devices that add memory must come before it on the command line",
                m->shared_with);
        return VMM_ERR_INVAL;
    }

    /* 与已有 slot 重叠检查：KVM 自己也会拒绝，但它的报错是 EINVAL，
     * 我们在这里拦下来能给出更有用的信息。 */
    for (i = 0; i < VMM_MEM_MAX_SLOTS; i++) {
        s = &m->slots[i];
        if (!s->used)
            continue;
        if (gpa < s->gpa + s->size && s->gpa < gpa + size) {
            vmm_err("mem_add_region: GPA range [0x%llx,0x%llx) "
                    "overlaps slot %u [0x%llx,0x%llx)",
                    (unsigned long long)gpa,
                    (unsigned long long)(gpa + size),
                    s->slot, (unsigned long long)s->gpa,
                    (unsigned long long)(s->gpa + s->size));
            return VMM_ERR_INVAL;
        }
    }

    for (i = 0; i < VMM_MEM_MAX_SLOTS; i++)
        if (!m->slots[i].used)
            break;
    if (i == VMM_MEM_MAX_SLOTS) {
        vmm_err("mem_add_region: out of memory slots");
        return VMM_ERR_NOMEM;
    }

    s = &m->slots[i];
    s->slot       = i;
    s->gpa        = gpa;
    s->size       = size;
    s->hva        = hva;
    s->flags      = flags;
    s->mmap_owned = mmap_owned;
    s->fd         = -1;
    s->fd_offset  = 0;
    s->fd_owned   = false;
    s->blocks     = NULL;
    s->ram        = false;
    s->used       = true;

    if (kvm_set_user_memory_region(vm->vm_fd, s->slot, flags,
                                   gpa, size, (uint64_t)(uintptr_t)hva)
        != VMM_OK) {
        s->used = false;
        return VMM_ERR_SYS;
    }

    m->nr_slots++;
    vmm_info("memslot %u: GPA [0x%llx, 0x%llx) -> HVA %p (%llu MiB)",
             s->slot, (unsigned long long)gpa,
             (unsigned long long)(gpa + size), hva,
             (unsigned long long)(size >> 20));
    return VMM_OK;
}

/* 注册一段 RAM slot，offset 是它在 ram_fd 里的偏移。失败时由调用方
 * mem_destroy() 回收已注册的部分。 */
static int add_ram(struct vmm_vm *vm, uint64_t gpa, uint64_t size, void *hva, uint64_t offset)
{
    int r = mem_add_region(vm, gpa, size, hva, 0, true);

    if (r == VMM_OK) {
        struct vmm_mem_slot *s = mem_find_slot(vm, gpa);

        s->ram       = true;
        s->fd        = vm->mem.ram_fd;
        s->fd_offset = offset;
    }
    return r;
}

int mem_add_file(struct vmm_vm *vm, uint64_t gpa, uint64_t size, void *hva, int fd)
{
    int r = mem_add_region(vm, gpa, size, hva, 0, true);

    if (r == VMM_OK)
        mem_find_slot(vm, gpa)->fd = fd;
    return r;
}

uint64_t mem_free_gpa(struct vmm_vm *vm)
{
    const struct vmm_mem_slot *s;
    uint64_t end = VMM_MEM_HIGH_START;

    for (s = mem_next_slot(vm, 0); s; s = mem_next_slot(vm, s->gpa + s->size))
        if (s->gpa + s->size > end)
            end = s->gpa + s->size;
    return ALIGN_UP(end, 1ULL << 30);
}

void mem_share_layout(struct vmm_vm *vm, const char *who)
{
    if (!vm->mem.shared_with)
        vm->mem.shared_with = who;
}

int mem_allow_discard(struct vmm_vm *vm, const char *who)
{
    if (vm->mem.pinned_by) {
        vmm_err("%s: guest memory cannot be given back to the host, %s keeps it pinned for DMA",
                who, vm->mem.pinned_by);
        return VMM_ERR_INVAL;
    }
    /* 驱动一次交出 4 KiB，而且互不相邻，几乎凑不成一个大页 */
    if (vm->cfg.mem_backend.hugetlb) {
        vmm_err("%s: does not work with --mem-backend hugetlb=on, the host can only take back "
                "whole huge pages", who);
        return VMM_ERR_INVAL;
    }
    vm->mem.discarder = who;
    return VMM_OK;
}

int mem_forbid_discard(struct vmm_vm *vm, const char *who)
{
    if (vm->mem.discarder) {
        vmm_err("%s: needs guest memory pinned for DMA, but %s gives pages back to the host",
                who, vm->mem.discarder);
        return VMM_ERR_INVAL;
    }
    vm->mem.pinned_by = who;
    return VMM_OK;
}

int mem_release(struct vmm_vm *vm, const struct vmm_mem_slot *s, uint64_t gpa, uint64_t len)
{
    int r;

    /* 文件里的页属于文件，madvise(MADV_DONTNEED) 只撤掉本进程的映射，页还在 */
    if (s->fd >= 0)
        r = fallocate(s->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                      (off_t)(s->fd_offset + (gpa - s->gpa)), (off_t)len);
    else
        r = madvise((uint8_t *)s->hva + (gpa - s->gpa), len,
                    vm->cfg.mem_backend.lock ? MADV_DONTNEED_LOCKED : MADV_DONTNEED);
    if (r < 0) {
        vmm_guest_warn("cannot give GPA [0x%llx, 0x%llx) back to the host: %s",
                       (unsigned long long)gpa, (unsigned long long)(gpa + len),
                       strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

int mem_discard(struct vmm_vm *vm, uint64_t gpa, uint64_t len)
{
    const struct vmm_mem_slot *s;
    uint64_t start, end;
    void *hva;

    if (gpa_to_hva(vm, gpa, len, &hva) != GPA_OK)
        return VMM_ERR_GUEST;
    s = mem_find_slot(vm, gpa);
    if (!s->ram && !s->blocks)
        return VMM_ERR_GUEST;
    start = ALIGN_UP(gpa, PAGE_SIZE);
    end   = (gpa + len) & ~(PAGE_SIZE - 1);
    return start < end ? mem_release(vm, s, start, end - start) : VMM_OK;
}

int mem_init(struct vmm_vm *vm, uint64_t ram_size)
{
    uint64_t low, high;
    uint8_t *p;
    int r;

    vm->mem.ram_fd = -1;
    ram_size = ALIGN_UP(ram_size, PAGE_SIZE);
    low  = ram_size < VMM_MEM_HOLE_START ? ram_size : VMM_MEM_HOLE_START;
    high = ram_size - low;

    /* 低段和高段共用一次分配：HVA 偏移 low 处正好是 GPA 4GiB，也是承载
     * 文件的偏移 low 处。两个起点都是 1GiB 对齐，透明大页和 1GiB 以内的
     * hugetlb 页在两段上都能用。 */
    r = mem_backend_alloc(&vm->cfg.mem_backend, ram_size, (void **)&p,
                          &vm->mem.ram_fd);
    if (r != VMM_OK)
        return r;

    /* 每个 slot 只 munmap 自己那一段，所以注册成功的部分交给
     * mem_destroy()，还没注册的部分在这里释放。 */
    r = add_ram(vm, 0, low, p, 0);
    if (r != VMM_OK) {
        munmap(p, ram_size);
        mem_destroy(vm);
        return r;
    }
    if (high) {
        r = add_ram(vm, VMM_MEM_HIGH_START, high, p + low, low);
        if (r != VMM_OK) {
            munmap(p + low, high);
            mem_destroy(vm);
            return r;
        }
    }

    vm->mem.ram_size = ram_size;
    return VMM_OK;
}

void mem_destroy(struct vmm_vm *vm)
{
    struct vmm_mem *m = &vm->mem;
    uint32_t i;

    for (i = 0; i < VMM_MEM_MAX_SLOTS; i++) {
        struct vmm_mem_slot *s = &m->slots[i];
        if (!s->used)
            continue;
        /* 先把 slot 从 KVM 摘掉（memory_size = 0 即注销），
         * 再 munmap；顺序反了内核可能还持有页引用。 */
        if (vm->vm_fd >= 0)
            kvm_set_user_memory_region(vm->vm_fd, s->slot, 0,
                                       s->gpa, 0, 0);
        if (s->mmap_owned && s->hva)
            munmap(s->hva, s->size);
        if (s->fd_owned)
            close(s->fd);
        free(s->blocks);
        s->used = false;
    }
    m->nr_slots = 0;
    if (m->ram_fd >= 0)
        close(m->ram_fd);
    m->ram_fd = -1;
    m->shared_with = NULL;
    m->discarder = NULL;
    m->pinned_by = NULL;
    m->listeners = NULL;
}

struct vmm_mem_slot *mem_find_slot(struct vmm_vm *vm, uint64_t gpa)
{
    uint32_t i;

    for (i = 0; i < VMM_MEM_MAX_SLOTS; i++) {
        struct vmm_mem_slot *s = &vm->mem.slots[i];
        if (s->used && gpa >= s->gpa && gpa < s->gpa + s->size)
            return s;
    }
    return NULL;
}

static const struct vmm_mem_slot *next_slot(struct vmm_vm *vm, uint64_t gpa, bool ram_only)
{
    const struct vmm_mem_slot *best = NULL;
    uint32_t i;

    for (i = 0; i < VMM_MEM_MAX_SLOTS; i++) {
        const struct vmm_mem_slot *s = &vm->mem.slots[i];

        if (s->used && (s->ram || !ram_only) && s->gpa >= gpa &&
            (!best || s->gpa < best->gpa))
            best = s;
    }
    return best;
}

const struct vmm_mem_slot *mem_next_slot(struct vmm_vm *vm, uint64_t gpa)
{
    return next_slot(vm, gpa, false);
}

const struct vmm_mem_slot *mem_next_ram_slot(struct vmm_vm *vm, uint64_t gpa)
{
    return next_slot(vm, gpa, true);
}

const char *gpa_status_str(enum gpa_status st)
{
    switch (st) {
    case GPA_OK:               return "ok";
    case GPA_ERR_ZERO_LEN:     return "zero length";
    case GPA_ERR_WRAP:         return "gpa + len wraps past 2^64";
    case GPA_ERR_UNMAPPED:     return "start is not in any memslot";
    case GPA_ERR_CROSSES_SLOT: return "range crosses into the next memslot";
    case GPA_ERR_PAST_END:     return "range runs past the end of its memslot";
    case GPA_ERR_UNPLUGGED:    return "range touches a memory block that is not plugged";
    }
    return "unknown";
}

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len,
                           void **hva)
{
    struct vmm_mem_slot *s;
    uint64_t slot_end;
    bool plugged;

    if (len == 0)
        return GPA_ERR_ZERO_LEN;
    /* 溢出检查必须在范围检查之前：guest 完全可以填一个
     * gpa = 0xffffffffffffff00 的描述符，让 gpa+len 回绕到小数值，
     * 从而绕过下面的上界比较。 */
    if (gpa + len < gpa)
        return GPA_ERR_WRAP;

    s = mem_find_slot(vm, gpa);
    if (!s)
        return GPA_ERR_UNMAPPED;
    slot_end = s->gpa + s->size;
    if (gpa + len > slot_end)
        return mem_find_slot(vm, slot_end) ? GPA_ERR_CROSSES_SLOT
                                           : GPA_ERR_PAST_END;
    if (s->blocks && (mem_plug_run(s, gpa, len, &plugged) < len || !plugged))
        return GPA_ERR_UNPLUGGED;

    *hva = (uint8_t *)s->hva + (gpa - s->gpa);
    return GPA_OK;
}

int mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len)
{
    enum gpa_status st;
    void *src;

    st = gpa_to_hva(vm, gpa, len, &src);
    if (st != GPA_OK) {
        vmm_err("mem_read: GPA [0x%llx,+0x%zx): %s",
                (unsigned long long)gpa, len, gpa_status_str(st));
        return VMM_ERR_GUEST;
    }
    memcpy(dst, src, len);
    return VMM_OK;
}

int mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len)
{
    enum gpa_status st;
    void *dst;

    st = gpa_to_hva(vm, gpa, len, &dst);
    if (st != GPA_OK) {
        vmm_err("mem_write: GPA [0x%llx,+0x%zx): %s",
                (unsigned long long)gpa, len, gpa_status_str(st));
        return VMM_ERR_GUEST;
    }
    memcpy(dst, src, len);
    return VMM_OK;
}

int mem_load_file(struct vmm_vm *vm, uint64_t gpa, const char *path,
                  size_t *out_len)
{
    struct stat st;
    enum gpa_status gs;
    uint8_t *dst;
    ssize_t n;
    size_t done = 0;
    int fd, r = VMM_OK;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        vmm_err("open %s: %s", path, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (fstat(fd, &st) < 0) {
        vmm_err("fstat %s: %s", path, strerror(errno));
        close(fd);
        return VMM_ERR_SYS;
    }
    if (st.st_size == 0) {
        vmm_err("%s is an empty file", path);
        close(fd);
        return VMM_ERR_INVAL;
    }

    gs = gpa_to_hva(vm, gpa, (uint64_t)st.st_size, (void **)&dst);
    if (gs != GPA_OK) {
        vmm_err("failed to load %s: GPA 0x%llx + %lld bytes: %s "
                "(try a larger --mem)", path, (unsigned long long)gpa,
                (long long)st.st_size, gpa_status_str(gs));
        close(fd);
        return VMM_ERR_INVAL;
    }

    while (done < (size_t)st.st_size) {
        n = read(fd, dst + done, (size_t)st.st_size - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            vmm_err("read %s: %s", path, strerror(errno));
            r = VMM_ERR_SYS;
            break;
        }
        if (n == 0)
            break;
        done += (size_t)n;
    }

    close(fd);
    if (r == VMM_OK) {
        vmm_info("loaded %s: %zu bytes -> GPA 0x%llx",
                 path, done, (unsigned long long)gpa);
        if (out_len)
            *out_len = done;
    }
    return r;
}

void mem_hexdump(struct vmm_vm *vm, uint64_t gpa, size_t len)
{
    enum gpa_status st;
    uint8_t *p;
    size_t i, j;

    st = gpa_to_hva(vm, gpa, len, (void **)&p);
    if (st != GPA_OK) {
        fprintf(stderr, "hexdump: GPA [0x%llx,+0x%zx): %s\n",
                (unsigned long long)gpa, len, gpa_status_str(st));
        return;
    }

    for (i = 0; i < len; i += 16) {
        fprintf(stderr, "  %012llx  ", (unsigned long long)(gpa + i));
        for (j = 0; j < 16; j++) {
            if (i + j < len)
                fprintf(stderr, "%02x ", p[i + j]);
            else
                fprintf(stderr, "   ");
            if (j == 7)
                fputc(' ', stderr);
        }
        fprintf(stderr, " |");
        for (j = 0; j < 16 && i + j < len; j++) {
            uint8_t c = p[i + j];
            fputc((c >= 0x20 && c < 0x7f) ? c : '.', stderr);
        }
        fprintf(stderr, "|\n");
    }
}
