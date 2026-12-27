/* include/vhost/user_net.h — 把 virtio 网卡的收发队列交给 vhost-user 后端进程
 *
 * 协议见 vhost/user.h，什么时候交、什么时候停见 virtio/net_handler.h。后端是用户态的网络程序
 * （passt、DPDK 的 vhost 端口、虚拟交换机），帧在它和 guest 的 buffer 之间直接来往。控制队列、
 * 配置空间仍由本进程处理，后端不知道有它们。
 *
 * feature 分成三类：
 *   - 要由处理帧的人实现的（校验和、分段、MRG_RXBUF、MQ），后端有的才提供；
 *   - 环的用法（INDIRECT_DESC、EVENT_IDX），本进程的 virtqueue 都支持，但它们对整台设备只协商
 *     一次，后端不支持就都不能提供；
 *   - 控制队列和配置空间的（CTRL_*、MAC、STATUS），与后端无关。
 * 交给后端的协商结果只含它自己提供过的位。
 *
 * 不提供 CTRL_GUEST_OFFLOADS：它让驱动在运行中改变自己接受哪些 offload，而后端只从
 * SET_FEATURES 得知这件事。协议没有规定环在运行时改这些位意味着什么，DPDK 除了记脏页的那一位
 * 一律拒绝。提供了却做不到，后端就会接着交来驱动已经不接受的帧。
 *
 * 用几对队列（VQ_PAIRS_SET）：发送队列一直启用，因为停用的环会丢掉还没发的帧，而驱动在命令之前
 * 放进去的帧仍要发出去；接收队列按对数启用和停用，后端回复之后就不再往停用的队列放帧，这正是
 * 命令归还时设备要保证的。
 *
 * 接收过滤（MAC 表、promisc）只记下来，不起作用：协议没有办法告诉后端。规范的 Setting MAC
 * Address Filtering 一节允许设备放行得更宽，驱动本来就要自己再检查一遍。
 *
 * 后端断开时网卡的链路变成断开，和拔掉网线一样：这是网卡本来就会遇到、驱动本来就会处理的情况。
 * 不置 NEEDS_RESET，因为驱动复位也换不来一个新的后端。之后网卡一直可以探测、复位、配置，只是没
 * 有帧来往。
 */
#ifndef VMM_VHOST_USER_NET_H
#define VMM_VHOST_USER_NET_H

#include "vhost/user.h"
#include "virtio/net_handler.h"

struct virtio_net;

struct vhost_user_net {
    struct virtio_net_handler h;    /* 必须是第一个成员 */
    struct vhost_user         vu;
    struct virtio_net        *n;
    unsigned                  pairs;    /* 启动时交出去的对数，没启动时是 0 */
};

/* 连接 path，按后端的能力改 n 提供的 feature，成为 n 的处理方。u 已清零，n 已经
 * virtio_net_init，还没有交给 transport。失败时已记日志 */
int vhost_user_net_open(struct vhost_user_net *u, const char *path, struct virtio_net *n,
                        struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_NET_H */
