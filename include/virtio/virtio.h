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
 * 线程模型分两面：
 *   - 控制面：驱动读写寄存器、复位、设备主动改配置，持 vm->io_lock。kick 也在 vCPU
 *     线程上到达，只检查后写队列的 eventfd。
 *   - 数据面：处理一个队列，持这个队列的锁。设备可以把队列分成组（struct
 *     virtio_queue_group），每组一把锁、由一个事件循环处理，不同的组可以同时进行。没有
 *     分组的队列用 io_lock 和主循环，和控制面串行。
 *
 * 数据面要看的状态有 status、队列的启停、协商结果、DMA 是否允许，以及设备类型自己
 * 声明的那些。控制面在 virtio_pause 和 virtio_resume 之间改它们：pause 拿齐设备各组的
 * 锁，所以数据面持自己那一组的锁、控制面持 io_lock，读到的都是一致的值。驱动写
 * status=0 也走 pause，写返回时设备已经停止访问队列和 buffer，驱动可以马上收回内存。
 *
 * 锁的次序是先 io_lock 后组锁，数据面因此不能拿 io_lock，也就不能自己改 status。它发现
 * 队列坏了时只记下原因（virtio_data_error），设备从这一刻起不再处理任何队列；放开组锁
 * 之后，virtio_queue_unlock 再到控制面去置 NEEDS_RESET。
 *
 * 一次回调处理的请求数由设备自己限制（handle_queue 返回 true 表示没处理完），没处理完
 * 就重新写 eventfd、把锁让给等着的线程（lock.h）再来。否则 guest 的一个 vCPU 不停往
 * 队列里放请求，I/O 线程就一直占着锁，等着 pause 的 vCPU 停在 io_lock 里面，别的 vCPU
 * 的设备访问、其他后端、monitor 也跟着全部停住。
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

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "lock.h"
#include "virtio/virtqueue.h"

struct event_loop;
struct virtio_dev;
struct vmm_vm;

/* 够 virtio-blk 给每个 vCPU 一个队列 */
#define VIRTIO_MAX_QUEUES 32

/* handle_queue 是数据面，其余是控制面，持 io_lock。accept_features、reset 和 driver_ok
 * 调用时整个设备处于 virtio_pause 之中，可以直接改数据面要看的状态 */
