/* src/virtio/iommu.c — virtio-iommu 的请求、事件和配置空间，见 include/virtio/iommu.h */
#include <endian.h>
#include <inttypes.h>
#include <stddef.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "virtio/iommu.h"

_Static_assert(offsetof(struct virtio_iommu, vd) == 0, "vd is cast back to the device");

#define BIT(n)    (1ull << (n))
#define PAGE_SIZE 4096ull

/* 一次回调最多处理的请求数，之后把锁让给别人 */
#define BATCH     64

/* PROBE 的结果就是一条保留区。probe_size 恰好等于它，后面没有表示结束的空属性，spec 允许：
 * 驱动读到 type 为 0 的属性或者 probe_size 为止 */
#define PROBE_SIZE sizeof(struct virtio_iommu_probe_resv_mem)

union request {
    struct virtio_iommu_req_head   head;
    struct virtio_iommu_req_attach attach;
    struct virtio_iommu_req_detach detach;
    struct virtio_iommu_req_map    map;
    struct virtio_iommu_req_unmap  unmap;
    struct virtio_iommu_req_probe  probe;
};

/* ------------------------------------------------------------------ */
/* 请求                                                                */
/* ------------------------------------------------------------------ */

static bool has(const struct virtio_iommu *io, unsigned feature)
{
    return io->vd.driver_features & BIT(feature);
}

/* 驱动可读的部分至少要有多长，0 表示不认识这种请求。没有协商的请求也算不认识 */
static size_t request_len(const struct virtio_iommu *io, uint8_t type)
{
    switch (type) {
    case VIRTIO_IOMMU_T_ATTACH:
        return offsetof(struct virtio_iommu_req_attach, tail);
    case VIRTIO_IOMMU_T_DETACH:
        return offsetof(struct virtio_iommu_req_detach, tail);
    case VIRTIO_IOMMU_T_MAP:
        return has(io, VIRTIO_IOMMU_F_MAP_UNMAP) ? offsetof(struct virtio_iommu_req_map, tail) : 0;
    case VIRTIO_IOMMU_T_UNMAP:
        return has(io, VIRTIO_IOMMU_F_MAP_UNMAP) ? offsetof(struct virtio_iommu_req_unmap, tail)
                                                 : 0;
    case VIRTIO_IOMMU_T_PROBE:
        return has(io, VIRTIO_IOMMU_F_PROBE) ? offsetof(struct virtio_iommu_req_probe, properties)
                                             : 0;
    default:
        return 0;
    }
}

static bool endpoint_ok(const struct virtio_iommu *io, uint32_t ep)
{
    return ep < IOMMU_MAX_ENDPOINTS && io->endpoint_exists(io->opaque, ep);
}

static uint8_t do_attach(struct virtio_iommu *io, const struct virtio_iommu_req_attach *r)
{
    static const uint8_t zero[sizeof(r->reserved)];
    uint32_t flags = le32toh(r->flags);

    if (memcmp(r->reserved, zero, sizeof(zero)))
        return VIRTIO_IOMMU_S_INVAL;
    if ((flags & VIRTIO_IOMMU_ATTACH_F_BYPASS) && !has(io, VIRTIO_IOMMU_F_BYPASS_CONFIG))
        return VIRTIO_IOMMU_S_INVAL;
    if (!endpoint_ok(io, le32toh(r->endpoint)))
        return VIRTIO_IOMMU_S_NOENT;
    return iommu_attach(&io->space, le32toh(r->domain), le32toh(r->endpoint), flags);
}

static uint8_t do_detach(struct virtio_iommu *io, const struct virtio_iommu_req_detach *r)
{
    if (!endpoint_ok(io, le32toh(r->endpoint)))
        return VIRTIO_IOMMU_S_NOENT;
    return iommu_detach(&io->space, le32toh(r->domain), le32toh(r->endpoint));
}

/* 端点的属性，room 是驱动给属性留了多少字节 */
static uint8_t do_probe(struct virtio_iommu *io, const struct virtio_iommu_req_probe *r,
                        size_t room, struct virtio_iommu_probe_resv_mem *prop)
{
    if (!endpoint_ok(io, le32toh(r->endpoint)))
        return VIRTIO_IOMMU_S_NOENT;
    if (room < sizeof(*prop))
        return VIRTIO_IOMMU_S_INVAL;
    *prop = (struct virtio_iommu_probe_resv_mem){
        .head.type   = htole16(VIRTIO_IOMMU_PROBE_T_RESV_MEM),
        .head.length = htole16(sizeof(*prop) - sizeof(prop->head)),
        .subtype     = VIRTIO_IOMMU_RESV_MEM_T_MSI,
        .start       = htole64(io->space.resv_start),
        .end         = htole64(io->space.resv_last),
    };
    return VIRTIO_IOMMU_S_OK;
}

