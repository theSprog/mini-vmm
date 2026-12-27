/* include/vhost/user.h — vhost-user 的 front end：把 virtio 设备的队列交给另一个进程
 *
 * vhost 把队列交给内核，vhost-user 把队列交给另一个进程：同样的几步（内存表、
 * 环的大小和地址、kick 和 call eventfd）由 ioctl 换成 unix socket 上的消息
 * （vhost/user_msg.h）。后端进程映射同一块 guest 内存，自己取请求、写完成；kick
 * 是 KVM 直接写的 ioeventfd，call 是直接注入中断的 irqfd，数据路径不经过本进程。
 *
 * 本模块管一条连接和经它交出去的环，不知道设备类型，也不决定哪些队列什么时候交出去：
 * 那是使用者的事，它可以交出整台设备的队列，也可以只交一部分、其余的留在本进程。环的
 * 编号就是设备的队列号。
 *
 * 次序由使用者保证：
 *   - 打开：vhost_user_connect 连接、协商 protocol feature、读 feature；使用者再问队列数
 *     和配置空间；最后 vhost_user_attach 交出内存表。guest 运行期间 RAM 布局不变，内存表
 *     只交一次。
 *   - FEATURES_OK：协商结果交给后端（SET_FEATURES）。
 *   - DRIVER_OK：队列依次交出去，每个队列的最后一条是 SET_VRING_KICK，后端从收到它起
 *     处理这个环。
 *   - 复位：GET_VRING_BASE 停下每一个环，得到回复之后后端不再碰它。
 *
 * 环有两个独立的状态（协议的 Ring states）。停止的环后端完全不碰。启动而没有启用的环，后端
 * 要取走请求但不执行它们，网卡的说法是不交付收到的帧、丢掉要发的帧。运行中可以随时启用和
 * 停用，不需要停下环，环的进度也不受影响。
 *
 * 每条消息都等对方处理完再往下走：要求后端支持 REPLY_ACK，SET_* 消息一律带
 * NEED_REPLY。这样一条消息的语义和 ioctl 一样，出错时知道是哪一条；后端悄悄忽略
 * 一条消息、之后读写错地址这类问题也不会出现。
 *
 * 为什么停环之前自己先等（completes）：协议要求后端回答 GET_VRING_BASE 之前做完在途请
 * 求，但有的后端（QEMU 的 qemu-storage-daemon）不等就回答，之后才完成的请求会写进
 * guest 已经收回、另作他用的内存。这里先记下 avail.idx，kick 一次（队列里可能有
 * 驱动没 kick 的请求），等 used.idx 追上它。等的办法是定期查看 used.idx，因为没
 * 有可以等的信号：完成时发不发中断由驱动写的抑制字段决定。网卡不能这样等：接收队列里总
 * 有等着的 buffer，没有帧到达就永远不会完成，所以只能相信后端对 GET_VRING_BASE 的回复。
 *
 * 等待没有超时，只在等得久时提示一次：后端还可能在写 guest 内存时放弃等待，
 * guest 的内存会被悄悄写坏。后端进程退出时 socket 断开，等待随之结束。代价是后端
 * 卡住（没有退出）期间本进程持着 io_lock 等，别的 vCPU 的设备访问和 monitor 也停
 * 住。
 *
 * 后端断开（崩溃、被杀、违反协议）：报错并注明 socket 和后端 pid，调一次 lost，由设备决定怎样
 * 告诉 guest；VM 和别的设备继续运行。不重连，因为环的进度只在后端手里，断开时哪些请求已经
 * 写了一半无从知道，要做对得让后端把在途请求记在双方共享的内存里（协议的 inflight 机制）。
 *
 * 处理方报告环坏了（写 VRING_ERR eventfd）时只置 NEEDS_RESET，连接还在，驱动复位
 * 之后可以继续用。
 *
 * 除 vhost_user_connect、vhost_user_attach 和它们之间的调用外，都持 io_lock。失败时都已记日志。
 *
 * 参考：QEMU docs/interop/vhost-user.rst；OASIS VirtIO 1.3 第 2、3 章。
 */
