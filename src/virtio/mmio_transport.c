/* src/virtio/mmio_transport.c — VirtIO MMIO transport，布局和约定见
 * include/virtio/mmio_transport.h */
#include <endian.h>
#include <string.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>

#include "vmm.h"
#include "io_bus.h"
#include "kvm_wrappers.h"
#include "opts.h"
#include "boot/boot_devices.h"
#include "devices/device.h"
#include "devices/platform/irqchip.h"
#include "pci/pci.h"
#include "virtio/mmio_transport.h"

/* "virt" 的小端值 */
#define MMIO_MAGIC          0x74726976u
#define MMIO_VERSION        2
/* spec 不规定 vendor ID 的取值，Linux 驱动只把它记进 vdev.id。用 PCI 侧
 * 同一个 vendor ID，两种 transport 上的设备报同一个厂商 */
#define MMIO_VENDOR_ID      PCI_VENDOR_ID_MINIVMM
#define MMIO_INT_QUEUE      VIRTIO_MMIO_INT_VRING
#define MMIO_INT_CONFIG     VIRTIO_MMIO_INT_CONFIG
#define MMIO_NOTIFY_LEN     4
/* 选中的共享内存区不存在时 SHMLen、SHMBase 读回的值 */
#define MMIO_SHM_NONE       0xFFFFFFFFu

static struct virtio_mmio *to_mio(struct virtio_dev *vd)
{
    return vd->transport_data;
}

/* ------------------------------------------------------------------ */
/* 中断                                                                */
/* ------------------------------------------------------------------ */

/* 队列通知可能在别的线程上发出，不持 io_lock，所以 isr 和 line 由 irq_lock 保护 */

/* 持 irq_lock */
static void line_set(struct virtio_mmio *mio, bool level)
{
    if (level == mio->line)
        return;
    mio->line = level;
    irqchip_set_irq(mio->vm, mio->gsi, level);
}

static void isr_raise(struct virtio_mmio *mio, uint32_t bits)
{
    lock_take(&mio->irq_lock);
    mio->isr |= bits;
    line_set(mio, true);
    lock_release(&mio->irq_lock);
}

static uint32_t isr_read(struct virtio_mmio *mio)
{
    uint32_t v;

    lock_take(&mio->irq_lock);
    v = mio->isr;
    lock_release(&mio->irq_lock);
    return v;
}

/* 驱动写 InterruptACK。还有没清的位时补一个边沿，理由见头文件 */
static void isr_ack(struct virtio_mmio *mio, uint32_t bits)
{
    lock_take(&mio->irq_lock);
    mio->isr &= ~bits;
    line_set(mio, false);
    if (mio->isr)
        line_set(mio, true);
    lock_release(&mio->irq_lock);
}

static void mio_notify_queue(struct virtio_dev *vd, unsigned qi)
{
    (void)qi;
    isr_raise(to_mio(vd), MMIO_INT_QUEUE);
}

static void mio_notify_config(struct virtio_dev *vd)
{
    isr_raise(to_mio(vd), MMIO_INT_CONFIG);
}

static void mio_reset(struct virtio_dev *vd)
{
    struct virtio_mmio *mio = to_mio(vd);

    mio->device_feature_select = 0;
    mio->driver_feature_select = 0;
    mio->queue_select = 0;
    lock_take(&mio->irq_lock);
    mio->isr = 0;
    line_set(mio, false);
    lock_release(&mio->irq_lock);
}

static int mio_queue_irqfd(struct virtio_dev *vd, unsigned qi)
{
    (void)vd; (void)qi;
    return -1;
}

static int mio_map(void *opaque, uint64_t gpa, uint64_t len, void **hva)
{
    struct virtio_mmio *mio = opaque;
    enum gpa_status st = gpa_to_hva(mio->vm, gpa, len, hva);

    if (st == GPA_OK)
        return VMM_OK;
    virtio_guest_warn(mio->vd, "DMA map GPA [0x%llx,+0x%llx): %s", (unsigned long long)gpa,
                      (unsigned long long)len, gpa_status_str(st));
    return VMM_ERR_GUEST;
}

static const struct virtio_transport_ops mio_transport_ops = {
    .notify_queue  = mio_notify_queue,
    .notify_config = mio_notify_config,
    .reset         = mio_reset,
    .queue_irqfd   = mio_queue_irqfd,
};

