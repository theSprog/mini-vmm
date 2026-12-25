/* src/virtio/pci_transport.c — VirtIO modern PCI transport，布局和约定见
 * include/virtio/pci_transport.h */
#include <endian.h>
#include <string.h>
#include <linux/virtio_pci.h>

#include "vmm.h"
#include "kvm_wrappers.h"
#include "opts.h"
#include "virtio/pci_transport.h"

/* Red Hat 的 vendor ID，spec 规定所有 virtio PCI 设备都用它；modern 设备的
 * device ID 是 0x1040 加 virtio device ID */
#define VIRTIO_PCI_VENDOR_ID       0x1AF4
#define VIRTIO_PCI_DEVICE_ID_BASE  0x1040
/* spec 对 non-transitional 设备的建议：revision 至少为 1、subsystem device ID
 * 至少为 0x40，免得 legacy 驱动绑上来 */
#define VIRTIO_PCI_REVISION        1
#define VIRTIO_PCI_SUBSYS_ID       0x40

/* class code 0xFF：不属于任何已定义的类。virtio 驱动只按 vendor/device ID 匹配 */
#define VIRTIO_PCI_CLASS           0xFF0000u

/* ISR 的 bit 0，linux/virtio_pci.h 只给 bit 1 起了名字 */
#define ISR_QUEUE                  0x1

static struct virtio_pci *to_vp(struct virtio_dev *vd)
{
    return vd->transport_data;
}

/* ------------------------------------------------------------------ */
/* 中断                                                                */
/* ------------------------------------------------------------------ */

/* 队列通知可能在别的线程上发出，不持 io_lock。“MSI-X 开着没有、发哪个向量、ISR 是
 * 多少”要在一把锁里看完并发出去，否则驱动恰好在中间打开 MSI-X 时，这次通知既没有
 * 消息也没有电平。这把锁就是 PCI 核心保护中断状态的 irq_lock，isr、queue_vector 和
 * config_vector 也归它保护 */

/* INTx 电平就是 ISR != 0，MSI-X 打开时由 PCI 核心挡住不上线。持 irq_lock */
static void isr_set(struct virtio_pci *vp, uint8_t isr)
{
    vp->isr = isr;
    pci_set_irq_locked(&vp->pci, isr != 0);
}

/* 持 irq_lock */
static void vector_notify(struct virtio_pci *vp, uint16_t vector)
{
    if (vector != VIRTIO_MSI_NO_VECTOR)
        pci_msix_notify_locked(&vp->pci, vector);
}

static void vp_notify_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_pci *vp = to_vp(vd);

    lock_take(&vp->pci.irq_lock);
    if (pci_msix_enabled(&vp->pci))
        vector_notify(vp, vp->queue_vector[qi]);
    else
        isr_set(vp, vp->isr | ISR_QUEUE);
    lock_release(&vp->pci.irq_lock);
}

static void vp_notify_config(struct virtio_dev *vd)
{
    struct virtio_pci *vp = to_vp(vd);

    lock_take(&vp->pci.irq_lock);
    isr_set(vp, vp->isr | VIRTIO_PCI_ISR_CONFIG);
    if (pci_msix_enabled(&vp->pci))
        vector_notify(vp, vp->config_vector);
    lock_release(&vp->pci.irq_lock);
}

static void vp_bus_master_changed(struct pci_device *d, bool on)
{
    virtio_set_dma(((struct virtio_pci *)d)->vd, on);
}

static void vp_reset(struct virtio_dev *vd)
{
    struct virtio_pci *vp = to_vp(vd);
    unsigned i;

    vp->device_feature_select = 0;
    vp->driver_feature_select = 0;
    vp->queue_select = 0;
    lock_take(&vp->pci.irq_lock);
    vp->config_vector = VIRTIO_MSI_NO_VECTOR;
    for (i = 0; i < VIRTIO_MAX_QUEUES; i++)
        vp->queue_vector[i] = VIRTIO_MSI_NO_VECTOR;
    isr_set(vp, 0);
    lock_release(&vp->pci.irq_lock);
    /* 屏蔽期间积下的 pending 属于复位之前的通知，留着的话解除屏蔽时会补发，
     * 而 spec 规定复位之后不得再发通知 */
    for (i = 0; i < vp->pci.msix_vectors; i++)
        pci_msix_clear_pending(&vp->pci, i);
}

