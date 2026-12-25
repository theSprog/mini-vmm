/* include/virtio/virtio.h — virtio 设备里和 transport、设备类型都无关的部分
 *
 * 一个 virtio 设备由四层拼成，这里是中间的粘合层：
 *
 *   transport（virtio/pci_transport.h）  寄存器布局、capability、中断怎么送
 *        ↓ 调 virtio_*                     ↑ struct virtio_transport_ops
 *   本层：设备状态机、feature 协商、队列的参数与启停、kick 交给 I/O 线程
 *        ↓ struct virtio_dev_ops           ↑ virtio_queue_notify 等
 *   设备语义（virtio/rng.h 等）           一个队列里的请求是什么意思
 *        ↓ vq_pop / vq_push
 *   virtqueue（virtio/virtqueue.h）       环的格式
 *
 * transport 不认识设备语义，设备语义不认识 transport，所以同一个设备可以换
 * transport 而不改代码。
 *
 * 状态机（spec 的 Device Status Field、Device Initialization 两节）：驱动只能
 * 置位，写 0 复位整个设备。本层在驱动写 status 时把关两处：
 *   - FEATURES_OK：驱动接受的位必须是设备提供的子集，并且包含
 *     VIRTIO_F_VERSION_1（不支持 legacy 接口），不满足就不置这一位，驱动读回
 *     发现它是 0，就知道协商失败；置上之后 feature 不再改变，直到复位。
 *   - DRIVER_OK：之前必须有 FEATURES_OK。设备在 DRIVER_OK 之前不碰队列、
 *     不发通知；这时已经在队列里的请求由本层安排处理，不等驱动再 kick。
 * 队列里出现无法处理的内容（virtqueue broken）或设备自己出错时，设备置
 * DEVICE_NEEDS_RESET、发配置变更通知，之后不再处理任何队列，直到驱动复位。
 *
 * 驱动违反 spec 的寄存器写（启用后改队列大小、DRIVER_OK 之前 kick 等）一律
 * 忽略并记诊断：spec 没有规定设备此时的反应，忽略使设备状态只经过合法的
 * 迁移，后面的代码不必考虑别的组合。
 *
 * 线程模型：kick 在 vCPU 线程上到达（持 io_lock），只检查后写队列的 eventfd；
 * 请求在 I/O 线程的回调里处理，同样持 io_lock。驱动写 status=0 时也持这把锁，
 * 所以写返回时设备已经停止访问队列和 buffer，驱动可以马上收回内存。
 * 一次回调处理的请求数由设备自己限制（handle_queue 返回 true 表示没处理完），
 * 没处理完就重新写 eventfd、把锁让给等着的线程（lock.h）再来。否则 guest 的一个 vCPU 不停往队列里
 * 放请求，就能让 I/O 线程一直占着 io_lock，别的 vCPU 的设备访问、其他后端、
 * monitor 全部停住。
 *
 * 队列交给进程外处理（offloaded，例如 vhost-vdpa）时，本层仍然管寄存器、
 * 状态机和参数检查，但不碰环：
 *   - 提供的 feature 就是设备给的 dev_features，本层不再加自己实现的那几位，
 *     因为环的格式由处理方实现；
 *   - kick eventfd 不登记到事件循环。处理方直接等这个 eventfd（它同时是
 *     ioeventfd），但 vhost 只被唤醒、不读计数，计数一直不为 0，留在 epoll
 *     里会让 I/O 线程空转；
 *   - 设备在 accept_features、driver_ok、reset 里把协商结果、队列参数和
 *     复位转给处理方；处理方的中断由设备读到后调 virtio_queue_raise，或者
 *     直接写 transport 给的 irqfd（queue_irqfd），后者在中断路由变化时由
 *     irq_routing_changed 通知设备重新取。
 *
 * 只有一部分队列交给进程外处理时（vhost-net 只管收发队列，控制队列留在本
 * 进程），offloaded 不置，feature 仍由本层提供，由设备用
 * virtio_queue_set_offloaded 逐个队列交接。这时 kick eventfd 一直登记在事件
 * 循环里，交出去期间不关心它的事件，理由同上。哪些队列交出去取决于协商结果，
 * 所以在 driver_ok 里交、在 reset 里收回。
 *
 * 参考：OASIS VirtIO 1.3 第 2、3 章；linux/virtio_config.h、linux/virtio_ids.h。
 */
#ifndef VMM_VIRTIO_VIRTIO_H
#define VMM_VIRTIO_VIRTIO_H

#include <stdbool.h>
#include <stdint.h>

#include "virtio/virtqueue.h"

struct event_loop;
struct virtio_dev;
struct vmm_vm;

/* 够 virtio-blk 给每个 vCPU 一个队列 */
#define VIRTIO_MAX_QUEUES 32