/* ------------------------------------------------------------------ */
/* 控制寄存器                                                          */
/* ------------------------------------------------------------------ */

/* QueueSel 选中的队列，不存在时返回 NULL。驱动靠 QueueNumMax 读回 0 发现
 * 队列不存在，所以选中不存在的队列不算错误 */
static struct virtio_queue *selected(struct virtio_mmio *mio)
{
    return mio->queue_select < mio->vd->nr_queues ? &mio->vd->queues[mio->queue_select] : NULL;
}

/* 读 off 处的控制寄存器。off 不是可读寄存器时返回 false */
static bool reg_read(struct virtio_mmio *mio, uint32_t off, uint32_t *v)
{
    struct virtio_dev *vd = mio->vd;
    const struct virtio_queue *q = selected(mio);

    switch (off) {
    case VIRTIO_MMIO_MAGIC_VALUE:      *v = MMIO_MAGIC; return true;
    case VIRTIO_MMIO_VERSION:          *v = MMIO_VERSION; return true;
    case VIRTIO_MMIO_DEVICE_ID:        *v = vd->device_id; return true;
    case VIRTIO_MMIO_VENDOR_ID:        *v = MMIO_VENDOR_ID; return true;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        *v = virtio_get_device_features(vd, mio->device_feature_select);
        return true;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:    *v = q ? q->max_size : 0; return true;
    case VIRTIO_MMIO_QUEUE_READY:      *v = q ? q->enabled : 0; return true;
    case VIRTIO_MMIO_INTERRUPT_STATUS: *v = isr_read(mio); return true;
    case VIRTIO_MMIO_STATUS:           *v = vd->status; return true;
    /* 共享内存区一个都没有，spec 规定读不存在的区时长度为全 1 */
    case VIRTIO_MMIO_SHM_LEN_LOW:
    case VIRTIO_MMIO_SHM_LEN_HIGH:
    case VIRTIO_MMIO_SHM_BASE_LOW:
    case VIRTIO_MMIO_SHM_BASE_HIGH:    *v = MMIO_SHM_NONE; return true;
    case VIRTIO_MMIO_CONFIG_GENERATION: *v = vd->config_generation; return true;
    default:                           return false;
    }
}

/* QueueReady 写 0 停用一个队列，读回 0 之后驱动就收回环的内存。DRIVER_OK 之前设备还没有碰过
 * 队列，手里没有请求，照做就行，驱动设置队列中途出错时走的就是这里。DRIVER_OK 之后写 0 被忽略，
 * 驱动读回 1：设备可能还拿着这个队列的请求，或者把队列交给了内核，要它们逐个支持收回一个队列
 * 才能停；复位已经能停下整个设备，驱动释放队列之前都会先复位 */
static void queue_ready_write(struct virtio_mmio *mio, unsigned qi, uint32_t v)
{
    struct virtio_dev *vd = mio->vd;
    bool enabled = vd->queues[qi].enabled;

    if (v == 1)
        virtio_queue_enable(vd, qi);
    else if (v == 0 && enabled && !(vd->status & VIRTIO_CONFIG_S_DRIVER_OK))
        virtio_queue_disable(vd, qi);
    else if (v != 0 || enabled)
        virtio_guest_warn(vd, "queue %u: write %u to QueueReady ignored", qi, v);
}

static bool queue_reg_write(struct virtio_mmio *mio, uint32_t off, uint32_t v)
{
    struct virtio_dev *vd = mio->vd;
    unsigned qi = mio->queue_select;

    if (!selected(mio)) {
        virtio_guest_warn(vd, "write 0x%x to register 0x%x of queue %u, which does not exist, "
                          "ignored", v, off, qi);
        return true;
    }
    switch (off) {
    case VIRTIO_MMIO_QUEUE_NUM:
        virtio_queue_set_size(vd, qi, (uint16_t)v);
        return true;
    case VIRTIO_MMIO_QUEUE_READY:
        queue_ready_write(mio, qi, v);
        return true;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW:
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH:
    case VIRTIO_MMIO_QUEUE_USED_LOW:
    case VIRTIO_MMIO_QUEUE_USED_HIGH:
        /* 三组寄存器相隔 0x10，每组低 32 位在前 */
        off -= VIRTIO_MMIO_QUEUE_DESC_LOW;
        virtio_queue_set_addr(vd, qi, (enum virtio_ring_part)(off / 0x10), off % 0x10 != 0, v);
        return true;
    default:
        return false;
    }
}

