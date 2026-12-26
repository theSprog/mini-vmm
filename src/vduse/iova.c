/* src/vduse/iova.c — IOVA 到本进程指针的映射，设计见 include/vduse/iova.h */
#define _GNU_SOURCE
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/vduse.h>

#include "vmm.h"
#include "vduse/iova.h"

struct vduse_region {
    struct vduse_region *next;
    uint64_t             start, last;
    uint8_t             *base;      /* 文件偏移 0 */
    uint64_t             offset;    /* start 在文件里的位置 */
    bool                 stale;
};

/* 从文件偏移 0 起映射，不从 e->offset：文件可能是大页的，那时偏移要按大页对齐，而一段的起点
 * 不一定对齐。多映射的部分只占地址空间。
 *
 * 只读的段（guest 的 ROM）映射成私有可写：驱动错把它当成设备可写的 buffer 时，写到的是本进
 * 程自己的副本。按只读映射的话，这样一个请求就能让本进程收到 SIGSEGV。只写的段会在 mmap 处
 * 失败，因为 mmap 要求 fd 可读；目前的两种总线都不产生它 */
static struct vduse_region *map_region(int fd, const struct vduse_iotlb_entry *e)
{
    int flags = e->perm == VDUSE_ACCESS_RO ? MAP_PRIVATE : MAP_SHARED;
    struct vduse_region *r;
    uint64_t len;

    if (e->last < e->start || __builtin_add_overflow(e->offset, e->last - e->start + 1, &len))
        return NULL;
    r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->start  = e->start;
    r->last   = e->last;
    r->offset = e->offset;
    r->base   = mmap(NULL, len, PROT_READ | PROT_WRITE, flags | MAP_NORESERVE, fd, 0);
    if (r->base == MAP_FAILED) {
        vmm_err("vduse: mmap of IOVA [0x%llx, 0x%llx] failed: %s", (unsigned long long)e->start,
                (unsigned long long)e->last, strerror(errno));
        free(r);
        return NULL;
    }
    vmm_dbg("vduse: IOVA [0x%llx, 0x%llx] mapped, perm %u", (unsigned long long)e->start,
            (unsigned long long)e->last, e->perm);
    return r;
}

/* 向内核要 iova 所在的段 */
static struct vduse_region *ask(struct vduse_iova *m, uint64_t iova)
{
    struct vduse_iotlb_entry e = { .start = iova, .last = iova };
    struct vduse_region *r;
    int fd = ioctl(m->dev_fd, VDUSE_IOTLB_GET_FD, &e);

    /* 没有这样的段。地址是驱动给的，由调用方作为驱动的错误报告 */
    if (fd < 0)
        return NULL;
    r = map_region(fd, &e);
    close(fd);
    if (!r)
        return NULL;
    r->next = m->regions;
    m->regions = r;
    return r;
}

static bool contains(const struct vduse_region *r, uint64_t iova, uint64_t len)
{
    return iova >= r->start && iova <= r->last && len - 1 <= r->last - iova;
}

int vduse_iova_map(void *opaque, uint64_t iova, uint64_t len, void **hva)
{
    struct vduse_iova *m = opaque;
    struct vduse_region *r;

    for (r = m->regions; r; r = r->next)
        if (!r->stale && contains(r, iova, len))
            break;
    if (!r)
        r = ask(m, iova);
    if (!r || !contains(r, iova, len))
        return -1;
    *hva = r->base + r->offset + (iova - r->start);
    return 0;
}

void vduse_iova_invalidate(struct vduse_iova *m, uint64_t start, uint64_t last)
{
    struct vduse_region *r;

    for (r = m->regions; r; r = r->next)
        if (r->start <= last && start <= r->last)
            r->stale = true;
}

void vduse_iova_trim(struct vduse_iova *m)
{
    struct vduse_region **p = &m->regions, *r;

    while ((r = *p)) {
        if (!r->stale) {
            p = &r->next;
            continue;
        }
        *p = r->next;
        munmap(r->base, r->offset + (r->last - r->start) + 1);
        free(r);
    }
}