/* 只有 MSI-X 打开、队列映射到的那一项此刻挂着 irqfd 时，写 eventfd 才等于
 * vp_notify_queue；INTx 要置 ISR，被屏蔽的项要记 pending，都得经过本进程 */
static int vp_queue_irqfd(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_pci *vp = to_vp(vd);
    uint16_t v = vp->queue_vector[qi];

    if (!pci_msix_enabled(&vp->pci) || v == VIRTIO_MSI_NO_VECTOR)
        return -1;
    return pci_msix_irqfd(&vp->pci, v);
}

static void vp_msix_irqfd_changed(struct pci_device *d)
{
    virtio_irq_routing_changed(((struct virtio_pci *)d)->vd);
}

static int vp_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    struct virtio_pci *vp = opaque;
    enum gpa_status st;

    /* 不用 pci_dma_map：它读配置空间，而数据面不持 io_lock */
    if (vp->vd->dma_blocked) {
        virtio_guest_warn(vp->vd, "DMA map GPA [0x%llx,+0x%llx) with bus master disabled refused",
                          (unsigned long long)gpa, (unsigned long long)len);
        return VMM_ERR_GUEST;
    }
    st = gpa_to_hva(vp->pci.bus->vm, gpa, len, hva);
    if (st == GPA_OK)
        return VMM_OK;
    virtio_guest_warn(vp->vd, "DMA map GPA [0x%llx,+0x%llx): %s", (unsigned long long)gpa,
                      (unsigned long long)len, gpa_status_str(st));
    return VMM_ERR_GUEST;
}

static const struct virtio_transport_ops vp_transport_ops = {
    .notify_queue  = vp_notify_queue,
    .notify_config = vp_notify_config,
    .reset         = vp_reset,
    .queue_irqfd   = vp_queue_irqfd,
};

/* ------------------------------------------------------------------ */
/* common configuration                                                */
/* ------------------------------------------------------------------ */

/* off 处字段的宽度；off 不是某个字段的开头时返回 0。queue_desc 之后都是
 * 64 位字段，按两个 32 位访问 */
static uint32_t common_field_size(uint32_t off)
{
    switch (off) {
    case VIRTIO_PCI_COMMON_DFSELECT:
    case VIRTIO_PCI_COMMON_DF:
    case VIRTIO_PCI_COMMON_GFSELECT:
    case VIRTIO_PCI_COMMON_GF:
    case VIRTIO_PCI_COMMON_Q_DESCLO:
    case VIRTIO_PCI_COMMON_Q_DESCHI:
    case VIRTIO_PCI_COMMON_Q_AVAILLO:
    case VIRTIO_PCI_COMMON_Q_AVAILHI:
    case VIRTIO_PCI_COMMON_Q_USEDLO:
    case VIRTIO_PCI_COMMON_Q_USEDHI:
        return 4;
    case VIRTIO_PCI_COMMON_MSIX:
    case VIRTIO_PCI_COMMON_NUMQ:
    case VIRTIO_PCI_COMMON_Q_SELECT:
    case VIRTIO_PCI_COMMON_Q_SIZE:
    case VIRTIO_PCI_COMMON_Q_MSIX:
    case VIRTIO_PCI_COMMON_Q_ENABLE:
    case VIRTIO_PCI_COMMON_Q_NOFF:
        return 2;
    case VIRTIO_PCI_COMMON_STATUS:
    case VIRTIO_PCI_COMMON_CFGGENERATION:
        return 1;
    default:
        return 0;
    }
}

/* queue_select 选中的队列，不存在时返回 NULL。驱动靠 queue_size 读回 0 发现
 * 队列不存在，所以选中不存在的队列不算错误 */
static struct virtio_queue *selected(struct virtio_pci *vp)
{
    return vp->queue_select < vp->vd->nr_queues ? &vp->vd->queues[vp->queue_select] : NULL;
}