/* 写 off 处的控制寄存器。off 不是可写寄存器时返回 false */
static bool reg_write(struct virtio_mmio *mio, uint32_t off, uint32_t v)
{
    struct virtio_dev *vd = mio->vd;

    switch (off) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL: mio->device_feature_select = v; return true;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL: mio->driver_feature_select = v; return true;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        virtio_set_driver_features(vd, mio->driver_feature_select, v);
        return true;
    case VIRTIO_MMIO_QUEUE_SEL:           mio->queue_select = v; return true;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        /* 没有 VIRTIO_F_NOTIFICATION_DATA，写入的值就是队列号 */
        if (v >= vd->nr_queues) {
            virtio_guest_warn(vd, "QueueNotify names queue %u, which does not exist, ignored", v);
            return true;
        }
        virtio_kick(vd, v);
        return true;
    case VIRTIO_MMIO_INTERRUPT_ACK:       isr_ack(mio, v); return true;
    case VIRTIO_MMIO_STATUS:              virtio_set_status(vd, (uint8_t)v); return true;
    /* 共享内存区一个都没有，选哪个都读到“不存在” */
    case VIRTIO_MMIO_SHM_SEL:             return true;
    default:                              return queue_reg_write(mio, off, v);
    }
}

/* ------------------------------------------------------------------ */
/* 窗口分发                                                            */
/* ------------------------------------------------------------------ */

/* MMIO 分发只保证起始地址落在窗口里，跨过窗口结尾的访问在这里挡住 */
static bool config_access(const struct virtio_mmio *mio, uint64_t off, uint32_t size)
{
    return off >= VIRTIO_MMIO_CONFIG_OFF &&
           off - VIRTIO_MMIO_CONFIG_OFF + size <= virtio_config_window(mio->vd);
}

/* 中断状态和 kick 与驱动的其他步骤并发，见 struct virtio_hooks 的 accessed */
static void accessed(struct virtio_mmio *mio, bool write, uint64_t off, uint32_t size,
                     const void *data)
{
    if (off != VIRTIO_MMIO_INTERRUPT_STATUS && off != VIRTIO_MMIO_INTERRUPT_ACK &&
        off != VIRTIO_MMIO_QUEUE_NOTIFY)
        virtio_accessed(mio->vd, write, (uint32_t)off, size, data);
}

static int window_read(void *opaque, uint64_t off, uint32_t size, void *data)
{
    struct virtio_mmio *mio = opaque;
    uint32_t v;

    if (config_access(mio, off, size)) {
        virtio_config_read(mio->vd, (unsigned)(off - VIRTIO_MMIO_CONFIG_OFF), size, data);
        accessed(mio, false, off, size, data);
        return VMM_OK;
    }
    if (size == 4 && off % 4 == 0 && off < VIRTIO_MMIO_CONFIG_OFF &&
        reg_read(mio, (uint32_t)off, &v)) {
        v = htole32(v);
        memcpy(data, &v, 4);
        accessed(mio, false, off, size, data);
        return VMM_OK;
    }
    virtio_guest_warn(mio->vd, "%u-byte read at offset 0x%llx is not a register access, "
                      "returns all ones", size, (unsigned long long)off);
    memset(data, 0xFF, size);
    return VMM_OK;
}

