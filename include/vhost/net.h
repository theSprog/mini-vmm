/* include/vhost/net.h — 把 virtio 网卡的收发队列交给 vhost-net
 *
 * vhost-net 在内核线程里处理 virtqueue：从发送队列取帧直接写进 TAP，从 TAP
 * 读出的帧直接放进接收队列。一次 open("/dev/vhost-net") 是一个实例，管一对
 * 队列（接收在前，和 virtio 的 2k、2k+1 对应），有自己的内核线程，所以 N 对
 * 队列开 N 个实例，各队列才能并行。
 *
 * 控制队列 vhost-net 不认识，留在本进程处理，它改变的状态由 virtio/net.c 落到
 * 内核里：接收过滤和 offload 设在 TAP 上，用几对队列由本模块开关接收方向。
 *
 * 交给内核的东西：
 *   - 内存表：每个 RAM slot 一项，guest 物理地址 → 本进程虚拟地址。描述符里的
 *     buffer 地址由内核按它翻译；guest 运行期间 RAM 布局不变，打开时设一次。
 *   - 三块环的地址是本进程虚拟地址（VHOST_SET_VRING_ADDR），不经过内存表。
 *   - kick 就是队列的 ioeventfd，call 见 vhost/vhost.h 的 struct vhost_call。
 *   - 后端是 TAP 队列的 fd（VHOST_NET_SET_BACKEND）。设上它 vhost 才开始碰
 *     这个队列；设成 -1 停下，返回时内核保证不再访问环和 buffer，已经从 TAP
 *     预取、还没交付的帧退回 TAP。
 *
 * 什么时候能停、为什么要停：
 *   - 设备复位：驱动写 0 返回之后就会收回内存。
 *   - 减少队列对数：命令归还之后不能再往多出来的接收队列放包，vhost 手里可能
 *     还有预取的帧，所以先停接收，再从 TAP 上摘下队列。
 *   - 减少 guest 接受的 offload：TAP 里排着的帧是按旧设置来的，见
 *     vhost_net_set_rx 和 netdev_rx_drain 的调用方。
 * 停止不丢位置：vhost 记着自己取到 avail ring 的第几项，再设上后端就接着取。
 *
 * 出错：环里有无法处理的内容时 vhost 写 VRING_ERR eventfd，然后等下一次 kick。
 * 本模块停下所有队列，让设备进入 NEEDS_RESET，和用户态后端遇到坏队列一样。
 *
 * 不支持 packed ring：vhost-net 的 feature 里没有 VIRTIO_F_RING_PACKED
 * （drivers/vhost/net.c 的 vhost_net_bits）。以后的内核提供了，还要给
 * vhost_vring_setup 的 VRING_BASE 补上 packed 的 wrap counter 编码。
 *
 * vhost-net 不检查的东西，本进程也看不到：发送帧的网络头有没有用到没协商的
 * offload（TAP 仍检查它是否合法）；PCI 的 Bus Master 在运行中被清掉。
 *
 * 除 vhost_net_open、vhost_net_init 和 vhost_net_close 外都在持 io_lock 时调用。
 *
 * 参考：linux/vhost.h，内核 drivers/vhost/net.c、drivers/vhost/vhost.c。
 */
#ifndef VMM_VHOST_NET_H
#define VMM_VHOST_NET_H

#include <stdbool.h>

#include "net/netdev.h"
#include "vhost/vhost.h"

struct event_loop;
struct vmm_vm;
struct vhost_net;

/* 一个收发队列 */
struct vhost_net_vq {
    struct vhost_call call;         /* 必须是第一个成员，set_call 里由它转回 */
    struct vhost_net *vn;
    int               vhost_fd;     /* 所在队列对的 vhost 实例 */
    unsigned          index;        /* 队列在实例里的编号：0 接收，1 发送 */
    int               err_fd;       /* VRING_ERR eventfd */
    bool              ready;        /* 环的参数已经交给 vhost */
    bool              running;      /* 设了后端 */
};

struct vhost_net {
    struct virtio_dev  *vd;
    struct netdev      *nd;
    unsigned            nr_pairs;
    struct vhost_net_vq vq[2 * NETDEV_MAX_QUEUES];   /* 下标就是 virtio 队列号 */
};

/* 按 nd 的队列数打开那么多个 /dev/vhost-net，交出内存表。在事件循环启动之前
 * 调用。失败时已打印原因 */
int  vhost_net_open(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                    struct vmm_vm *vm, struct event_loop *loop);

/* 同上，实例已经打开成 fds[0..nr_queues)。失败时 fd 由调用方关闭 */
int  vhost_net_init(struct vhost_net *vn, struct virtio_dev *vd, struct netdev *nd,
                    const int *fds, struct vmm_vm *vm, struct event_loop *loop);

/* DRIVER_OK 时调用：前 pairs 对队列交给 vhost，发送全部开始，接收只开始前
 * rx_pairs 对。之前排在 TAP 里的帧丢掉。失败时全部停下并返回错误 */
int  vhost_net_start(struct vhost_net *vn, unsigned pairs, unsigned rx_pairs);

/* 停下所有队列、收回 kick；返回时内核不再访问 guest 内存。没启动时什么都不做 */
void vhost_net_stop(struct vhost_net *vn);

/* 让前 rx_pairs 对在接收、其余的不接收，只涉及启动时交出去的队列。没启动时
 * 什么都不做 */
int  vhost_net_set_rx(struct vhost_net *vn, unsigned rx_pairs);

/* transport 的中断路由变了 */
void vhost_net_irq_routing_changed(struct vhost_net *vn);

/* 进程退出时调用，事件循环已经停止：停下并关闭所有实例 */
void vhost_net_close(struct vhost_net *vn);

#endif /* VMM_VHOST_NET_H */