static uint32_t queue_field_read(struct virtio_pci *vp, uint32_t off)
{
    const struct virtio_queue *q = selected(vp);

    if (!q)
        return off == VIRTIO_PCI_COMMON_Q_MSIX ? VIRTIO_MSI_NO_VECTOR : 0;
    switch (off) {
    case VIRTIO_PCI_COMMON_Q_SIZE:    return q->size;
    case VIRTIO_PCI_COMMON_Q_MSIX:    return vp->queue_vector[vp->queue_select];
    case VIRTIO_PCI_COMMON_Q_ENABLE:  return q->enabled;
    case VIRTIO_PCI_COMMON_Q_NOFF:    return vp->queue_select;
    case VIRTIO_PCI_COMMON_Q_DESCLO:  return (uint32_t)q->addr[VIRTIO_RING_DESC];
    case VIRTIO_PCI_COMMON_Q_DESCHI:  return (uint32_t)(q->addr[VIRTIO_RING_DESC] >> 32);
    case VIRTIO_PCI_COMMON_Q_AVAILLO: return (uint32_t)q->addr[VIRTIO_RING_DRIVER];
    case VIRTIO_PCI_COMMON_Q_AVAILHI: return (uint32_t)(q->addr[VIRTIO_RING_DRIVER] >> 32);
    case VIRTIO_PCI_COMMON_Q_USEDLO:  return (uint32_t)q->addr[VIRTIO_RING_DEVICE];
    default:                          return (uint32_t)(q->addr[VIRTIO_RING_DEVICE] >> 32);
    }
}

static uint32_t common_read(struct virtio_pci *vp, uint32_t off)
{
    struct virtio_dev *vd = vp->vd;

    switch (off) {
    case VIRTIO_PCI_COMMON_DFSELECT: return vp->device_feature_select;
    case VIRTIO_PCI_COMMON_DF:
        return virtio_get_device_features(vd, vp->device_feature_select);
    case VIRTIO_PCI_COMMON_GFSELECT: return vp->driver_feature_select;
    case VIRTIO_PCI_COMMON_GF:
        return virtio_get_driver_features(vd, vp->driver_feature_select);
    case VIRTIO_PCI_COMMON_MSIX:     return vp->config_vector;
    case VIRTIO_PCI_COMMON_NUMQ:     return vd->nr_queues;
    case VIRTIO_PCI_COMMON_STATUS:   return vd->status;
    case VIRTIO_PCI_COMMON_CFGGENERATION: return vd->config_generation;
    case VIRTIO_PCI_COMMON_Q_SELECT: return vp->queue_select;
    default:                         return queue_field_read(vp, off);
    }
}

/* 表里没有的向量等于映射失败，驱动读回 NO_VECTOR 就知道 */
static void vector_set(struct virtio_pci *vp, uint16_t *vector, uint16_t v)
{
    if (v != VIRTIO_MSI_NO_VECTOR && v >= vp->pci.msix_vectors) {
        virtio_guest_warn(vp->vd, "MSI-X vector %u is outside the table of %u entries, "
                          "not mapped", v, vp->pci.msix_vectors);
        v = VIRTIO_MSI_NO_VECTOR;
    }
    lock_take(&vp->pci.irq_lock);
    *vector = v;
    lock_release(&vp->pci.irq_lock);
}

static void queue_field_write(struct virtio_pci *vp, uint32_t off, uint32_t v)
{
    struct virtio_dev *vd = vp->vd;
    unsigned qi = vp->queue_select;

    if (!selected(vp)) {
        virtio_guest_warn(vd, "write 0x%x to common config offset 0x%x of queue %u, "
                          "which does not exist, ignored", v, off, qi);
        return;
    }
    switch (off) {
    case VIRTIO_PCI_COMMON_Q_SIZE:
        virtio_queue_set_size(vd, qi, (uint16_t)v);
        return;
    case VIRTIO_PCI_COMMON_Q_MSIX:
        vector_set(vp, &vp->queue_vector[qi], (uint16_t)v);
        virtio_irq_routing_changed(vd);
        return;
    case VIRTIO_PCI_COMMON_Q_ENABLE:
        /* 停用队列只能靠复位：spec 规定驱动不得写 0，写 1 以外的值没有定义 */
        if (v == 1)
            virtio_queue_enable(vd, qi);
        else
            virtio_guest_warn(vd, "queue %u: write %u to queue_enable ignored", qi, v);
        return;
    case VIRTIO_PCI_COMMON_Q_DESCLO:
    case VIRTIO_PCI_COMMON_Q_DESCHI:
    case VIRTIO_PCI_COMMON_Q_AVAILLO:
    case VIRTIO_PCI_COMMON_Q_AVAILHI:
    case VIRTIO_PCI_COMMON_Q_USEDLO:
    case VIRTIO_PCI_COMMON_Q_USEDHI:
        off -= VIRTIO_PCI_COMMON_Q_DESCLO;
        virtio_queue_set_addr(vd, qi, (enum virtio_ring_part)(off / 8), off % 8 != 0, v);
        return;
    default:    /* queue_notify_off 只读 */
        return;
    }
}

