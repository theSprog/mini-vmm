/* include/vhost/vhost.h — 各种 vhost 后端共用的前端：把一个 virtqueue 交给内核
 *
 * vhost 是内核里的 virtqueue 处理方，用户态通过 /dev/vhost-* 字符设备上的
 * ioctl 把队列交给它：环有多大（VRING_NUM）、三块环在哪（VRING_ADDR）、从
 * avail ring 的第几项开始取（VRING_BASE）、驱动的通知从哪个 eventfd 来
 * （VRING_KICK）、处理完要通知驱动时写哪个 eventfd（VRING_CALL）。这几步对
 * vhost-net、vhost-vdpa 等都一样，差别在地址的含义：vhost-net 填本进程的
 * 虚拟地址，vhost-vdpa 填设备看到的 IOVA。调用方算好地址再交进来。
 *
 * kick 填 ioeventfd 用的那个 eventfd 时，guest 写通知寄存器由 KVM 直接唤醒
 * vhost；call 填挂在 KVM 上的 irqfd 时，vhost 写它就由 KVM 注入中断。两头都
 * 不经过本进程，这是数据路径上没有用户态 exit 的原因。
 *
 * 中断（struct vhost_call）：每个队列有一个中转 eventfd，I/O 线程读到后调
 * virtio_queue_raise，由 transport 按 INTx、MSI-X 屏蔽等状态处理。transport 的
 * queue_irqfd 给出可以直接写的 irqfd 时（MSI-X 打开、向量没屏蔽），把它交给
 * vhost 做 call eventfd，中断由 KVM 直接注入；路由变化时（屏蔽、改向量）换回
 * 中转 eventfd。
 *
 * 实例和它的队列（vhost_instance_setup、struct vhost_vq）：一次 open("/dev/vhost-*")
 * 是一个实例。环和 buffer 都用本进程的虚拟地址，buffer 的 GPA 由内核按内存表翻译。只有
 * 收发队列由内核处理，设备的其余队列和寄存器仍在本进程，所以队列一个个交出去、收回来。
 * 参数交出去之后内核还不碰环，开始和停止的办法由具体的设备定义（vhost-net 是给队列设后
 * 端，vhost-vsock 是 SET_RUNNING）。
 *
 * 内存表每一项是一段连续的、此刻可以访问的 guest 内存，插拔内存时换一张新的，运行中的实例
 * 也能换。内核限制项数（vhost 模块的 max_mem_regions）。插上的块零散得超过它时，每个可插拔
 * 的区域合成一项，从第一个插上的块到最后一个：中间没插上的块又能被访问，好过插不上内存。
 *
 * 所有函数失败时已带设备名和 errno 记了日志，返回 VMM_ERR_SYS。
 *
 * 参考：linux/vhost.h、linux/vhost_types.h，内核 drivers/vhost/vhost.c。
 */
#ifndef VMM_VHOST_VHOST_H
#define VMM_VHOST_VHOST_H

#include <stdbool.h>
#include <stdint.h>

#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

#include "mem_plug.h"

struct event_loop;
struct virtio_dev;
struct vmm_vm;

/* 整个设备由处理方提供时，24..49 号 feature（环和 transport 的）里可以照转给
 * guest 的几位：它们只约定环的用法，由处理方实现，本进程的 transport 不必配合。
 * 别的位要么要 transport 提供寄存器（NOTIFICATION_DATA、RING_RESET 等），要么是
 * legacy 接口的；RING_PACKED 也不转，因为队列参数的检查和 VRING_BASE 的编码都按
 * split ring 做 */
#define VHOST_RING_FEATURES                                                   \
    (1ULL << VIRTIO_F_VERSION_1 | 1ULL << VIRTIO_RING_F_INDIRECT_DESC |       \
     1ULL << VIRTIO_RING_F_EVENT_IDX | 1ULL << VIRTIO_F_IN_ORDER |            \
     1ULL << VIRTIO_F_ORDER_PLATFORM)

/* 一个队列交给 vhost 时的参数，地址按后端的约定填 */
struct vhost_vring_cfg {
    unsigned index;
    unsigned num;
    uint64_t desc;
    uint64_t avail;
    uint64_t used;
    int      kick_fd;
};