struct virtio_dev_ops {
    /* 在队列所在组的事件循环上、持队列的锁（exclusive 的队列见下）调用，设备处于 DRIVER_OK，队列已启用且没坏。
     * 按 virtqueue.h 的标准循环处理队列 qi。返回 true 表示因为处理够了一批而停下、队列里
     * 可能还有请求。offloaded 的设备为 NULL */
    bool (*handle_queue)(struct virtio_dev *vd, unsigned qi);
    /* 可选，持队列 qi 的锁调用。返回 true 表示这个队列的请求会改别的队列要看的状态（例如
     * 网卡的控制队列），本层处理它时持 io_lock 并停下整个设备。哪个队列是这样的可以取决
     * 于协商结果 */
    bool (*exclusive)(struct virtio_dev *vd, unsigned qi);
    /* 可选。驱动置 FEATURES_OK 时、本层的检查通过之后调用。设备检查自己的 feature 之间的依赖（spec 2.2.1 的 “requires”），返回
     * false 拒绝；返回 true 时这组 feature 就是协商结果，设备据此设置自己的
     * 状态 */
    bool (*accept_features)(struct virtio_dev *vd, uint64_t features);
    /* 可选。设备复位（驱动写 0、整机复位）时调用，清掉设备类型自己的状态 */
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

/* transport 提供给本层的服务，除 notify_queue 外都在持 io_lock 时调用 */
struct virtio_transport_ops {
    /* 发一次 used buffer 通知（已经过通知抑制判断）。持队列 qi 的锁调用，不同的队列可以
     * 同时进来 */
    void (*notify_queue)(struct virtio_dev *vd, unsigned qi);
    /* 发一次配置变更通知 */
    void (*notify_config)(struct virtio_dev *vd);
    /* 设备复位：撤销中断，清掉 transport 自己的寄存器 */
    void (*reset)(struct virtio_dev *vd);
    /* 一个 eventfd，写一次就等于此刻对队列 qi 调一次 notify_queue，并且由
     * 内核完成、不经过本进程；做不到（中断要经过本进程的状态，例如 INTx
     * 的 ISR、被屏蔽的向量）时返回 -1。结果会随驱动的配置变化，变化之后
     * transport 调 virtio_irq_routing_changed */
    int  (*queue_irqfd)(struct virtio_dev *vd, unsigned qi);
};

/* 旁观并改变设备的时序，不改变它做什么。装上（vd->hooks 非 NULL）和去掉都要持 io_lock 并处
 * 于 virtio_pause 之中 */
struct virtio_hooks {
    /* 队列刚启用、即将停用。设备已暂停 */
    void (*queue_enabled)(struct virtio_dev *vd, unsigned qi);
    void (*queue_disabled)(struct virtio_dev *vd, unsigned qi);
    /* 该发一次 used buffer 通知了，持队列 qi 的锁。返回 true 表示由钩子负责发，本层不发 */
    bool (*notify)(struct virtio_dev *vd, unsigned qi);
    /* 见 virtio_settle */
    void (*settle)(struct virtio_dev *vd);
    /* 驱动刚完成一次寄存器访问（不含 kick 和中断状态：它们和驱动的其他步骤并发，次序不固
     * 定），持 io_lock。off 是 transport 自己的寄存器偏移，只用于诊断 */
    void (*accessed)(struct virtio_dev *vd, bool write, uint32_t off, uint32_t size,
                     const void *data);
};

/* 三块环地址寄存器的下标，spec 的名字是 Descriptor / Driver / Device Area */
enum virtio_ring_part { VIRTIO_RING_DESC, VIRTIO_RING_DRIVER, VIRTIO_RING_DEVICE };

/* 一起处理的一组队列，见文件头“线程模型” */
struct virtio_queue_group {
    struct event_loop *loop;        /* 由设备填写，NULL 表示主循环 */
    struct ranked_lock lock;
};

struct virtio_queue {
    struct vq          vq;
    struct virtio_dev *vd;
    struct virtio_queue_group *group;   /* 由设备在 virtio_init 之前填写，NULL 表示不分组 */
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
    /* 本层提供的 feature 里这台设备不能有的：有队列交给了不支持它们的处理方，而协商结果对所有
     * 队列都一样。在 virtio_init 之前填写 */
    uint64_t                     core_features_off;
    /* 队列的分组，queues[].group 指向其中的前 nr_groups 个 */
    struct virtio_queue_group    groups[VIRTIO_MAX_QUEUES];
    unsigned                     nr_groups;

    /* 位 i 表示队列 i 的请求互不依赖，完成的次序没有意义，设备可以按任意次序归还。置位要有
     * spec 的依据；接收方向的队列（网络包、字节流）归还的次序就是数据的次序，不能置 */
    uint32_t                     unordered_queues;

    /* 用户给的 --device id，没有时为 NULL */
    const char                  *id;

    /* 由 transport 在 virtio_init 之前填写 */
    const struct virtio_transport_ops *transport;
    void                              *transport_data;
    struct vq_mem                      mem;
    /* 设备此刻不能访问 guest 内存（PCI 的 Bus Master 关着），之后用 virtio_set_dma 改 */
    bool                               dma_blocked;

