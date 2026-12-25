/* include/virtio/mmio_transport.h — VirtIO 1.x（version 2）MMIO transport
 *
 * 把 struct virtio_dev 挂成一段固定地址的寄存器窗口加一根中断线。没有总线
 * 枚举，guest 从 DSDT 里 _HID "LNRO0005" 的设备或内核命令行的
 * virtio_mmio.device= 知道它在哪（boot/boot_devices.h），每个设备由
 * discovery= 选其中一种。只有 version 2（modern）接口：legacy 的
 * GuestPageSize、QueueAlign、QueuePFN 访问按非法访问处理。
 *
 * 地址和中断线按挂载顺序分配，第 i 个设备：
 *   窗口  VMM_BOARD_MMIO_START + i * 4 KiB，大小 4 KiB；0x100 起是
 *         device-specific configuration。每个设备占一整页，以后把窗口的
 *         某一部分直接映射给 guest 时不会带上别的设备
 *   中断  discovery=acpi 用 IOAPIC 的 20 + i 脚，DSDT 里声明成电平触发、
 *         高有效；discovery=cmdline 用 VIRTIO_MMIO_ISA_IRQS 里的第 i 个。
 * 两种发现方式的中断线不同，是因为 guest 内核只给 ISA 的 16 个 IRQ 预先
 * 建好中断描述符，其余 GSI 要等 ACPI 描述的设备注册时才分配；命令行里的
 * IRQ 号原样交给 request_irq，写 20 会失败。ISA IRQ 没有 MADT 覆盖时是
 * 边沿触发的，这里两种触发方式都要能用，见下面的中断一段。设备数的上限
 * BOOT_VIRTIO_MMIO_MAX 由这两组线决定：IOAPIC 的 24 个脚里 0-15 是 ISA、
 * 16-19 是 PCI INTx，只剩 20-23。
 *
 * 中断：一根线，InterruptStatus 的 bit 0 表示有队列完成、bit 1 表示配置
 * 变更，线的电平等于 InterruptStatus != 0。驱动在中断处理里读
 * InterruptStatus、把读到的位写回 InterruptACK，再处理队列。写回之后还有
 * 位没清（读和写之间来了新事件）时，先拉低再拉高一次：电平触发下这没有
 * 副作用，边沿触发下这是一个新的边沿，否则这次事件会一直等不到中断。
 * 中断必须经过本进程：驱动要从 InterruptStatus 读到原因才会处理队列，而
 * 这个寄存器只有本进程能置位，所以 queue_irqfd 总是返回 -1，由进程外处理
 * 队列的设备（例如 vhost-vdpa）把中断转回本进程。
 *
 * ioeventfd=on（默认）：所有队列共用一个 QueueNotify 寄存器，写进去的是
 * 队列号，所以每个队列注册一个带 datamatch 的 KVM_IOEVENTFD（长度 4，值是
 * 队列号），fd 是这个队列的 kick eventfd。窗口地址固定，挂载时注册一次。
 * 写入不存在的队列号时没有匹配的项，照样退出到用户态记诊断。
 *
 * 访问宽度按 spec 4.2.2.2：控制寄存器只接受对齐的 32 位访问，64 位的量拆成
 * 两个 32 位寄存器；其他访问读回全 1、写丢弃并记诊断。device-specific
 * configuration 的字段布局由设备类型决定，任意宽度都按字节拷贝。
 *
 * MMIO 设备没有 PCI 的 Bus Master 位，设备随时可以访问 guest 内存。
 *
 * 寄存器访问都在持 vm->io_lock 时运行；队列通知可能在别的线程上发出，所以中断状态另有
 * 一把锁。
 *
 * 参考：OASIS VirtIO 1.3 第 4.2 节（Virtio Over MMIO）；linux/virtio_mmio.h；
 * Linux drivers/virtio/virtio_mmio.c。
 */
#ifndef VMM_VIRTIO_MMIO_TRANSPORT_H
#define VMM_VIRTIO_MMIO_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "lock.h"
#include "virtio/virtio.h"

struct vmm_attach_ctx;
struct opts;

#define VIRTIO_MMIO_WINDOW     0x1000
#define VIRTIO_MMIO_CONFIG_OFF 0x100
#define VIRTIO_MMIO_ACPI_GSI   20
/* 机器上没有用到的 ISA IRQ：5、6 原本属于第二并口和软驱，10、11 在 PC 上
 * 留给扩展卡。7 不用：它同时是 8259 报伪中断的号 */
#define VIRTIO_MMIO_ISA_IRQS   { 5, 6, 10, 11 }

struct virtio_mmio {
    struct virtio_dev *vd;
    struct vmm_vm     *vm;
    uint64_t           base;
    uint8_t            gsi;
    struct ranked_lock irq_lock;    /* 保护 isr 和 line */
    bool               line;        /* 中断线此刻的电平 */

    /* 驱动写的选择寄存器 */
    uint32_t device_feature_select;
    uint32_t driver_feature_select;
    uint32_t queue_select;

    uint32_t isr;                   /* InterruptStatus */

    /* 设备属性，在 virtio_mmio_attach 之前由 virtio_mmio_get_opts 填写 */
    bool     ioeventfd;
    bool     cmdline;               /* discovery=cmdline */
};

/* 每个 virtio-*-mmio 设备都接受的属性，设备的 props 数组里要列上 */
#define VIRTIO_MMIO_PROPS "ioeventfd", "discovery"

/* 读 ioeventfd=（默认 on）、discovery=acpi|cmdline（默认 acpi）。设备在
 * create 里调用 */
int  virtio_mmio_get_opts(struct virtio_mmio *mio, const struct opts *o);

/* 分配窗口和中断线、在 ctx->boot 里登记，再注册寄存器窗口。vd 已由设备
 * 填好；mio 和 vd 由调用方分配（清零），生命周期覆盖整个 VM 运行期。必须
 * 在 evl_start 之前调用 */
int  virtio_mmio_attach(struct virtio_mmio *mio, struct virtio_dev *vd,
                        const struct vmm_attach_ctx *ctx);

/* 整机复位 */
void virtio_mmio_reset(struct virtio_mmio *mio);

#endif /* VMM_VIRTIO_MMIO_TRANSPORT_H */
