/* src/virtio/mem.c — virtio 内存设备的请求队列和配置空间，见 include/virtio/mem.h */
#include <endian.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "mem_plug.h"
#include "virtio/mem.h"

_Static_assert(offsetof(struct virtio_mem, vd) == 0, "vd is cast back to struct virtio_mem");
_Static_assert(sizeof(struct virtio_mem_req) == 24, "request layout");

/* UAPI 的 struct virtio_mem_resp 按 u16 对齐，正好是协议规定的 10 字节 */
_Static_assert(sizeof(struct virtio_mem_resp) == 10, "response layout");

enum range_state { ALL_PLUGGED, ALL_UNPLUGGED, MIXED };

static enum range_state range_state(const struct virtio_mem *m, uint64_t gpa, uint64_t len)
{
    bool plugged;

    if (mem_plug_run(m->slot, gpa, len, &plugged) < len)
        return MIXED;
    return plugged ? ALL_PLUGGED : ALL_UNPLUGGED;
}

/* 所有请求共同的规则：对齐、至少一块、不出区域 */
static bool range_ok(const struct virtio_mem *m, uint64_t gpa, uint64_t len)
{
    const struct vmm_mem_slot *s = m->slot;

    /* 比起点低的 gpa 减出来是一个很大的数 */
    return len && gpa % s->blocks->block_size == 0 && gpa - s->gpa < s->size &&
           len <= s->size - (gpa - s->gpa);
}

static void update_plugged(struct virtio_mem *m)
{
    /* 不发配置变更通知：驱动从应答就知道，spec 也要求不为 plugged_size 通知 */
    m->cfg.plugged_size = htole64(m->slot->blocks->plugged_size);
}

static uint16_t do_plug(struct virtio_mem *m, uint64_t gpa, uint64_t len)
{
    if (!range_ok(m, gpa, len) || range_state(m, gpa, len) != ALL_UNPLUGGED)
        return VIRTIO_MEM_RESP_ERROR;
    if (m->slot->blocks->plugged_size + len > le64toh(m->cfg.requested_size))
        return VIRTIO_MEM_RESP_NACK;
    if (mem_plug(m->vm, gpa, len) != VMM_OK) {
        virtio_guest_warn(&m->vd, "cannot plug GPA [0x%llx, 0x%llx) now",
                          (unsigned long long)gpa, (unsigned long long)(gpa + len));
        return VIRTIO_MEM_RESP_BUSY;
    }
    return VIRTIO_MEM_RESP_ACK;
}

static uint16_t do_unplug(struct virtio_mem *m, uint64_t gpa, uint64_t len)
{
    if (!range_ok(m, gpa, len) || range_state(m, gpa, len) != ALL_PLUGGED)
        return VIRTIO_MEM_RESP_ERROR;
    mem_unplug(m->vm, gpa, len);
    return VIRTIO_MEM_RESP_ACK;
}

static uint16_t do_state(const struct virtio_mem *m, uint64_t gpa, uint64_t len, uint16_t *state)
{
    static const uint16_t states[] = {
        [ALL_PLUGGED]   = VIRTIO_MEM_STATE_PLUGGED,
        [ALL_UNPLUGGED] = VIRTIO_MEM_STATE_UNPLUGGED,
        [MIXED]         = VIRTIO_MEM_STATE_MIXED,
    };

    if (!range_ok(m, gpa, len))
        return VIRTIO_MEM_RESP_ERROR;
    *state = htole16(states[range_state(m, gpa, len)]);
    return VIRTIO_MEM_RESP_ACK;
}

static int handle_request(void *server, const struct iovec *in, int n_in,
                          const struct iovec *out, int n_out, bool *slow)
{
    struct virtio_mem *m = server;
    struct virtio_mem_resp resp = { 0 };
    struct virtio_mem_req req;
    uint64_t gpa, len;
    uint16_t type, r;

    if (iov_read(in, n_in, 0, &req, sizeof(req)) < sizeof(req) ||
        iov_len(out, n_out) < sizeof(resp))
        return -1;
    /* 三种带参数的请求，参数的布局相同 */
    gpa  = le64toh(req.u.plug.addr);
    len  = le16toh(req.u.plug.nb_blocks) * m->slot->blocks->block_size;
    type = le16toh(req.type);
    switch (type) {
    case VIRTIO_MEM_REQ_PLUG:
        r = do_plug(m, gpa, len);
        break;
    case VIRTIO_MEM_REQ_UNPLUG:
        r = do_unplug(m, gpa, len);
        break;
    case VIRTIO_MEM_REQ_UNPLUG_ALL:
        mem_unplug(m->vm, m->slot->gpa, m->slot->size);
        r = VIRTIO_MEM_RESP_ACK;
        break;
    case VIRTIO_MEM_REQ_STATE:
        r = do_state(m, gpa, len, &resp.u.state.state);
        break;
    default:
        r = VIRTIO_MEM_RESP_ERROR;
        break;
    }
    if (r == VIRTIO_MEM_RESP_ERROR)
        virtio_guest_warn(&m->vd, "request type %u for GPA 0x%llx, 0x%llx bytes is not valid", type,
                          (unsigned long long)gpa, (unsigned long long)len);
    update_plugged(m);
    /* 分配和释放整块内存、更新内核后端的映射，都比处理一个请求慢得多 */
    *slow = type != VIRTIO_MEM_REQ_STATE;
    resp.type = htole16(r);
    return (int)iov_write(out, n_out, 0, &resp, sizeof(resp));
}

static bool mem_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    return virtio_msgq_run(&((struct virtio_mem *)vd)->req, vd, qi);
}

static const struct virtio_dev_ops mem_ops = {
    .handle_queue = mem_handle_queue,
};

void virtio_mem_request(struct virtio_mem *m, uint64_t size)
{
    m->cfg.requested_size = htole64(size);
    virtio_config_changed(&m->vd);
}

void virtio_mem_system_reset(struct virtio_mem *m)
{
    mem_unplug(m->vm, m->slot->gpa, m->slot->size);
    update_plugged(m);
}

void virtio_mem_init(struct virtio_mem *m, const char *name, struct vmm_vm *vm, uint64_t gpa,
                     uint64_t requested_size)
{
    m->vm   = vm;
    m->slot = mem_find_slot(vm, gpa);
    m->cfg  = (struct virtio_mem_config){
        .block_size         = htole64(m->slot->blocks->block_size),
        .addr               = htole64(gpa),
        .region_size        = htole64(m->slot->size),
        .usable_region_size = htole64(m->slot->size),
        .requested_size     = htole64(requested_size),
    };
    m->req.handle    = handle_request;
    m->req.server    = m;
    m->req.min_shape = "a request needs 24 bytes and room for a response of 10 bytes";

    m->vd.name         = name;
    m->vd.device_id    = VIRTIO_ID_MEM;
    m->vd.dev_features = 1ULL << VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE;
    m->vd.ops          = &mem_ops;
    m->vd.nr_queues    = 1;
    m->vd.queue_size   = VIRTIO_MEM_QUEUE_SIZE;
    m->vd.config       = &m->cfg;
    m->vd.config_len   = sizeof(m->cfg);
}
