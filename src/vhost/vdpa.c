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
#include <linux/virtio_ring.h>

#include "vmm.h"
#include "memory.h"
#include "io/event_loop.h"
#include "vhost/vhost.h"
#include "vhost/vdpa.h"

#define BIT(n) (1ULL << (n))

/* 0..23 和 50 以上是设备类型自己的 feature（spec 第 6 章），照转 */
#define DEVICE_TYPE_BITS ((BIT(24) - 1) | ~(BIT(50) - 1))

/* 24..49 是环和 transport 的 feature。只转这几位：它们只约定环的用法，由设备
 * 实现，本进程的 PCI transport 不必配合。别的位要么要 transport 提供寄存器
 * （NOTIFICATION_DATA、RING_RESET 等），要么是 legacy 接口的；RING_PACKED 也
 * 不转，因为队列参数的检查和 VRING_BASE 的编码都按 split ring 做 */
#define RING_BITS (BIT(VIRTIO_F_VERSION_1) | BIT(VIRTIO_RING_F_INDIRECT_DESC) |       \
                   BIT(VIRTIO_RING_F_EVENT_IDX) | BIT(VIRTIO_F_IN_ORDER) |            \
                   BIT(VIRTIO_F_ORDER_PLATFORM))

/* 必须的后端 feature，理由见 vdpa.h 文件头 */
#define BACKEND_REQUIRED (BIT(VHOST_BACKEND_F_IOTLB_MSG_V2) | BIT(VHOST_BACKEND_F_IOTLB_PERSIST))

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
/* 中断                                                                */
/* ------------------------------------------------------------------ */

/* 让设备手上的 call eventfd 跟上 transport 的中断路由。只管运行中、已启用
 * 的队列：别的队列在启动时才交给设备 */
static void call_sync(struct vdpa_dev *v, unsigned qi)
{
    int want;

    if (!(v->vd.status & VIRTIO_CONFIG_S_DRIVER_OK) || !v->vd.queues[qi].enabled)
        return;
    want = v->vd.transport->queue_irqfd(&v->vd, qi);

    if (want < 0)
        want = v->call_relay[qi].fd;
    if (want == v->call_given[qi] ||
        vhost_vring_set_call(v->fd, v->vd.name, qi, want) != VMM_OK)
        return;
    v->call_given[qi] = want;
    vmm_dbg("%s: queue %u interrupts %s", v->vd.name, qi,
            want == v->call_relay[qi].fd ? "relayed by the I/O thread" : "go to KVM via irqfd");
}

static bool relay_read(int fd, const char *name)
{
    uint64_t n;

    if (read(fd, &n, sizeof(n)) == sizeof(n))
        return true;
    if (errno != EAGAIN)
        vmm_err("%s: read(eventfd) failed: %s", name, strerror(errno));
    return false;
}

static void call_relay_fire(void *opaque, int fd, uint32_t events)
{
    struct vdpa_relay *r = opaque;
    struct vmm_vm *vm = r->v->vd.vm;

    (void)events;
    if (!relay_read(fd, r->v->vd.name))
        return;
    pthread_mutex_lock(&vm->io_lock);
    virtio_queue_raise(&r->v->vd, r->qi);
    pthread_mutex_unlock(&vm->io_lock);
}

static void config_relay_fire(void *opaque, int fd, uint32_t events)
{
    struct vdpa_relay *r = opaque;
    struct vdpa_dev *v = r->v;

    (void)events;
    if (!relay_read(fd, v->vd.name))
        return;
    pthread_mutex_lock(&v->vd.vm->io_lock);
    if (get_status(v) & VIRTIO_CONFIG_S_NEEDS_RESET)
        virtio_device_error(&v->vd, "the vDPA device needs reset");
    else
        virtio_config_changed(&v->vd);
    pthread_mutex_unlock(&v->vd.vm->io_lock);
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
    v->call_given[qi] = -1;
    call_sync(v, qi);
    if (v->call_given[qi] < 0)
        return VMM_ERR_SYS;
    return vdpa_ioctl(v, VHOST_VDPA_SET_VRING_ENABLE, &on, "VHOST_VDPA_SET_VRING_ENABLE");
}

