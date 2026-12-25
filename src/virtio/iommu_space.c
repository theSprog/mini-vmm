/* src/virtio/iommu_space.c — 端点、域和映射，规则见 include/virtio/iommu_space.h */
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_iommu.h>

#include "virtio/iommu_space.h"

#define MAP_FLAGS (VIRTIO_IOMMU_MAP_F_READ | VIRTIO_IOMMU_MAP_F_WRITE)

/* ------------------------------------------------------------------ */
/* 域                                                                  */
/* ------------------------------------------------------------------ */

static struct iommu_domain *find_domain(const struct iommu_space *s, uint32_t id)
{
    struct iommu_domain *d;

    for (d = s->domains; d && d->id != id; d = d->next)
        ;
    return d;
}

static void free_domain(struct iommu_space *s, struct iommu_domain *d)
{
    struct iommu_domain **p;

    for (p = &s->domains; *p != d; p = &(*p)->next)
        ;
    *p = d->next;
    s->nr_maps -= d->nr_maps;
    free(d->maps);
    free(d);
}

static void leave_domain(struct iommu_space *s, uint32_t ep)
{
    struct iommu_domain *d = s->endpoint[ep];

    if (!d)
        return;
    s->endpoint[ep] = NULL;
    if (!--d->nr_endpoints)
        free_domain(s, d);
}

void iommu_space_reset(struct iommu_space *s)
{
    uint32_t ep;

    for (ep = 0; ep < IOMMU_MAX_ENDPOINTS; ep++)
        leave_domain(s, ep);
}

uint8_t iommu_attach(struct iommu_space *s, uint32_t domain, uint32_t ep, uint32_t flags)
{
    struct iommu_domain *d = find_domain(s, domain);
    bool bypass = flags & VIRTIO_IOMMU_ATTACH_F_BYPASS;

    if (flags & ~VIRTIO_IOMMU_ATTACH_F_BYPASS)
        return VIRTIO_IOMMU_S_INVAL;
    if (d && d->bypass != bypass)
        return VIRTIO_IOMMU_S_INVAL;
    if (d && s->endpoint[ep] == d)
        return VIRTIO_IOMMU_S_OK;
    /* spec：等于先 DETACH 再 ATTACH。原来的域可能就此消失，所以在找到或新建目标域之前离开，
     * 不会离开目标域自己：那种情况上面已经返回 */
    leave_domain(s, ep);
    if (!d) {
        d = calloc(1, sizeof(*d));
        if (!d)
            return VIRTIO_IOMMU_S_NOMEM;
        d->id      = domain;
        d->bypass  = bypass;
        d->next    = s->domains;
        s->domains = d;
    }
    d->nr_endpoints++;
    s->endpoint[ep] = d;
    return VIRTIO_IOMMU_S_OK;
}

uint8_t iommu_detach(struct iommu_space *s, uint32_t domain, uint32_t ep)
{
    struct iommu_domain *d = s->endpoint[ep];

    if (!d || d->id != domain)
        return VIRTIO_IOMMU_S_INVAL;
    leave_domain(s, ep);
    return VIRTIO_IOMMU_S_OK;
}

/* ------------------------------------------------------------------ */
/* 映射                                                                */
/* ------------------------------------------------------------------ */

/* 第一个末尾不在 addr 之前的映射的下标，也就是包含 addr 的那个，或者 addr 之后的第一个；都没有
 * 时是 nr_maps */
