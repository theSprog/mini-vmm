/* include/virtio/net_handler.h — 在本进程之外处理网卡收发队列的一方
 *
 * virtio 网卡的控制队列、配置空间和状态机总在本进程，收发队列可以交给别人：host 内核，或者另一
 * 个进程。网卡在下面这些时机使唤它，不知道对方是谁。队列按对组织，第 k 对是 2k 接收、2k+1
 * 发送。
 *
 * 除 close 外都持 io_lock，设备停着（virtio_pause）。失败时已记日志。
 */
#ifndef VMM_VIRTIO_NET_HANDLER_H
#define VMM_VIRTIO_NET_HANDLER_H

#include <stdint.h>

struct virtio_net_handler;

struct virtio_net_handler_ops {
    /* 可选。驱动要的 feature 已经检查过，f 就是协商结果 */
    int  (*set_features)(struct virtio_net_handler *h, uint64_t f);
    /* DRIVER_OK：交出前 pairs 对里已启用的队列，发送全部开始，接收只开始前 rx_pairs 对。没启用
     * 的也收走 kick，驱动误发的 kick 才不会落到本进程的代码上 */
    int  (*start)(struct virtio_net_handler *h, unsigned pairs, unsigned rx_pairs);
    /* 停下所有队列、收回 kick；返回时对方不再访问 guest 内存。没启动时什么都不做 */
    void (*stop)(struct virtio_net_handler *h);
    /* 让前 rx_pairs 对在接收、其余的不接收，只涉及启动时交出去的队列。没启动时什么都不做 */
    int  (*set_rx)(struct virtio_net_handler *h, unsigned rx_pairs);
    /* transport 的中断路由变了 */
    void (*irq_routing_changed)(struct virtio_net_handler *h);
    /* 可选。进程退出时调用，事件循环已经停止 */
    void (*close)(struct virtio_net_handler *h);
};

/* 处理方的状态以它为第一个成员 */
struct virtio_net_handler {
    const struct virtio_net_handler_ops *ops;
};

#endif /* VMM_VIRTIO_NET_HANDLER_H */