static void vdpa_driver_ok(struct virtio_dev *vd)
{
    struct vdpa_dev *v = to_vdpa(vd);
    uint8_t status;
    unsigned qi;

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
        call_sync(to_vdpa(vd), qi);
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

/* 每个 RAM slot 映射成 iova=GPA。设备支持批量时包成一批，硬件设备每批只
 * 更新一次页表 */
static int map_ram(struct vdpa_dev *v, struct vmm_vm *vm, uint64_t backend)
{
    struct vhost_vdpa_iova_range range;
    const struct vmm_mem_slot *s;
    bool batch = backend & BIT(VHOST_BACKEND_F_IOTLB_BATCH);
    int r = VMM_OK;

    if (vdpa_ioctl(v, VHOST_VDPA_GET_IOVA_RANGE, &range, "VHOST_VDPA_GET_IOVA_RANGE"))
        return VMM_ERR_SYS;
    if (batch && iotlb_send(v, VHOST_IOTLB_BATCH_BEGIN, 0, 0, 0))
        return VMM_ERR_SYS;
    for (s = mem_next_ram_slot(vm, 0); s && r == VMM_OK; s = mem_next_ram_slot(vm, s->gpa + s->size)) {
        if (s->gpa < range.first || s->gpa + s->size - 1 > range.last) {
            vmm_err("%s: guest RAM 0x%llx-0x%llx is outside the IOVA range 0x%llx-0x%llx "
                    "the vDPA device can address", v->vd.name, (unsigned long long)s->gpa,
                    (unsigned long long)(s->gpa + s->size - 1),
                    (unsigned long long)range.first, (unsigned long long)range.last);
            r = VMM_ERR_INVAL;
            break;
        }
        r = iotlb_send(v, VHOST_IOTLB_UPDATE, s->gpa, s->size, (uint64_t)(uintptr_t)s->hva);
    }
    if (batch && iotlb_send(v, VHOST_IOTLB_BATCH_END, 0, 0, 0) && r == VMM_OK)
        r = VMM_ERR_SYS;
    return r;
}

static int negotiate_backend(struct vdpa_dev *v, uint64_t *out)
{
    uint64_t have, want;

    if (vdpa_ioctl(v, VHOST_GET_BACKEND_FEATURES, &have, "VHOST_GET_BACKEND_FEATURES"))
        return VMM_ERR_SYS;
    if ((have & BACKEND_REQUIRED) != BACKEND_REQUIRED) {
        vmm_err("%s: the vhost-vdpa backend features 0x%llx lack IOTLB_MSG_V2 or "
                "IOTLB_PERSIST (needs 0x%llx)", v->vd.name, (unsigned long long)have,
                (unsigned long long)BACKEND_REQUIRED);
        return VMM_ERR_INVAL;
    }
    want = BACKEND_REQUIRED | (have & BIT(VHOST_BACKEND_F_IOTLB_BATCH));
    if (vdpa_ioctl(v, VHOST_SET_BACKEND_FEATURES, &want, "VHOST_SET_BACKEND_FEATURES"))
        return VMM_ERR_SYS;
    *out = want;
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
    vd->dev_features = v->features & (DEVICE_TYPE_BITS | RING_BITS);
    vd->nr_queues    = nvqs;
    /* split ring 的大小必须是 2 的幂，取不超过设备上限的最大一个 */
    vd->queue_size   = (uint16_t)(1u << (31 - __builtin_clz(num)));
    vd->config_len   = cfg_size;
    return VMM_OK;
}

static int relay_add(struct vdpa_relay *r, struct vdpa_dev *v, unsigned qi,
                     struct event_loop *loop, evl_handler_fn fn)
{
    r->v  = v;
    r->qi = qi;
    r->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (r->fd < 0) {
        vmm_err("%s: eventfd failed: %s", v->vd.name, strerror(errno));
        return VMM_ERR_SYS;
    }
    return evl_add(loop, r->fd, EPOLLIN, fn, r);
}

int vdpa_dev_init(struct vdpa_dev *v, int fd, uint32_t device_id, const char *name,
                  struct vmm_vm *vm, struct event_loop *loop)
{
    uint64_t backend;
    unsigned qi;
    int r;

    v->fd           = fd;
    v->vd.name      = name;
    v->vd.ops       = &vdpa_ops;
    v->vd.offloaded = true;
    r = vdpa_ioctl(v, VHOST_SET_OWNER, NULL, "VHOST_SET_OWNER");
    if (r == VMM_OK)
        r = probe(v, device_id);
    if (r == VMM_OK)
        r = negotiate_backend(v, &backend);
    if (r == VMM_OK)
        r = map_ram(v, vm, backend);
    if (r != VMM_OK)
        return r;
    for (qi = 0; qi < v->vd.nr_queues; qi++) {
        v->call_given[qi] = -1;
        r = relay_add(&v->call_relay[qi], v, qi, loop, call_relay_fire);
        if (r != VMM_OK)
            return r;
    }
    r = relay_add(&v->config_relay, v, 0, loop, config_relay_fire);
    if (r == VMM_OK)
        r = vdpa_ioctl(v, VHOST_VDPA_SET_CONFIG_CALL, &v->config_relay.fd,
                       "VHOST_VDPA_SET_CONFIG_CALL");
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