static uint8_t execute(struct virtio_iommu *io, const union request *r, size_t room,
                       struct virtio_iommu_probe_resv_mem *prop)
{
    switch (r->head.type) {
    case VIRTIO_IOMMU_T_ATTACH:
        return do_attach(io, &r->attach);
    case VIRTIO_IOMMU_T_DETACH:
        return do_detach(io, &r->detach);
    case VIRTIO_IOMMU_T_MAP:
        return iommu_map(&io->space, le32toh(r->map.domain), le64toh(r->map.virt_start),
                         le64toh(r->map.virt_end), le64toh(r->map.phys_start),
                         le32toh(r->map.flags));
    case VIRTIO_IOMMU_T_UNMAP:
        return iommu_unmap(&io->space, le32toh(r->unmap.domain), le64toh(r->unmap.virt_start),
                           le64toh(r->unmap.virt_end));
    default:
        return do_probe(io, &r->probe, room, prop);
    }
}

/* 处理一个请求，返回写了多少字节。返回 0 是 spec 规定的“这不是一个能回答的请求”：不认识的类
 * 型，或者太短，连状态写在哪里都不知道 */
static uint32_t handle_request(struct virtio_iommu *io, const struct vq_elem *e)
{
    struct iovec out[VIRTIO_IOMMU_QUEUE_SIZE], in[VIRTIO_IOMMU_QUEUE_SIZE];
    int n_out = vq_seg_slice(out, e->seg, e->n_out, 0, UINT64_MAX);
    int n_in  = vq_seg_slice(in, e->seg + e->n_out, e->n_in, 0, UINT64_MAX);
    struct virtio_iommu_probe_resv_mem prop = { 0 };
    struct virtio_iommu_req_tail tail = { 0 };
    size_t got, need, room, in_len = iov_len(in, n_in);
    union request r;

    memset(&r, 0, sizeof(r));
    got  = iov_read(out, n_out, 0, &r, sizeof(r));
    need = got < sizeof(r.head) ? 0 : request_len(io, r.head.type);
    if (!need || got < need || in_len < sizeof(tail)) {
        virtio_guest_warn(&io->vd, "request type %u with %zu bytes to read and %zu to write "
                          "is not one this device can answer", r.head.type, iov_len(out, n_out),
                          in_len);
        return 0;
    }
    /* 状态的位置由请求的格式定下，不是可写部分的末尾：可写部分有多长由 guest 决定。只有 PROBE
     * 在状态之前还有属性，驱动给短了就写到放得下的地方，这时 do_probe 会拒绝 */
    room = r.head.type == VIRTIO_IOMMU_T_PROBE ? sizeof(prop) : 0;
    if (room > in_len - sizeof(tail))
        room = in_len - sizeof(tail);
    tail.status = execute(io, &r, room, &prop);
    iov_write(in, n_in, 0, &prop, room);
    iov_write(in, n_in, room, &tail, sizeof(tail));
    return (uint32_t)(room + sizeof(tail));
}

static bool handle_requests(struct virtio_iommu *io)
{
    struct vq *q = &io->vd.queues[VIRTIO_IOMMU_VQ_REQUEST].vq;
    struct vq_seg seg[VIRTIO_IOMMU_QUEUE_SIZE];
    struct vq_elem e = { .seg = seg, .cap = VIRTIO_IOMMU_QUEUE_SIZE };
    unsigned left = BATCH;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            vq_push(q, &e, handle_request(io, &e));
            left--;
        }
        vq_flush(q);
        virtio_queue_notify(&io->vd, VIRTIO_IOMMU_VQ_REQUEST);
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

/* ------------------------------------------------------------------ */
/* 翻译和 fault                                                        */
/* ------------------------------------------------------------------ */

/* 没有 buffer 时丢掉，spec 允许。等驱动补上再报的话要有地方存，而 fault 的数量由出错的设备决
 * 定，没有上限 */
static bool report_fault(struct virtio_iommu *io, const struct virtio_iommu_fault *f)
{
    struct vq *q = &io->vd.queues[VIRTIO_IOMMU_VQ_EVENT].vq;
    struct vq_seg seg[VIRTIO_IOMMU_QUEUE_SIZE];
    struct vq_elem e = { .seg = seg, .cap = VIRTIO_IOMMU_QUEUE_SIZE };
    struct iovec in[VIRTIO_IOMMU_QUEUE_SIZE];
    int n;

    if (!virtio_queue_live(&io->vd, VIRTIO_IOMMU_VQ_EVENT))
        return false;
    if (vq_pop(q, &e) != VQ_GOT) {
        if (vq_broken(q))
            virtio_device_error(&io->vd, "the event queue is broken");
        return false;
    }
    if (vq_seg_len(e.seg + e.n_out, e.n_in) < sizeof(*f)) {
        vq_fail_elem(q, &e, "event buffer too small for a fault report");
        virtio_device_error(&io->vd, "the event queue is broken");
        return false;
    }
    n = vq_seg_slice(in, e.seg + e.n_out, e.n_in, 0, UINT64_MAX);
    iov_write(in, n, 0, f, sizeof(*f));
    vq_push(q, &e, sizeof(*f));
    vq_flush(q);
    virtio_queue_notify(&io->vd, VIRTIO_IOMMU_VQ_EVENT);
    return true;
}