/* 下面的回调都在持 io_lock 时调用 */
struct virtio_dev_ops {
    /* I/O 线程上调用，设备处于 DRIVER_OK，队列已启用且没坏。按 virtqueue.h
     * 的标准循环处理队列 qi。返回 true 表示因为处理够了一批而停下、队列里
     * 可能还有请求。offloaded 的设备为 NULL */
    bool (*handle_queue)(struct virtio_dev *vd, unsigned qi);
    /* 可选。驱动置 FEATURES_OK 时、本层的检查通过之后调用，持 io_lock。
     * 设备检查自己的 feature 之间的依赖（spec 2.2.1 的 “requires”），返回
     * false 拒绝；返回 true 时这组 feature 就是协商结果，设备据此设置自己的
     * 状态 */
    bool (*accept_features)(struct virtio_dev *vd, uint64_t features);
    /* 可选。设备复位（驱动写 0、整机复位）时调用，持 io_lock，清掉设备类型
     * 自己的状态 */
    void (*reset)(struct virtio_dev *vd);
    /* 可选。驱动置上 DRIVER_OK、vd->status 已经更新之后调用。出错时设备
     * 自己调 virtio_device_error */
    void (*driver_ok)(struct virtio_dev *vd);
    /* 可选。驱动读写 device-specific configuration，[off, off+len) 落在
     * transport 给的窗口里，可能越过 config_len（窗口按 4 字节补齐），
     * 越过的部分读 0、写丢弃。不提供 config_read 时读 vd->config；不提供
     * config_write 时写被丢弃并记诊断 */
    void (*config_read)(struct virtio_dev *vd, unsigned off, unsigned len, void *buf);
    void (*config_write)(struct virtio_dev *vd, unsigned off, unsigned len,
                         const void *buf);
    /* 可选。transport 的 queue_irqfd 的结果可能变了 */
    void (*irq_routing_changed)(struct virtio_dev *vd);
};

/* transport 提供给本层的服务，都在持 io_lock 时调用 */
struct virtio_transport_ops {
    /* 发一次 used buffer 通知（已经过通知抑制判断） */
    void (*notify_queue)(struct virtio_dev *vd, unsigned qi);
    /* 发一次配置变更通知 */
    void (*notify_config)(struct virtio_dev *vd);
    /* 设备此刻能不能访问 guest 内存（PCI 的 Bus Master 位） */
    bool (*dma_enabled)(struct virtio_dev *vd);
    /* 设备复位：撤销中断，清掉 transport 自己的寄存器 */
    void (*reset)(struct virtio_dev *vd);
    /* 一个 eventfd，写一次就等于此刻对队列 qi 调一次 notify_queue，并且由
     * 内核完成、不经过本进程；做不到（中断要经过本进程的状态，例如 INTx
     * 的 ISR、被屏蔽的向量）时返回 -1。结果会随驱动的配置变化，变化之后
     * transport 调 virtio_irq_routing_changed */
    int  (*queue_irqfd)(struct virtio_dev *vd, unsigned qi);
};

/* 三块环地址寄存器的下标，spec 的名字是 Descriptor / Driver / Device Area */
enum virtio_ring_part { VIRTIO_RING_DESC, VIRTIO_RING_DRIVER, VIRTIO_RING_DEVICE };

struct virtio_queue {
    struct vq          vq;
    struct virtio_dev *vd;
    int                kick_fd;     /* eventfd：vCPU 线程通知 I/O 线程 */
    uint16_t           max_size;    /* 设备支持的最大 Queue Size */
    uint16_t           size;        /* 驱动可以改小；复位回到 max_size */
    uint64_t           addr[3];     /* 下标是 enum virtio_ring_part */
    bool               enabled;
    bool               offloaded;   /* virtio_queue_set_offloaded */
};

struct virtio_dev {
    /* 由设备填写 */
    const char                  *name;
    uint16_t                     device_id;     /* linux/virtio_ids.h */
    /* 设备类型自己的 feature；本层另外提供 VERSION_1、INDIRECT_DESC、
     * EVENT_IDX，它们由 virtqueue 实现，与设备类型无关 */
    uint64_t                     dev_features;
    const struct virtio_dev_ops *ops;
    unsigned                     nr_queues;
    uint16_t                     queue_size;    /* 每个队列的最大 Queue Size */
    /* device-specific configuration，小端、驱动只读；没有时 config_len 为 0。
     * 设备改动它时（持 io_lock）同时加 config_generation，驱动据此发现一次
     * 多字节读取中间内容变过（spec 的 Device Configuration Space 一节） */
    const void                  *config;
    unsigned                     config_len;
    uint8_t                      config_generation;
    /* 队列由进程外处理，见文件头 */
    bool                         offloaded;
    /* 提供 VIRTIO_F_RING_PACKED。设备代码不用管它，ring 格式只有 virtqueue
     * 知道；offloaded 时 ring 格式由进程外的处理方决定，这里不起作用 */
    bool                         ring_packed;

    /* 由 transport 在 virtio_init 之前填写 */
    const struct virtio_transport_ops *transport;
    void                              *transport_data;
    struct vq_mem                      mem;

    /* 由本层维护 */
    struct vmm_vm      *vm;
    struct event_loop  *loop;
    uint8_t             status;
    uint64_t            driver_features;    /* 驱动写进来的，可能含无效位 */
    bool                driver_features_high;   /* 驱动接受过 64 位以上的 feature */
    struct virtio_queue queues[VIRTIO_MAX_QUEUES];
};

