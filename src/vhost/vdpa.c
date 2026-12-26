/* src/vhost/vdpa.c — 以 vhost-vdpa 设备为后端的 virtio 设备，设计见
 * include/vhost/vdpa.h */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <linux/vhost.h>
#include <linux/virtio_config.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "vhost/vhost.h"
#include "vhost/vdpa.h"

#define BIT(n) (1ULL << (n))

/* 0..23 和 50 以上是设备类型自己的 feature（spec 第 6 章），照转 */
#define DEVICE_TYPE_BITS ((BIT(24) - 1) | ~(BIT(50) - 1))

/* 设备有就要求的后端 feature，PERSIST 的含义见 vdpa.h 文件头 */
#define BACKEND_OPTIONAL (BIT(VHOST_BACKEND_F_IOTLB_BATCH) | BIT(VHOST_BACKEND_F_IOTLB_PERSIST))

#define STATUS_NEGOTIATED (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |      \
                           VIRTIO_CONFIG_S_FEATURES_OK)

/* 配置空间一次访问的上限：transport 的寄存器访问最宽 8 字节 */
#define CONFIG_ACCESS_MAX 8

static struct vdpa_dev *to_vdpa(struct virtio_dev *vd)
{
    return (struct vdpa_dev *)vd;
}

static int vdpa_ioctl(struct vdpa_dev *v, unsigned long req, void *arg, const char *what)
{
    return vhost_ioctl(v->fd, req, arg, v->vd.name, what);
}

static int set_status(struct vdpa_dev *v, uint8_t status)
{
    return vdpa_ioctl(v, VHOST_VDPA_SET_STATUS, &status, "VHOST_VDPA_SET_STATUS");
}

/* 读失败时返回 FAILED，调用方都把它当作设备没能进入要求的状态 */
static uint8_t get_status(struct vdpa_dev *v)
{
    uint8_t status;

    if (vdpa_ioctl(v, VHOST_VDPA_GET_STATUS, &status, "VHOST_VDPA_GET_STATUS") != VMM_OK)
        return VIRTIO_CONFIG_S_FAILED;
    return status;
}

/* ------------------------------------------------------------------ */
/* 配置变更                                                            */
/* ------------------------------------------------------------------ */