/* ioctl 并在失败时记日志。dev 是设备名，what 是 ioctl 的名字 */
int vhost_ioctl(int fd, unsigned long req, void *arg, const char *dev, const char *what);

/* 依次设置大小、起点（0，即刚复位的环）、地址和 kick eventfd */
int vhost_vring_setup(int fd, const char *dev, const struct vhost_vring_cfg *c);

/* 一个队列的 call eventfd。前三个成员由调用方填好再调 vhost_call_init */
struct vhost_call {
    struct virtio_dev *vd;
    unsigned           qi;          /* 设备里的队列号 */
    /* 把 fd 交给处理方做这个队列的 call eventfd，怎么交由各后端决定（ioctl 或者
     * socket 消息）。处理方自己复制一份引用，fd 仍归本进程。失败时已记日志 */
    int              (*set_call)(struct vhost_call *c, int fd);
    int                relay_fd;    /* 中转 eventfd */
    /* 此刻交给 vhost 的：relay_fd 或 transport 给的 irqfd；-1 表示处理方手上
     * 没有，下一次 vhost_call_sync 一定下发 */
    int                given;
};

/* 建中转 eventfd，登记到还没启动的事件循环 */
int vhost_call_init(struct vhost_call *c, struct event_loop *loop);

/* 让 vhost 手上的 call eventfd 跟上 transport 的中断路由，没变时不重复下发。
 * 只管运行中设备已启用的队列，别的队列在启动时才交给 vhost。持 io_lock */
int vhost_call_sync(struct vhost_call *c);

/* 一个实例。fd 由使用者打开和关闭，关闭后要写成 -1 */
struct vhost_instance {
    int                 fd;
    const char         *name;       /* 设备名 */
    struct vmm_vm      *vm;
    struct mem_listener mem;        /* 内存插拔时换一张新的内存表 */
};

/* 打开之后的第一步：占有实例，确认内核支持 need 里的每一位 feature，交出内存表。have 非空
 * 时放内核支持的全部 feature。in 起初清零，换一个新的 fd 时可以再调一次。失败时 fd 仍由调用
 * 方关闭 */
int vhost_instance_setup(struct vhost_instance *in, int fd, const char *name,
                         struct vmm_vm *vm, uint64_t need, uint64_t *have);

/* 交给一个实例的一个队列 */
struct vhost_vq {
    struct vhost_call call;         /* 必须是第一个成员，set_call 里由它转回 */
    struct vhost_instance *in;
    unsigned          index;        /* 队列在实例里的编号 */
    int               err_fd;       /* VRING_ERR eventfd */
    bool              ready;        /* 环的参数已经交给内核 */
    /* 环里有内核无法处理的内容，avail_idx 是它取到的位置。在 I/O 线程上持 io_lock 调
     * 用，要停下设备 */
    void            (*on_error)(struct vhost_vq *q, unsigned avail_idx);
};

/* 设备的第 qi 个队列对应实例 in 的第 index 个 vring。q 已清零。把中断和错误的 eventfd
 * 登记到还没启动的事件循环 */
int vhost_vq_init(struct vhost_vq *q, struct virtio_dev *vd, unsigned qi,
                  struct vhost_instance *in, unsigned index,
                  void (*on_error)(struct vhost_vq *, unsigned), struct event_loop *loop);

/* DRIVER_OK 时：kick 不再由本进程处理，队列启用了就把环的参数交给内核。没启用的也收走
 * kick，驱动误发的 kick 才不会落到本进程的代码上。失败时由调用方 vhost_vq_take_back。
 * 持 io_lock */
int vhost_vq_hand_over(struct vhost_vq *q);

/* 收回 kick。调用之前内核已经停止处理这个队列。没交出去时无害。持 io_lock */
void vhost_vq_take_back(struct vhost_vq *q);

/* 读掉一个非阻塞 eventfd 的计数，返回之前是不是不为 0 */
bool vhost_eventfd_read(int fd, const char *dev);

#endif /* VMM_VHOST_VHOST_H */