    /* 由本层维护 */
    struct vmm_vm      *vm;
    struct event_loop  *loop;
    const struct virtio_hooks *hooks;       /* 平时为 NULL */
    void               *hooks_data;
    uint8_t             status;
    uint64_t            driver_features;    /* 驱动写进来的，可能含无效位 */
    bool                driver_features_high;   /* 驱动接受过 64 位以上的 feature */
    unsigned            pause_depth;
    /* 数据面记下的、还没有置 NEEDS_RESET 的错误，没有时为 NULL */
    _Atomic(const char *) failure;
    struct virtio_queue queues[VIRTIO_MAX_QUEUES];
};

/* 全部队列放进同一个组：设备的队列共用一份状态时，它们只能依次处理，但仍然可以整个离开主
 * 循环。nr_queues 填好之后、virtio_init 之前调用 */
void virtio_group_all(struct virtio_dev *vd);

/* 把各组依次分给 loops 里的 nr 个事件循环，第 i 组归第 i % nr 个，在 virtio_init 之前调用。
 * nr 为 0 时都留在主循环；nr 比组数多时有的线程分不到事做，返回 VMM_ERR_INVAL */
int  virtio_spread_groups(struct virtio_dev *vd, struct event_loop *const *loops, unsigned nr);

/* 初始化队列并把每个队列的 eventfd 登记到事件循环，必须在 evl_start 之前。设备回到
 * 复位后的状态，但 transport 的状态由 transport 自己初始化：它要先有 kick eventfd
 * 才能注册到总线，注册之后才能碰中断 */
int  virtio_init(struct virtio_dev *vd, struct vmm_vm *vm,
                 struct event_loop *loop);

/* 回到刚初始化完的状态：status=0、feature 清空、队列停用。驱动写 status=0
 * 和整机复位都走这里 */
void virtio_reset(struct virtio_dev *vd);

/* 停下设备的数据面，返回时各组都没有在处理，也不会开始，直到 virtio_resume。持 io_lock
 * 调用，可以嵌套，中间不能放开 io_lock。一个线程不能同时停两个设备 */
void virtio_pause(struct virtio_dev *vd);
void virtio_resume(struct virtio_dev *vd);

/* 设备能不能访问 guest 内存。返回时按旧值进行的访问都已结束。不能访问时到来的 kick 不处理，恢复之后
 * 补上 */
void virtio_set_dma(struct virtio_dev *vd, bool allowed);

/* ---- transport 把驱动的寄存器访问翻译成下面的调用 ---- */

/* 每次驱动的寄存器访问处理完之后调用，见 struct virtio_hooks 的 accessed */
void virtio_accessed(struct virtio_dev *vd, bool write, uint32_t off, uint32_t size,
                     const void *data);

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

/* 在 handle_queue 之外访问队列 qi 时（例如后端送来数据）持有它的锁，进来时不能持有别的
 * 锁。unlock 时如果数据面出过错，还会去拿 io_lock 置 NEEDS_RESET */
void virtio_queue_lock(struct virtio_dev *vd, unsigned qi);
void virtio_queue_unlock(struct virtio_dev *vd, unsigned qi);

/* 队列 qi 此刻能不能处理，持它的锁或 io_lock 时调用：设备处于 DRIVER_OK 且没有要求复位，队列已启用、
 * 没坏，Bus Master 开着。handle_queue 由本层检查过才调用；设备在别的时机
 * （例如后端送来数据）访问队列之前自己调用它 */
bool virtio_queue_live(struct virtio_dev *vd, unsigned qi);

/* vq_flush 之后调用：按通知抑制规则决定要不要发 used buffer 通知 */
void virtio_queue_notify(struct virtio_dev *vd, unsigned qi);

/* 接下来要完成的请求让驱动以为此前的请求都已完成（中止命令、减少队列数之类）：让驱动此刻就看
 * 到它们。持设备每一组的锁调用。exclusive 的队列由本层在处理之前调 */
void virtio_settle(struct virtio_dev *vd);

/* 在队列 qi 自己的事件循环上再调用一次 handle_queue，和驱动 kick 了一次相同。任意线程。handle_queue
 * 因为后端收不下而停在半路的设备，等后端又收得下时用它接着做 */
void virtio_queue_rerun(struct virtio_dev *vd, unsigned qi);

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

/* 设备进入需要复位才能恢复的状态。why 是英文短语。控制面用 virtio_device_error，持
 * io_lock，返回时 NEEDS_RESET 已经置上；数据面用 virtio_data_error，持某个队列的锁，放开
 * 锁之后才置，why 要一直有效。handle_queue 里正在处理的那个队列坏掉不用设备自己调，返回
 * 后本层会检查；别的时机访问队列时由设备检查 vq_broken 后调用 */
void virtio_device_error(struct virtio_dev *vd, const char *why);
void virtio_data_error(struct virtio_dev *vd, const char *why);

/* ---- 诊断 ---- */

/* 带设备名的 vmm_guest_warn，使用者要包含 vmm.h */
#define virtio_guest_warn(vd, fmt, ...)                                       \
    vmm_guest_warn("%s: " fmt, (vd)->name, ##__VA_ARGS__)

#endif /* VMM_VIRTIO_VIRTIO_H */