#ifndef VMM_VHOST_USER_H
#define VMM_VHOST_USER_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "vhost/vhost.h"
#include "virtio/virtio.h"

struct event_loop;
struct vmm_vm;

/* 一个队列交给后端之后的状态。环的地址另存一份，因为驱动复位时本层先清掉队列，
 * 之后才轮到设备停下后端 */
struct vhost_user_ring {
    struct vhost_call  call;        /* 必须是第一个成员，set_call 里由它转回 */
    struct vhost_user *vu;
    int                err_fd;      /* VRING_ERR eventfd */
    bool               started;     /* 后端在处理它 */
    bool               enabled;     /* started 时有意义，见文件头“两个独立的状态” */
    bool               failed;      /* 后端报告环坏了，不会再有请求完成 */
    uint16_t           size;
    const uint16_t    *avail_idx;
    const uint16_t    *used_idx;
};

struct vhost_user {
    /* 由使用者在连接之前填写 */
    struct virtio_dev *vd;          /* name 已填好 */
    bool               completes;   /* 环里的每个请求都会自己完成：停环之前先等它们 */
    /* 连接断开时调用一次，持 io_lock。设备还没有挂到 transport 上时不调用 */
    void             (*lost)(struct vhost_user *vu);

    /* 由本模块维护 */
    int                sock;        /* 没有时是 -1 */
    pid_t              pid;         /* 后端进程，日志用；0 表示不知道 */
    char              *path;
    bool               dead;        /* 连接已经不能用 */
    uint32_t           waiting;     /* 正在等哪个请求的回复，日志用 */
    bool               slow_warned;
    uint64_t           features;    /* 后端提供的全部 feature */
    uint64_t           protocol;    /* 协商好的 protocol feature */
    struct vhost_user_ring ring[VIRTIO_MAX_QUEUES];
};

/* 连接 path 并协商到可以问队列数为止。with_config 时后端必须能提供配置空间。失败时没有留下
 * 连接 */
int  vhost_user_connect(struct vhost_user *vu, const char *path, struct vmm_vm *vm,
                        bool with_config);

/* 后端支持的队列数。协议没有规定单位，后端按设备类型的习惯回答：网卡是收发对数，别的设备是
 * 队列数。没有说支持多队列的是 1 */
int  vhost_user_max_queues(struct vhost_user *vu, uint64_t *max);

/* 只在 with_config 连上时可用 */
int  vhost_user_read_config(struct vhost_user *vu, void *config, unsigned len);

/* 交出内存表，准备好前 nr_rings 个环，登记到还没启动的事件循环。之后的消息只在设备的回调里发 */
int  vhost_user_attach(struct vhost_user *vu, unsigned nr_rings, struct vmm_vm *vm,
                       struct event_loop *loop);

/* 打开到一半失败时关掉连接 */
void vhost_user_disconnect(struct vhost_user *vu);

/* 环都停着的时候才能调用 */
int  vhost_user_set_features(struct vhost_user *vu, uint64_t features);

/* 把已启用的队列 qi 交给后端，从头开始 */
int  vhost_user_ring_start(struct vhost_user *vu, unsigned qi, bool enable);
/* 运行中启用或停用一个已经启动的环。返回之后后端已经按新的状态处理 */
int  vhost_user_ring_enable(struct vhost_user *vu, unsigned qi, bool on);
/* 返回之后后端不再访问这个环和其中的 buffer。没有启动时什么都不做 */
void vhost_user_ring_stop(struct vhost_user *vu, unsigned qi);

/* transport 的中断路由变了 */
void vhost_user_irq_routing_changed(struct vhost_user *vu);

#endif /* VMM_VHOST_USER_H */