static void config_relay_fire(void *opaque, int fd, uint32_t events)
{
    struct vdpa_dev *v = opaque;

    (void)events;
    if (!vhost_eventfd_read(fd, v->vd.name))
        return;
    lock_take(&v->vd.vm->io_lock);
    if (get_status(v) & VIRTIO_CONFIG_S_NEEDS_RESET)
        virtio_device_error(&v->vd, "the vDPA device needs reset");
    else
        virtio_config_changed(&v->vd);
    lock_release(&v->vd.vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* IOTLB                                                               */
/* ------------------------------------------------------------------ */

static int iotlb_send(struct vdpa_dev *v, uint8_t type, uint64_t iova, uint64_t size,
                      uint64_t uaddr)
{
    struct vhost_msg_v2 m = {
        .type  = VHOST_IOTLB_MSG_V2,
        .iotlb = { .iova = iova, .size = size, .uaddr = uaddr,
                   .perm = VHOST_ACCESS_RW, .type = type },
    };

    if (write(v->fd, &m, sizeof(m)) == (ssize_t)sizeof(m))
        return VMM_OK;
    vmm_err("%s: IOTLB message type %u (iova 0x%llx size 0x%llx) failed: %s", v->vd.name,
            type, (unsigned long long)iova, (unsigned long long)size, strerror(errno));
    return VMM_ERR_SYS;
}

/* 映射 [gpa, gpa+len)，iova=GPA。block 非 0 时每块一条消息：解除映射时内核把和给出的范围有
 * 重叠的映射整条去掉，所以将来可能分开拔出的块必须是分开的映射。失败时前面的留着 */
static int map_range(struct vdpa_dev *v, uint64_t gpa, uint64_t len, uint64_t block, void *hva)
{
    uint64_t off, step = block ? block : len;

    for (off = 0; off < len; off += step)
        if (iotlb_send(v, VHOST_IOTLB_UPDATE, gpa + off, step,
                       (uint64_t)(uintptr_t)hva + off) != VMM_OK)
            return VMM_ERR_SYS;
    return VMM_OK;
}

/* 设备支持批量时，两次调用之间的消息只让硬件更新一次页表 */
static int iotlb_batch(struct vdpa_dev *v, bool begin)
{
    return v->iotlb_batch ? iotlb_send(v, begin ? VHOST_IOTLB_BATCH_BEGIN : VHOST_IOTLB_BATCH_END,
                                       0, 0, 0) : VMM_OK;
}

/* 映射此刻的全部 guest 内存，again 表示 vhost-vdpa 里还记着以前的映射 */
static int map_all(struct vdpa_dev *v, bool again)
{
    int r = iotlb_batch(v, true);
    struct mem_range m;
    uint64_t gpa;

    if (r != VMM_OK)
        return r;
    for (gpa = 0; r == VMM_OK && mem_next_range(v->vm, gpa, &m); gpa = m.gpa + m.len) {
        if (again)
            r = iotlb_send(v, VHOST_IOTLB_INVALIDATE, m.gpa, m.len, 0);
        if (r == VMM_OK)
            r = map_range(v, m.gpa, m.len, m.block, m.hva);
    }
    return iotlb_batch(v, false) != VMM_OK ? VMM_ERR_SYS : r;
}

/* ------------------------------------------------------------------ */
/* virtio_dev_ops                                                      */
/* ------------------------------------------------------------------ */

/* 驱动看到的平台没有 IOMMU，设备访问的地址就是 GPA。GPA 到 HVA 的翻译由
 * 本进程写进 IOTLB，是本进程和设备之间的约定，所以 ACCESS_PLATFORM 不提供
 * 给 guest，设备提供时向它确认 */
static bool vdpa_accept_features(struct virtio_dev *vd, uint64_t features)
{
    struct vdpa_dev *v = to_vdpa(vd);
    uint64_t f = features | (v->features & BIT(VIRTIO_F_ACCESS_PLATFORM));

    if (vdpa_ioctl(v, VHOST_SET_FEATURES, &f, "VHOST_SET_FEATURES") != VMM_OK ||
        set_status(v, STATUS_NEGOTIATED) != VMM_OK)
        return false;
    if (!(get_status(v) & VIRTIO_CONFIG_S_FEATURES_OK)) {
        vmm_warn("%s: the vDPA device refused features 0x%llx", vd->name,
                 (unsigned long long)f);
        return false;
    }
    return true;
}

static int vdpa_set_call(struct vhost_call *c, int fd)
{
    struct vhost_vring_file f = { .index = c->qi, .fd = fd };

    return vdpa_ioctl(to_vdpa(c->vd), VHOST_SET_VRING_CALL, &f, "VHOST_SET_VRING_CALL");
}

static int queue_start(struct vdpa_dev *v, unsigned qi)
{
    const struct virtio_queue *q = &v->vd.queues[qi];
    struct vhost_vring_cfg c = {
        .index   = qi,
        .num     = q->size,
        .desc    = q->addr[VIRTIO_RING_DESC],
        .avail   = q->addr[VIRTIO_RING_DRIVER],
        .used    = q->addr[VIRTIO_RING_DEVICE],
        .kick_fd = q->kick_fd,
    };
    struct vhost_vring_state on = { .index = qi, .num = 1 };

    if (vhost_vring_setup(v->fd, v->vd.name, &c) != VMM_OK)
        return VMM_ERR_SYS;
    /* 设备复位会丢掉 call（vdpa_sim 把队列回调清空），每次启动都重新下发 */
    v->call[qi].given = -1;
    if (vhost_call_sync(&v->call[qi]) != VMM_OK)
        return VMM_ERR_SYS;
    return vdpa_ioctl(v, VHOST_VDPA_SET_VRING_ENABLE, &on, "VHOST_VDPA_SET_VRING_ENABLE");
}

static void vdpa_driver_ok(struct virtio_dev *vd)
{
    struct vdpa_dev *v = to_vdpa(vd);
    uint8_t status;
    unsigned qi;

    /* 之前一定有过复位，驱动从写 0 开始 */
    if (!v->iotlb_persist && map_all(v, true) != VMM_OK) {
        virtio_device_error(vd, "guest memory cannot be mapped again after a reset");
        return;
    }
    for (qi = 0; qi < vd->nr_queues; qi++)
        if (vd->queues[qi].enabled && queue_start(v, qi) != VMM_OK) {
            virtio_device_error(vd, "the vDPA device refused a queue");
            return;
        }
    if (set_status(v, STATUS_NEGOTIATED | VIRTIO_CONFIG_S_DRIVER_OK) != VMM_OK) {
        virtio_device_error(vd, "the vDPA device refused DRIVER_OK");
        return;
    }
    status = get_status(v);
    if (!(status & VIRTIO_CONFIG_S_DRIVER_OK) ||
        (status & (VIRTIO_CONFIG_S_NEEDS_RESET | VIRTIO_CONFIG_S_FAILED))) {
        vmm_warn("%s: the vDPA device reports status 0x%02x after DRIVER_OK", vd->name, status);
        virtio_device_error(vd, "the vDPA device did not start");
        return;
    }
    vmm_dbg("%s: vDPA device running, features 0x%llx", vd->name,
            (unsigned long long)vd->driver_features);
}

static void vdpa_reset(struct virtio_dev *vd)
{
    set_status(to_vdpa(vd), 0);
}

static void vdpa_irq_routing_changed(struct virtio_dev *vd)
{
    unsigned qi;

    for (qi = 0; qi < vd->nr_queues; qi++)
        vhost_call_sync(&to_vdpa(vd)->call[qi]);
}

/* vhost_vdpa_config 后面跟数据 */
union config_buf {
    struct vhost_vdpa_config hdr;
    uint8_t raw[sizeof(struct vhost_vdpa_config) + CONFIG_ACCESS_MAX];
};

/* [off, off+len) 里落在配置空间内的字节数 */
static unsigned config_span(const struct virtio_dev *vd, unsigned off, unsigned len)
{
    unsigned n = off < vd->config_len ? vd->config_len - off : 0;

    return n < len ? n : len;
}

static void vdpa_config_read(struct virtio_dev *vd, unsigned off, unsigned len, void *buf)
{
    union config_buf c = { .hdr = { .off = off, .len = config_span(vd, off, len) } };

    memset(buf, 0, len);
    if (c.hdr.len == 0 || len > CONFIG_ACCESS_MAX ||
        vdpa_ioctl(to_vdpa(vd), VHOST_VDPA_GET_CONFIG, &c, "VHOST_VDPA_GET_CONFIG") != VMM_OK)
        return;
    memcpy(buf, c.hdr.buf, c.hdr.len);
}

static void vdpa_config_write(struct virtio_dev *vd, unsigned off, unsigned len,
                              const void *buf)
{
    union config_buf c = { .hdr = { .off = off, .len = config_span(vd, off, len) } };

    if (c.hdr.len == 0 || len > CONFIG_ACCESS_MAX)
        return;
    memcpy(c.hdr.buf, buf, c.hdr.len);
    vdpa_ioctl(to_vdpa(vd), VHOST_VDPA_SET_CONFIG, &c, "VHOST_VDPA_SET_CONFIG");
}

static const struct virtio_dev_ops vdpa_ops = {
    .accept_features     = vdpa_accept_features,
    .reset               = vdpa_reset,
    .driver_ok           = vdpa_driver_ok,
    .config_read         = vdpa_config_read,
    .config_write        = vdpa_config_write,
    .irq_routing_changed = vdpa_irq_routing_changed,
};

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

static int mem_changed(void *opaque, uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    struct vdpa_dev *v = opaque;
    struct mem_range range = { 0 };
    int r = iotlb_batch(v, true);

    if (r == VMM_OK && plugged) {
        mem_next_range(v->vm, gpa, &range);
        r = map_range(v, gpa, len, block, range.hva);
    }
    /* 映射到一半失败时撤掉前面的，没映射过的部分内核不当作错误 */
    if (r != VMM_OK || !plugged)
        iotlb_send(v, VHOST_IOTLB_INVALIDATE, gpa, len, 0);
    return iotlb_batch(v, false) != VMM_OK ? VMM_ERR_SYS : r;
}

/* 可插拔的区域一开始就整个查，免得运行到一半才发现有些块插不上 */
static int check_iova_range(struct vdpa_dev *v)
{
    struct vhost_vdpa_iova_range range;
    const struct vmm_mem_slot *s;

    if (vdpa_ioctl(v, VHOST_VDPA_GET_IOVA_RANGE, &range, "VHOST_VDPA_GET_IOVA_RANGE"))
        return VMM_ERR_SYS;
    for (s = mem_next_slot(v->vm, 0); s; s = mem_next_slot(v->vm, s->gpa + s->size))
        if (s->gpa < range.first || s->gpa + s->size - 1 > range.last) {
            vmm_err("%s: guest memory 0x%llx-0x%llx is outside the IOVA range 0x%llx-0x%llx "
                    "the vDPA device can address", v->vd.name, (unsigned long long)s->gpa,
                    (unsigned long long)(s->gpa + s->size - 1),
                    (unsigned long long)range.first, (unsigned long long)range.last);
            return VMM_ERR_INVAL;
        }
    return VMM_OK;
}

static int map_ram(struct vdpa_dev *v)
{
    int r;

    /* vhost-vdpa 映射一段内存时就把页钉住 */
    if (mem_forbid_discard(v->vm, v->vd.name) != VMM_OK)
        return VMM_ERR_INVAL;
    r = check_iova_range(v);
    if (r != VMM_OK)
        return r;
    mem_share_layout(v->vm, v->vd.name);
    r = map_all(v, false);
    v->mem = (struct mem_listener){ .changed = mem_changed, .opaque = v };
    mem_add_listener(v->vm, &v->mem);
    return r;
}

static int negotiate_backend(struct vdpa_dev *v)
{
    uint64_t have, want;

    if (vdpa_ioctl(v, VHOST_GET_BACKEND_FEATURES, &have, "VHOST_GET_BACKEND_FEATURES"))
        return VMM_ERR_SYS;
    if (!(have & BIT(VHOST_BACKEND_F_IOTLB_MSG_V2))) {
        vmm_err("%s: the vhost-vdpa backend features 0x%llx lack IOTLB_MSG_V2", v->vd.name,
                (unsigned long long)have);
        return VMM_ERR_INVAL;
    }
    want = BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) | (have & BACKEND_OPTIONAL);
    if (vdpa_ioctl(v, VHOST_SET_BACKEND_FEATURES, &want, "VHOST_SET_BACKEND_FEATURES"))
        return VMM_ERR_SYS;
    v->iotlb_batch   = want & BIT(VHOST_BACKEND_F_IOTLB_BATCH);
    v->iotlb_persist = want & BIT(VHOST_BACKEND_F_IOTLB_PERSIST);
    return VMM_OK;
}

/* 设备的形状：类型、feature、队列数和大小、配置空间大小 */
static int probe(struct vdpa_dev *v, uint32_t device_id)
{
    struct virtio_dev *vd = &v->vd;
    uint32_t id, nvqs, cfg_size;
    uint16_t num;

    if (vdpa_ioctl(v, VHOST_VDPA_GET_DEVICE_ID, &id, "VHOST_VDPA_GET_DEVICE_ID") ||
        vdpa_ioctl(v, VHOST_GET_FEATURES, &v->features, "VHOST_GET_FEATURES") ||
        vdpa_ioctl(v, VHOST_VDPA_GET_VQS_COUNT, &nvqs, "VHOST_VDPA_GET_VQS_COUNT") ||
        vdpa_ioctl(v, VHOST_VDPA_GET_VRING_NUM, &num, "VHOST_VDPA_GET_VRING_NUM") ||
        vdpa_ioctl(v, VHOST_VDPA_GET_CONFIG_SIZE, &cfg_size, "VHOST_VDPA_GET_CONFIG_SIZE"))
        return VMM_ERR_SYS;
    if (id != device_id) {
        vmm_err("%s: the vDPA device has virtio device ID %u, this device type needs %u",
                vd->name, id, device_id);
        return VMM_ERR_INVAL;
    }
    if (!(v->features & BIT(VIRTIO_F_VERSION_1))) {
        vmm_err("%s: the vDPA device features 0x%llx lack VERSION_1", vd->name,
                (unsigned long long)v->features);
        return VMM_ERR_INVAL;
    }
    if (nvqs == 0 || nvqs > VIRTIO_MAX_QUEUES || num == 0) {
        vmm_err("%s: the vDPA device has %u queues of up to %u entries, supported are "
                "1..%u queues", vd->name, nvqs, num, VIRTIO_MAX_QUEUES);
        return VMM_ERR_INVAL;
    }
    vd->device_id    = (uint16_t)device_id;
    vd->dev_features = v->features & (DEVICE_TYPE_BITS | VHOST_RING_FEATURES);
    vd->nr_queues    = nvqs;
    /* split ring 的大小必须是 2 的幂，取不超过设备上限的最大一个 */
    vd->queue_size   = (uint16_t)(1u << (31 - __builtin_clz(num)));
    vd->config_len   = cfg_size;
    return VMM_OK;
}

/* 配置变更的中转 eventfd，交给设备 */
static int config_relay_init(struct vdpa_dev *v, struct event_loop *loop)
{
    int r;

    v->config_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (v->config_fd < 0) {
        vmm_err("%s: eventfd failed: %s", v->vd.name, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(loop, v->config_fd, EPOLLIN, config_relay_fire, v);
    if (r != VMM_OK)
        return r;
    return vdpa_ioctl(v, VHOST_VDPA_SET_CONFIG_CALL, &v->config_fd,
                      "VHOST_VDPA_SET_CONFIG_CALL");
}

int vdpa_dev_init(struct vdpa_dev *v, int fd, uint32_t device_id, const char *name,
                  struct vmm_vm *vm, struct event_loop *loop)
{
    unsigned qi;
    int r;

    v->fd           = fd;
    v->vm           = vm;
    v->vd.name      = name;
    v->vd.ops       = &vdpa_ops;
    v->vd.offloaded = true;
    r = vdpa_ioctl(v, VHOST_SET_OWNER, NULL, "VHOST_SET_OWNER");
    if (r == VMM_OK)
        r = probe(v, device_id);
    if (r == VMM_OK)
        r = negotiate_backend(v);
    if (r == VMM_OK)
        r = map_ram(v);
    if (r != VMM_OK)
        return r;
    for (qi = 0; qi < v->vd.nr_queues; qi++) {
        v->call[qi] = (struct vhost_call){ .vd = &v->vd, .qi = qi,
                                           .set_call = vdpa_set_call };
        r = vhost_call_init(&v->call[qi], loop);
        if (r != VMM_OK)
            return r;
    }
    r = config_relay_init(v, loop);
    if (r != VMM_OK)
        return r;
    vmm_info("%s: vDPA device, features 0x%llx (offered 0x%llx), %u queues of %u, "
             "config %u bytes", name, (unsigned long long)v->features,
             (unsigned long long)v->vd.dev_features, v->vd.nr_queues, v->vd.queue_size,
             v->vd.config_len);
    return VMM_OK;
}

int vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id,
                  const char *name, struct vmm_vm *vm, struct event_loop *loop)
{
    int fd, r;

    if (vm->mem.ram_fd < 0) {
        vmm_err("%s: a vDPA device needs guest RAM in shared memory (--mem-backend memfd): "
                "vhost-vdpa skips private anonymous mappings when it maps guest RAM", name);
        return VMM_ERR_INVAL;
    }
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        vmm_err("%s: cannot open %s: %s", name, path, strerror(errno));
        return VMM_ERR_SYS;
    }
    r = vdpa_dev_init(v, fd, device_id, name, vm, loop);
    if (r != VMM_OK)
        close(fd);
    return r;
}
