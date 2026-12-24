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

struct event_loop;
struct virtio_dev;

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

/* 读掉一个非阻塞 eventfd 的计数，返回之前是不是不为 0 */
bool vhost_eventfd_read(int fd, const char *dev);

#endif /* VMM_VHOST_VHOST_H */
