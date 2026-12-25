/* include/virtio/pci_transport.h — VirtIO 1.x（modern）PCI transport
 *
 * 把 struct virtio_dev 挂成一个 PCI 功能：device ID 0x1040 + virtio device ID，
 * 只有 modern 接口。驱动从配置空间的 vendor-specific capability 找到各个结构：
 *
 *   BAR0（16 KiB MMIO）
 *     0x0000  common configuration   status、feature、队列参数
 *     0x1000  ISR status             读即清零，同时撤下 INTx
 *     0x2000  device-specific configuration
 *     0x3000  notification           队列 i 的通知地址是 0x3000 + 4 * i
 *   BAR1（4 KiB MMIO）MSI-X table 和 PBA，由 PCI 核心处理
 *   PCI 配置访问窗口（VIRTIO_PCI_CAP_PCI_CFG）  经配置空间读写 BAR0，给还没有
 *                                              映射 BAR 的固件用
 *
 * 每个结构各占一页：以后把通知地址交给 ioeventfd、或者把某个结构直接映射给
 * guest 时，不会带上别的寄存器。通知地址每队列一个（multiplier 4）也是为了
 * ioeventfd 能按地址区分队列；4 是 spec 允许的 2 的幂里能兼容
 * VIRTIO_F_NOTIFICATION_DATA 的 32 位写的最小值。
 *
 * 中断：MSI-X 打开时，每个队列和配置变更各自映射到驱动选的表项，映射成
 * NO_VECTOR 就不发；表项数是队列数加一，够每个事件独占一个。没打开时走
 * INTx，ISR 的 bit 0 表示有队列完成、bit 1 表示配置变更，INTx 电平等于
 * ISR != 0。配置变更时不论 MSI-X 是否打开都置 ISR 的 bit 1，这是 spec 的
 * 要求（ISR status capability 一节）。
 *
 * 两条快路径，各由一个设备属性开关，默认都打开，关掉就回到经用户态的慢路径
 * （学习时用来对照）：
 *   ioeventfd=on  每个队列的通知地址注册成 KVM_IOEVENTFD（MMIO、长度 2、
 *                 不比较写入的值），fd 就是这个队列的 kick eventfd。guest 的
 *                 通知不再退出到用户态，KVM 直接写 eventfd 唤醒 I/O 线程。
 *                 BAR0 的 decode 开关、基址改变时跟着撤销再注册（Linux 探测
 *                 BAR 大小时会关掉 memory decode）。宽度不是 2 字节的写和 KVM
 *                 不匹配，照旧落到用户态，按非法访问记诊断。
 *                 代价：KVM 直接写 eventfd，用户态看不到这次写，“DRIVER_OK
 *                 之前通知”“通知没启用的队列”这类违规不再有诊断，I/O 线程
 *                 照旧不处理这种 kick（virtio.h 的状态检查）。
 *   irqfd=on      MSI-X 表项经 GSI 路由 + irqfd 注入（pci/pci.h 的 MSI-X 经
 *                 irqfd 一段），没有内核 irqchip 时自动回到 KVM_SIGNAL_MSI。
 * 注册 ioeventfd 时长度写 2 而不是 0：长度 0 只比较地址，任何宽度的写都
 * 命中，Intel 上还能走 EPT misconfig 的快速路径省掉指令解码，但非法宽度的
 * 写也会被当成通知吞掉。这里取的是 spec 规定的访问宽度。
 *
 * 寄存器访问宽度按 spec：各字段用它自己的宽度、对齐地访问，64 位字段拆成两个
 * 32 位。其他访问 spec 没有定义，这里读回全 1、写丢弃并记诊断。
 * device-specific configuration 例外，它的字段布局由设备类型决定，任意宽度
 * 都按字节拷贝。
 *
 * 寄存器访问都在持 vm->io_lock 时运行；队列通知可能在别的线程上发出，中断状态由 PCI
 * 设备的 irq_lock 保护。
 *
 * 参考：OASIS VirtIO 1.3 第 4.1 节（Virtio Over PCI Bus）；linux/virtio_pci.h。
 */
#ifndef VMM_VIRTIO_PCI_TRANSPORT_H
#define VMM_VIRTIO_PCI_TRANSPORT_H

#include "pci/pci.h"
#include "virtio/virtio.h"

struct vmm_attach_ctx;
struct opts;

#define VIRTIO_PCI_BAR         0
#define VIRTIO_PCI_MSIX_BAR    1
#define VIRTIO_PCI_BAR_SIZE    0x4000
#define VIRTIO_PCI_COMMON_OFF  0x0000
#define VIRTIO_PCI_ISR_OFF     0x1000
#define VIRTIO_PCI_DEVICE_OFF  0x2000
#define VIRTIO_PCI_NOTIFY_OFF  0x3000
#define VIRTIO_PCI_REGION_SIZE 0x1000
#define VIRTIO_PCI_NOTIFY_MULT 4

#define VIRTIO_PCI_NR_CAPS     5

struct virtio_pci {
    struct pci_device  pci;
    struct virtio_dev *vd;
    struct pci_vcap    caps[VIRTIO_PCI_NR_CAPS];

    /* 驱动写的选择寄存器和向量映射 */
    uint32_t device_feature_select;
    uint32_t driver_feature_select;
    uint16_t queue_select;
    uint16_t config_vector;
    uint16_t queue_vector[VIRTIO_MAX_QUEUES];

    uint8_t  isr;

    /* 设备属性，在 virtio_pci_attach 之前由 virtio_pci_get_opts 填写 */
    bool     ioeventfd;
    bool     irqfd;
    /* 已在 KVM 注册了 ioeventfd 的队列（第 qi 位），以及注册时 BAR0 的基址 */
    uint64_t ioeventfd_queues;
    uint64_t ioeventfd_base;
};

/* 每个 virtio-*-pci 设备都接受的属性，设备的 props 数组里要列上 */
#define VIRTIO_PCI_PROPS "ioeventfd", "irqfd"

/* 读 ioeventfd=、irqfd=（默认 on）。设备在 create 里调用 */
int  virtio_pci_get_opts(struct virtio_pci *vp, const struct opts *o);

/* 把 vd 挂到 PCI 总线上。vd 已由设备填好；vp 和 vd 由调用方分配（清零），
 * 生命周期覆盖整个 VM 运行期。必须在 evl_start 之前调用。 */
int  virtio_pci_attach(struct virtio_pci *vp, struct virtio_dev *vd,
                       const struct vmm_attach_ctx *ctx);

/* 整机复位。PCI 核心已经先把配置空间复位 */
void virtio_pci_reset(struct virtio_pci *vp);

#endif /* VMM_VIRTIO_PCI_TRANSPORT_H */