/* 初始化队列并把每个队列的 eventfd 登记到事件循环，必须在 evl_start 之前。设备回到
 * 复位后的状态，但 transport 的状态由 transport 自己初始化：它要先有 kick eventfd
 * 才能注册到总线，注册之后才能碰中断 */
int  virtio_init(struct virtio_dev *vd, struct vmm_vm *vm,
                 struct event_loop *loop);

/* 回到刚初始化完的状态：status=0、feature 清空、队列停用。驱动写 status=0
 * 和整机复位都走这里 */
void virtio_reset(struct virtio_dev *vd);

/* ---- transport 把驱动的寄存器访问翻译成下面的调用 ---- */

/* 驱动写 device status；写完之后的值在 vd->status */
void virtio_set_status(struct virtio_dev *vd, uint8_t val);

/* 第 sel 个 32 位的 feature。sel 大于 1 时设备一位都不提供 */
uint32_t virtio_get_device_features(const struct virtio_dev *vd, uint32_t sel);
uint32_t virtio_get_driver_features(const struct virtio_dev *vd, uint32_t sel);
void     virtio_set_driver_features(struct virtio_dev *vd, uint32_t sel,
                                    uint32_t val);

/* 以下 qi 必须小于 nr_queues */
void virtio_queue_set_size(struct virtio_dev *vd, unsigned qi, uint16_t size);
/* 写环地址的低（hi=false）或高 32 位 */
void virtio_queue_set_addr(struct virtio_dev *vd, unsigned qi,
                           enum virtio_ring_part part, bool hi, uint32_t val);
void virtio_queue_enable(struct virtio_dev *vd, unsigned qi);
/* 单独停用一个队列，参数回到复位后的值，其余队列照常工作。取出来还没归还的请求
 * 作废，所以设备要在两批请求之间不留请求（同步处理的设备都是这样） */
void virtio_queue_disable(struct virtio_dev *vd, unsigned qi);

/* 驱动发来 available buffer 通知 */
void virtio_kick(struct virtio_dev *vd, unsigned qi);

/* device-specific configuration 的窗口长度：config_len 补齐到 4 字节；没有
 * configuration 的设备也给一个 dword 的空窗口，这样窗口的形状不随设备类型
 * 变（PCI 的 capability 长度里允许带填充）。transport 只把落在
 * [0, 窗口长度) 里的访问交给下面两个函数 */
unsigned virtio_config_window(const struct virtio_dev *vd);
void     virtio_config_read(struct virtio_dev *vd, unsigned off, unsigned len, void *buf);
/* 设备没有可写的字段（不提供 config_write）时返回 false，transport 按非法
 * 访问处理 */
bool     virtio_config_write(struct virtio_dev *vd, unsigned off, unsigned len,
                             const void *buf);

/* ---- 设备语义调用 ---- */

/* 队列 qi 此刻能不能处理：设备处于 DRIVER_OK 且没有要求复位，队列已启用、
 * 没坏，Bus Master 开着。handle_queue 由本层检查过才调用；设备在别的时机
 * （例如后端送来数据）访问队列之前自己调用它 */
bool virtio_queue_live(struct virtio_dev *vd, unsigned qi);

/* vq_flush 之后调用：按通知抑制规则决定要不要发 used buffer 通知 */
void virtio_queue_notify(struct virtio_dev *vd, unsigned qi);

/* 队列 qi 的 kick 交给进程外的处理方（on）或收回本进程，只用于没有置
 * vd->offloaded 的设备。交出去之后本层不再为它调 handle_queue */
void virtio_queue_set_offloaded(struct virtio_dev *vd, unsigned qi, bool on);

/* 队列在进程外处理的设备转来一次处理方的 used buffer 通知，通知抑制已经由处理方
 * 判断过。设备不在 DRIVER_OK 或队列没启用时丢弃：那是复位之前的通知 */
void virtio_queue_raise(struct virtio_dev *vd, unsigned qi);

/* device-specific configuration 变了：加 config_generation，DRIVER_OK 之后
 * 发配置变更通知 */
void virtio_config_changed(struct virtio_dev *vd);

/* ---- transport 调用 ---- */

/* queue_irqfd 的结果可能变了，转给设备的 irq_routing_changed */
void virtio_irq_routing_changed(struct virtio_dev *vd);

/* 设备进入需要复位才能恢复的状态。why 是英文短语。handle_queue 里队列坏掉
 * 不用设备自己调，返回后本层会检查；别的时机访问队列时由设备检查 vq_broken
 * 后调用 */
void virtio_device_error(struct virtio_dev *vd, const char *why);

/* ---- 诊断 ---- */

/* 带设备名的 vmm_guest_warn，使用者要包含 vmm.h */
#define virtio_guest_warn(vd, fmt, ...)                                       \
    vmm_guest_warn("%s: " fmt, (vd)->name, ##__VA_ARGS__)

#endif /* VMM_VIRTIO_VIRTIO_H */