static void common_write(struct virtio_pci *vp, uint32_t off, uint32_t v)
{
    switch (off) {
    case VIRTIO_PCI_COMMON_DFSELECT: vp->device_feature_select = v; return;
    case VIRTIO_PCI_COMMON_GFSELECT: vp->driver_feature_select = v; return;
    case VIRTIO_PCI_COMMON_GF:
        virtio_set_driver_features(vp->vd, vp->driver_feature_select, v);
        return;
    case VIRTIO_PCI_COMMON_MSIX:
        vector_set(vp, &vp->config_vector, (uint16_t)v);
        return;
    case VIRTIO_PCI_COMMON_STATUS:   virtio_set_status(vp->vd, (uint8_t)v); return;
    case VIRTIO_PCI_COMMON_Q_SELECT: vp->queue_select = (uint16_t)v; return;
    case VIRTIO_PCI_COMMON_DF:
    case VIRTIO_PCI_COMMON_NUMQ:
    case VIRTIO_PCI_COMMON_CFGGENERATION:
        return;                                 /* 只读 */
    default:
        queue_field_write(vp, off, v);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* BAR0 分发                                                           */
/* ------------------------------------------------------------------ */

/* 读 off 处的 size 字节。off + size 不超过 BAR 大小。访问合法返回 true */
static bool region_read(struct virtio_pci *vp, uint32_t off, uint32_t size, void *data)
{
    uint32_t in = off % VIRTIO_PCI_REGION_SIZE, v;

    switch (off - in) {
    case VIRTIO_PCI_COMMON_OFF:
        if (common_field_size(in) != size)
            return false;
        v = htole32(common_read(vp, in));
        memcpy(data, &v, size);
        return true;
    case VIRTIO_PCI_ISR_OFF:
        if (in != 0 || size > 4)
            return false;
        lock_take(&vp->pci.irq_lock);
        v = htole32(vp->isr);
        isr_set(vp, 0);
        lock_release(&vp->pci.irq_lock);
        memcpy(data, &v, size);
        return true;
    case VIRTIO_PCI_DEVICE_OFF:
        if (in + size > virtio_config_window(vp->vd))
            return false;
        virtio_config_read(vp->vd, in, size, data);
        return true;
    default:    /* 通知地址只写 */
        return false;
    }
}

static bool region_write(struct virtio_pci *vp, uint32_t off, uint32_t size,
                         const void *data)
{
    uint32_t in = off % VIRTIO_PCI_REGION_SIZE, v = 0;

    switch (off - in) {
    case VIRTIO_PCI_COMMON_OFF:
        if (common_field_size(in) != size)
            return false;
        memcpy(&v, data, size);
        common_write(vp, in, le32toh(v));
        return true;
    case VIRTIO_PCI_NOTIFY_OFF:
        /* 没有 VIRTIO_F_NOTIFICATION_DATA 时通知是一次 16 位写，队列由地址
         * 决定，写入的值（队列号）不携带额外信息 */
        if (size != 2 || in % VIRTIO_PCI_NOTIFY_MULT ||
            in / VIRTIO_PCI_NOTIFY_MULT >= vp->vd->nr_queues)
            return false;
        virtio_kick(vp->vd, in / VIRTIO_PCI_NOTIFY_MULT);
        return true;
    case VIRTIO_PCI_DEVICE_OFF:
        return in + size <= virtio_config_window(vp->vd) &&
               virtio_config_write(vp->vd, in, size, data);
    default:    /* ISR 只读 */
        return false;
    }
}

/* MMIO 分发只保证起始地址落在 BAR 里，跨过 BAR 结尾的访问要在这里挡住 */
static int bar_read(void *opaque, uint64_t off, uint32_t size, void *data)
{
    struct virtio_pci *vp = opaque;

    if (size <= VIRTIO_PCI_BAR_SIZE - off && region_read(vp, (uint32_t)off, size, data)) {
        if (off != VIRTIO_PCI_ISR_OFF)
            virtio_accessed(vp->vd, false, (uint32_t)off, size, data);
        return VMM_OK;
    }
    virtio_guest_warn(vp->vd, "%u-byte read at BAR0+0x%llx is not a register access, "
                      "returns all ones", size, (unsigned long long)off);
    memset(data, 0xFF, size);
    return VMM_OK;
}

static int bar_write(void *opaque, uint64_t off, uint32_t size, const void *data)
{
    struct virtio_pci *vp = opaque;

    if (size <= VIRTIO_PCI_BAR_SIZE - off && region_write(vp, (uint32_t)off, size, data)) {
        if (off - off % VIRTIO_PCI_REGION_SIZE != VIRTIO_PCI_NOTIFY_OFF)
            virtio_accessed(vp->vd, true, (uint32_t)off, size, data);
        return VMM_OK;
    }
    virtio_guest_warn(vp->vd, "%u-byte write at BAR0+0x%llx is not a register access, ignored",
                      size, (unsigned long long)off);
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* capability 与 PCI 配置访问窗口                                      */
/* ------------------------------------------------------------------ */

/* 窗口 capability 在 caps[] 里的下标，以及 pci_cfg_data 在 capability 里的偏移 */
#define CAP_PCI_CFG    (VIRTIO_PCI_NR_CAPS - 1)
#define PCI_CFG_DATA   (sizeof(struct virtio_pci_cap))

/* 窗口此刻指向哪里。length 不是 1/2/4（复位后是 0，驱动还没设置）、没对齐、
 * 不在 BAR0 里时返回 false，访问不产生动作：lspci -xxx 这类把整个配置空间读
 * 一遍的工具会碰到 pci_cfg_data，它们不是在用这个窗口 */
static bool window_target(const struct virtio_pci *vp, uint32_t *off, uint32_t *len)
{
    struct virtio_pci_cap c;

    memcpy(&c, vp->pci.cfg + vp->caps[CAP_PCI_CFG].at, sizeof(c));
    *off = le32toh(c.offset);
    *len = le32toh(c.length);
    return c.bar == VIRTIO_PCI_BAR && (*len == 1 || *len == 2 || *len == 4) &&
           *off % *len == 0 && *off < VIRTIO_PCI_BAR_SIZE;
}

static bool hits_window_data(const struct virtio_pci *vp, uint16_t reg, uint32_t size)
{
    unsigned data = vp->caps[CAP_PCI_CFG].at + PCI_CFG_DATA;

    return reg < data + 4 && reg + size > data;
}

_Static_assert(offsetof(struct virtio_pci, pci) == 0, "pci is cast back to struct virtio_pci");

static void vp_cfg_read(struct pci_device *d, uint16_t reg, uint32_t size)
{
    struct virtio_pci *vp = (struct virtio_pci *)d;
    uint32_t off, len;

    if (hits_window_data(vp, reg, size) && window_target(vp, &off, &len))
        bar_read(vp, off, len, d->cfg + vp->caps[CAP_PCI_CFG].at + PCI_CFG_DATA);
}

static void vp_cfg_written(struct pci_device *d, uint16_t reg, uint32_t size)
{
    struct virtio_pci *vp = (struct virtio_pci *)d;
    uint32_t off, len;

    if (hits_window_data(vp, reg, size) && window_target(vp, &off, &len))
        bar_write(vp, off, len, d->cfg + vp->caps[CAP_PCI_CFG].at + PCI_CFG_DATA);
}

/* struct pci_vcap 的 data/wmask 从 capability 的第三个字节（cap_len）起 */
#define VCAP_AT(field)  (offsetof(struct virtio_pci_cap, field) - 2)

static void cap_fill(struct pci_vcap *c, uint8_t type, uint32_t off, uint32_t len)
{
    off = htole32(off);
    len = htole32(len);
    c->len = sizeof(struct virtio_pci_cap);
    c->data[VCAP_AT(cfg_type)] = type;
    c->data[VCAP_AT(bar)] = VIRTIO_PCI_BAR;
    memcpy(c->data + VCAP_AT(offset), &off, 4);
    memcpy(c->data + VCAP_AT(length), &len, 4);
}

static void caps_setup(struct virtio_pci *vp)
{
    uint32_t mult = htole32(VIRTIO_PCI_NOTIFY_MULT);
    struct pci_vcap *c = vp->caps;

    cap_fill(&c[0], VIRTIO_PCI_CAP_COMMON_CFG, VIRTIO_PCI_COMMON_OFF,
             sizeof(struct virtio_pci_common_cfg));
    cap_fill(&c[1], VIRTIO_PCI_CAP_ISR_CFG, VIRTIO_PCI_ISR_OFF, 4);
    cap_fill(&c[2], VIRTIO_PCI_CAP_DEVICE_CFG, VIRTIO_PCI_DEVICE_OFF,
             virtio_config_window(vp->vd));
    cap_fill(&c[3], VIRTIO_PCI_CAP_NOTIFY_CFG, VIRTIO_PCI_NOTIFY_OFF,
             vp->vd->nr_queues * VIRTIO_PCI_NOTIFY_MULT);
    c[3].len = sizeof(struct virtio_pci_notify_cap);
    memcpy(c[3].data + sizeof(struct virtio_pci_cap) - 2, &mult, 4);

    /* 窗口的 bar、offset、length、pci_cfg_data 由驱动读写，初值 0 */
    cap_fill(&c[CAP_PCI_CFG], VIRTIO_PCI_CAP_PCI_CFG, 0, 0);
    c[CAP_PCI_CFG].len = sizeof(struct virtio_pci_cfg_cap);
    c[CAP_PCI_CFG].wmask[VCAP_AT(bar)] = 0xFF;
    memset(c[CAP_PCI_CFG].wmask + VCAP_AT(offset), 0xFF, 4 + 4 + 4);

    vp->pci.vcaps       = vp->caps;
    vp->pci.nr_vcaps    = VIRTIO_PCI_NR_CAPS;
    vp->pci.cfg_read    = vp_cfg_read;
    vp->pci.cfg_written = vp_cfg_written;
}

/* ------------------------------------------------------------------ */
/* ioeventfd                                                           */
/* ------------------------------------------------------------------ */

/* 通知是 16 位写（spec 4.1.4.4 节，没有 VIRTIO_F_NOTIFICATION_DATA） */
#define NOTIFY_WRITE_LEN 2

static uint64_t notify_gpa(uint64_t bar_base, unsigned qi)
{
    return bar_base + VIRTIO_PCI_NOTIFY_OFF + (uint64_t)qi * VIRTIO_PCI_NOTIFY_MULT;
}

static void ioeventfd_unregister(struct virtio_pci *vp)
{
    int vm_fd = vp->pci.bus->vm->vm_fd;
    unsigned qi;

    for (qi = 0; qi < vp->vd->nr_queues; qi++)
        if (vp->ioeventfd_queues & (1ull << qi))
            kvm_ioeventfd(vm_fd, notify_gpa(vp->ioeventfd_base, qi), NOTIFY_WRITE_LEN,
                          vp->vd->queues[qi].kick_fd, 0);
    vp->ioeventfd_queues = 0;
}

/* 注册失败的队列留在 MMIO exit 路径上，通知照样送达 */
static void ioeventfd_register(struct virtio_pci *vp, uint64_t base)
{
    int vm_fd = vp->pci.bus->vm->vm_fd;
    unsigned qi;

    vp->ioeventfd_base = base;
    for (qi = 0; qi < vp->vd->nr_queues; qi++)
        if (kvm_ioeventfd(vm_fd, notify_gpa(base, qi), NOTIFY_WRITE_LEN,
                          vp->vd->queues[qi].kick_fd, 1) == VMM_OK)
            vp->ioeventfd_queues |= 1ull << qi;
    vmm_dbg("%s: queue notifications 0x%llx-0x%llx via ioeventfd (queue mask 0x%llx)",
            vp->vd->name, (unsigned long long)notify_gpa(base, 0),
            (unsigned long long)notify_gpa(base, vp->vd->nr_queues) - 1,
            (unsigned long long)vp->ioeventfd_queues);
}

/* BAR0 的 moved 回调：注册跟着 decode 和基址走 */
static void bar_moved(void *opaque)
{
    struct virtio_pci *vp = opaque;
    const struct pci_bar *b = &vp->pci.bars[VIRTIO_PCI_BAR];

    if (!vp->ioeventfd)
        return;
    ioeventfd_unregister(vp);
    if (b->mapped)
        ioeventfd_register(vp, b->base);
}

/* ------------------------------------------------------------------ */
/* 挂载                                                                */
/* ------------------------------------------------------------------ */

int virtio_pci_get_opts(struct virtio_pci *vp, const struct opts *o)
{
    if (opts_get_bool(o, "ioeventfd", true, &vp->ioeventfd) != VMM_OK ||
        opts_get_bool(o, "irqfd", true, &vp->irqfd) != VMM_OK)
        return VMM_ERR_INVAL;
    return VMM_OK;
}

void virtio_pci_reset(struct virtio_pci *vp)
{
    virtio_reset(vp->vd);
}

int virtio_pci_attach(struct virtio_pci *vp, struct virtio_dev *vd,
                      const struct vmm_attach_ctx *ctx)
{
    struct pci_device *d = &vp->pci;
    int r;

    if (virtio_config_window(vd) > VIRTIO_PCI_REGION_SIZE) {
        vmm_err("%s: %u bytes of device configuration do not fit the %u-byte region",
                vd->name, vd->config_len, VIRTIO_PCI_REGION_SIZE);
        return VMM_ERR_INVAL;
    }
    vp->vd = vd;
    vd->transport      = &vp_transport_ops;
    vd->transport_data = vp;
    vd->mem.map        = vp_map;
    vd->mem.opaque     = vp;
    vd->dma_blocked    = true;      /* 上电时 Bus Master 是关着的 */

    d->name             = vd->name;
    d->vendor_id        = VIRTIO_PCI_VENDOR_ID;
    d->device_id        = (uint16_t)(VIRTIO_PCI_DEVICE_ID_BASE + vd->device_id);
    d->class_code       = VIRTIO_PCI_CLASS;
    d->revision         = VIRTIO_PCI_REVISION;
    d->subsys_vendor_id = PCI_VENDOR_ID_MINIVMM;
    d->subsys_id        = VIRTIO_PCI_SUBSYS_ID;
    d->intx_pin         = 1;
    d->bus_master       = true;
    /* 每个队列一个，再加一个给配置变更 */
    d->msix_vectors     = (uint16_t)(vd->nr_queues + 1);
    d->msix_bar         = VIRTIO_PCI_MSIX_BAR;
    d->msix_irqfd       = vp->irqfd;
    d->msix_irqfd_changed = vp_msix_irqfd_changed;
    d->bus_master_changed = vp_bus_master_changed;
    d->bars[VIRTIO_PCI_BAR].type   = PCI_BAR_MEM32;
    d->bars[VIRTIO_PCI_BAR].size   = VIRTIO_PCI_BAR_SIZE;
    d->bars[VIRTIO_PCI_BAR].opaque = vp;
    d->bars[VIRTIO_PCI_BAR].read   = bar_read;
    d->bars[VIRTIO_PCI_BAR].write  = bar_write;
    d->bars[VIRTIO_PCI_BAR].moved  = bar_moved;
    caps_setup(vp);

    /* kick eventfd 在这里创建，注册设备时 BAR0 打开 decode 就要把它们交给
     * ioeventfd，所以 virtio_init 在前 */
    r = virtio_init(vd, ctx->vm, ctx->loop);
    if (r != VMM_OK)
        return r;
    vmm_info("%s: queue notifications via %s, MSI-X via %s", vd->name,
             vp->ioeventfd ? "ioeventfd" : "MMIO exits",
             vp->irqfd ? "irqfd" : "KVM_SIGNAL_MSI");
    r = pci_register_device(ctx->pci, d);
    if (r != VMM_OK)
        return r;
    vp_reset(vd);
    return VMM_OK;
}