static int window_write(void *opaque, uint64_t off, uint32_t size, const void *data)
{
    struct virtio_mmio *mio = opaque;
    uint32_t v;

    if (config_access(mio, off, size) &&
        virtio_config_write(mio->vd, (unsigned)(off - VIRTIO_MMIO_CONFIG_OFF), size, data)) {
        accessed(mio, true, off, size, data);
        return VMM_OK;
    }
    if (size == 4 && off % 4 == 0 && off < VIRTIO_MMIO_CONFIG_OFF) {
        memcpy(&v, data, 4);
        if (reg_write(mio, (uint32_t)off, le32toh(v))) {
            accessed(mio, true, off, size, data);
            return VMM_OK;
        }
    }
    virtio_guest_warn(mio->vd, "%u-byte write at offset 0x%llx is not a register access, ignored",
                      size, (unsigned long long)off);
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 挂载                                                                */
/* ------------------------------------------------------------------ */

int virtio_mmio_get_opts(struct virtio_mmio *mio, const struct opts *o)
{
    const char *disc = opts_get(o, "discovery");

    if (opts_get_bool(o, "ioeventfd", true, &mio->ioeventfd) != VMM_OK)
        return VMM_ERR_INVAL;
    if (disc && strcmp(disc, "acpi") && strcmp(disc, "cmdline")) {
        vmm_err("discovery=%s: expected acpi or cmdline", disc);
        return VMM_ERR_INVAL;
    }
    mio->cmdline = disc && !strcmp(disc, "cmdline");
    return VMM_OK;
}

void virtio_mmio_reset(struct virtio_mmio *mio)
{
    virtio_reset(mio->vd);
}

/* 注册失败的队列留在 MMIO exit 路径上，通知照样送达 */
static void ioeventfd_register(struct virtio_mmio *mio)
{
    uint64_t gpa = mio->base + VIRTIO_MMIO_QUEUE_NOTIFY;
    unsigned qi, n = 0;

    for (qi = 0; qi < mio->vd->nr_queues; qi++)
        n += kvm_ioeventfd_match(mio->vm->vm_fd, gpa, MMIO_NOTIFY_LEN, qi,
                                 mio->vd->queues[qi].kick_fd, 1) == VMM_OK;
    vmm_dbg("%s: %u of %u queue notifications via ioeventfd", mio->vd->name, n,
            mio->vd->nr_queues);
}

int virtio_mmio_attach(struct virtio_mmio *mio, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx)
{
    static const uint8_t isa_irqs[BOOT_VIRTIO_MMIO_MAX] = VIRTIO_MMIO_ISA_IRQS;
    struct boot_devices *boot = ctx->boot;
    unsigned i = boot->nr_virtio_mmio;
    struct vmm_io_dev io;
    int r;

    if (i >= BOOT_VIRTIO_MMIO_MAX) {
        vmm_err("%s: at most %d virtio-mmio devices are supported", vd->name,
                BOOT_VIRTIO_MMIO_MAX);
        return VMM_ERR_INVAL;
    }
    if (VIRTIO_MMIO_CONFIG_OFF + virtio_config_window(vd) > VIRTIO_MMIO_WINDOW) {
        vmm_err("%s: %u bytes of device configuration do not fit the %u-byte window",
                vd->name, vd->config_len, VIRTIO_MMIO_WINDOW - VIRTIO_MMIO_CONFIG_OFF);
        return VMM_ERR_INVAL;
    }
    mio->vd   = vd;
    mio->vm   = ctx->vm;
    mio->base = VMM_BOARD_MMIO_START + (uint64_t)i * VIRTIO_MMIO_WINDOW;
    mio->gsi  = mio->cmdline ? isa_irqs[i] : (uint8_t)(VIRTIO_MMIO_ACPI_GSI + i);
    vd->transport      = &mio_transport_ops;
    vd->transport_data = mio;
    vd->mem.map        = mio_map;
    vd->mem.opaque     = mio;
    lock_init(&mio->irq_lock, LOCK_DEV_IRQ, vd->name);

    /* ioeventfd 要用 virtio_init 创建的 kick eventfd */
    r = virtio_init(vd, ctx->vm, ctx->loop);
    if (r != VMM_OK)
        return r;
    memset(&io, 0, sizeof(io));
    io.name   = vd->name;
    io.base   = mio->base;
    io.len    = VIRTIO_MMIO_WINDOW;
    io.opaque = mio;
    io.read   = window_read;
    io.write  = window_write;
    r = vmm_register_mmio(ctx->vm, &io);
    if (r != VMM_OK)
        return r;
    if (mio->ioeventfd)
        ioeventfd_register(mio);
    boot->virtio_mmio[i] = (struct boot_virtio_mmio){
        .base = mio->base, .size = VIRTIO_MMIO_WINDOW, .gsi = mio->gsi, .cmdline = mio->cmdline,
    };
    boot->nr_virtio_mmio++;
    vmm_info("%s: virtio-mmio at 0x%llx, %s %u (%s), queue notifications via %s", vd->name,
             (unsigned long long)mio->base, mio->cmdline ? "IRQ" : "GSI", mio->gsi,
             mio->cmdline ? "kernel command line" : "ACPI",
             mio->ioeventfd ? "ioeventfd" : "MMIO exits");
    return VMM_OK;
}