bool virtio_iommu_translate(struct virtio_iommu *io, uint32_t ep, uint64_t addr, uint64_t len,
                            bool write, uint64_t *gpa, uint64_t *run)
{
    enum iommu_xlate x = iommu_translate(&io->space, ep, addr, len, write, gpa, run);
    struct virtio_iommu_fault f = {
        .reason   = x == IOMMU_XLATE_NO_DOMAIN ? VIRTIO_IOMMU_FAULT_R_DOMAIN
                                               : VIRTIO_IOMMU_FAULT_R_MAPPING,
        .flags    = htole32((write ? VIRTIO_IOMMU_FAULT_F_WRITE : VIRTIO_IOMMU_FAULT_F_READ) |
                            VIRTIO_IOMMU_FAULT_F_ADDRESS),
        .endpoint = htole32(ep),
        .address  = htole64(addr),
    };

    if (x == IOMMU_XLATE_OK)
        return true;
    io->faults++;
    virtio_guest_warn(&io->vd, "endpoint 0x%x: %s of 0x%" PRIx64 " refused, %s", ep,
                      write ? "write" : "read", addr,
                      x == IOMMU_XLATE_NO_DOMAIN ? "it is not attached to a domain"
                                                 : "no mapping allows it");
    if (!report_fault(io, &f))
        io->faults_lost++;
    return false;
}

/* ------------------------------------------------------------------ */
/* virtio 设备                                                         */
/* ------------------------------------------------------------------ */

static bool io_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_iommu *io = (struct virtio_iommu *)vd;

    if (qi == VIRTIO_IOMMU_VQ_REQUEST)
        return handle_requests(io);
    /* 驱动补了事件 buffer。要用的时候再去取，不需要它为此通知 */
    vq_kick_disable(&vd->queues[qi].vq);
    return false;
}

static void set_bypass(struct virtio_iommu *io, bool on)
{
    io->cfg.bypass   = on;
    io->space.bypass = on;
}

static void io_config_write(struct virtio_dev *vd, unsigned off, unsigned len, const void *buf)
{
    struct virtio_iommu *io = (struct virtio_iommu *)vd;
    const uint8_t *val = buf;

    if (off != offsetof(struct virtio_iommu_config, bypass) || len != 1 || *val > 1 ||
        !has(io, VIRTIO_IOMMU_F_BYPASS_CONFIG)) {
        virtio_guest_warn(vd, "config write of %u bytes at %u ignored, only bypass can be written",
                          len, off);
        return;
    }
    set_bypass(io, *val);
}

static void io_reset(struct virtio_dev *vd)
{
    iommu_space_reset(&((struct virtio_iommu *)vd)->space);
}

void virtio_iommu_system_reset(struct virtio_iommu *io)
{
    set_bypass(io, io->boot_bypass);
}

static const struct virtio_dev_ops io_ops = {
    .handle_queue = io_handle_queue,
    .config_write = io_config_write,
    .reset        = io_reset,
};

void virtio_iommu_init(struct virtio_iommu *io, const char *name, bool bypass,
                       uint64_t resv_start, uint64_t resv_last)
{
    io->space.granule    = PAGE_SIZE;
    io->space.resv_start = resv_start;
    io->space.resv_last  = resv_last;
    io->boot_bypass      = bypass;
    set_bypass(io, bypass);

    /* 最低的 1 是映射的粒度，其余的位表示大块映射同样高效：一次 MAP 不论多大都只占一项 */
    io->cfg.page_size_mask = htole64(~(PAGE_SIZE - 1));
    io->cfg.probe_size     = htole32(PROBE_SIZE);

    io->vd.name         = name;
    io->vd.device_id    = VIRTIO_ID_IOMMU;
    io->vd.ops          = &io_ops;
    io->vd.nr_queues    = 2;
    io->vd.queue_size   = VIRTIO_IOMMU_QUEUE_SIZE;
    /* 请求按次序执行，归还的次序没有意义 */
    io->vd.unordered_queues = 1u << VIRTIO_IOMMU_VQ_REQUEST;
    io->vd.config       = &io->cfg;
    io->vd.config_len   = sizeof(io->cfg);
    /* 不提供 INPUT_RANGE 和 DOMAIN_RANGE：整个 64 位 IOVA 空间和 32 位域号都能用。不提供
     * MMIO：中断消息的地址是保留区，驱动不必为它建映射，总线也不支持设备之间直接访问 */
    io->vd.dev_features = BIT(VIRTIO_IOMMU_F_MAP_UNMAP) | BIT(VIRTIO_IOMMU_F_PROBE) |
                          BIT(VIRTIO_IOMMU_F_BYPASS_CONFIG);
}