static size_t lower_bound(const struct iommu_domain *d, uint64_t addr)
{
    size_t lo = 0, hi = d->nr_maps;

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;

        if (d->maps[mid].last < addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static bool grow(struct iommu_domain *d)
{
    size_t cap = d->cap ? d->cap * 2 : 16;
    struct iommu_mapping *maps;

    if (d->nr_maps < d->cap)
        return true;
    maps = realloc(d->maps, cap * sizeof(*maps));
    if (!maps)
        return false;
    d->maps = maps;
    d->cap  = cap;
    return true;
}

static bool aligned(const struct iommu_space *s, uint64_t addr)
{
    return !(addr & (s->granule - 1));
}

uint8_t iommu_map(struct iommu_space *s, uint32_t domain, uint64_t start, uint64_t last,
                  uint64_t phys, uint32_t flags)
{
    struct iommu_domain *d;
    size_t i;

    if (flags & ~MAP_FLAGS)
        return VIRTIO_IOMMU_S_INVAL;
    /* last + 1 在 last 是最大值时回绕成 0，也是对齐的 */
    if (last <= start || !aligned(s, start) || !aligned(s, last + 1) || !aligned(s, phys) ||
        phys + (last - start) < phys)
        return VIRTIO_IOMMU_S_RANGE;
    d = find_domain(s, domain);
    if (!d)
        return VIRTIO_IOMMU_S_NOENT;
    if (d->bypass || (start <= s->resv_last && last >= s->resv_start))
        return VIRTIO_IOMMU_S_INVAL;
    i = lower_bound(d, start);
    if (i < d->nr_maps && d->maps[i].start <= last)
        return VIRTIO_IOMMU_S_INVAL;
    if (s->nr_maps >= IOMMU_MAX_MAPPINGS || !grow(d))
        return VIRTIO_IOMMU_S_NOMEM;
    memmove(&d->maps[i + 1], &d->maps[i], (d->nr_maps - i) * sizeof(d->maps[0]));
    d->maps[i] = (struct iommu_mapping){ start, last, phys, flags };
    d->nr_maps++;
    s->nr_maps++;
    return VIRTIO_IOMMU_S_OK;
}

uint8_t iommu_unmap(struct iommu_space *s, uint32_t domain, uint64_t start, uint64_t last)
{
    struct iommu_domain *d = find_domain(s, domain);
    size_t first, end;

    if (!d)
        return VIRTIO_IOMMU_S_NOENT;
    if (d->bypass)
        return VIRTIO_IOMMU_S_INVAL;
    if (last < start)
        return VIRTIO_IOMMU_S_RANGE;
    /* 受影响的是 [first, end)。只有头尾两项可能伸到范围外面，那样就是要切开一次 MAP 建的
     * 映射，整个请求不做 */
    first = lower_bound(d, start);
    for (end = first; end < d->nr_maps && d->maps[end].start <= last; end++)
        ;
    if (first == end)
        return VIRTIO_IOMMU_S_OK;
    if (d->maps[first].start < start || d->maps[end - 1].last > last)
        return VIRTIO_IOMMU_S_RANGE;
    memmove(&d->maps[first], &d->maps[end], (d->nr_maps - end) * sizeof(d->maps[0]));
    d->nr_maps -= end - first;
    s->nr_maps -= end - first;
    return VIRTIO_IOMMU_S_OK;
}

enum iommu_xlate iommu_translate(const struct iommu_space *s, uint32_t ep, uint64_t addr,
                                 uint64_t len, bool write, uint64_t *phys, uint64_t *run)
{
    const struct iommu_domain *d = ep < IOMMU_MAX_ENDPOINTS ? s->endpoint[ep] : NULL;
    const struct iommu_mapping *m;
    uint64_t left;
    size_t i;

    if (!d && !s->bypass)
        return IOMMU_XLATE_NO_DOMAIN;
    if (!d || d->bypass) {
        *phys = addr;
        *run  = len;
        return IOMMU_XLATE_OK;
    }
    i = lower_bound(d, addr);
    if (i == d->nr_maps || d->maps[i].start > addr)
        return IOMMU_XLATE_NO_MAPPING;
    m = &d->maps[i];
    if (!(m->flags & (write ? VIRTIO_IOMMU_MAP_F_WRITE : VIRTIO_IOMMU_MAP_F_READ)))
        return IOMMU_XLATE_NO_MAPPING;
    /* addr 之后还有多少字节，不含 addr 自己：这样算不会回绕 */
    left  = m->last - addr;
    *phys = m->phys + (addr - m->start);
    *run  = len - 1 <= left ? len : left + 1;
    return IOMMU_XLATE_OK;
}
