/* include/vhost/vsock.h — 收发队列由 host 内核的 vhost-vsock 处理的 virtio socket 设备
 *
 * vhost-vsock 是 host 内核里 AF_VSOCK 的一个 transport。guest 发来的包由内核线程从发送队
 * 列取出，直接交给 host 上的 AF_VSOCK socket；host 的程序往 socket 里写的数据变成包，直接
 * 放进接收队列。连接、流控、关闭都由内核的 vsock 协议栈做，本进程看不到连接，host 的程
 * 序也不经过本进程，用普通的 AF_VSOCK socket 连 (guest CID, 端口) 就行。
 *
 * 一次 open("/dev/vhost-vsock") 是一个实例，对应一台 guest。内核靠 CID 把包送到对应的实
 * 例，所以 CID 在整台 host 上不能重复，已经被别的实例用着时启动报错。
 *
 * 只有收发两个队列交给内核，事件队列留在本进程：vhost-vsock 不认识它，而它本来就没有事件
 * 要报，驱动放进来的 buffer 一直留着。
 *
 * 复位要关掉实例再重新打开，只停下是不够的。VHOST_VSOCK_SET_RUNNING 设成 0 只让内核不再
 * 碰环，实例和 CID 都还在，连接就还在：
 *   - host 的程序不知道 guest 已经没有了，连接一直开着，读的一方永远等下去；
 *   - 排着没发的包会发给重启之后的 guest，它不认识这些连接。
 * 实例关闭时内核给它的所有连接报 ECONNRESET，丢掉排着的包（vhost_vsock_dev_release），这
 * 正是一台机器断电时对端该看到的。用新的实例重新占住同一个 CID，两步之间这个 CID 是空
 * 着的，被别的进程抢走时设备不能用，DRIVER_OK 时报 NEEDS_RESET，之后每次复位再试。
 *
 * 出错：环里有无法处理的内容时 vhost 写 VRING_ERR eventfd。本模块停下设备并要求复位。
 *
 * vsock 的 feature 里 SEQPACKET 由内核实现，内核支持时照转给 guest。packed ring 内核不支
 * 持（drivers/vhost/vsock.c 的 vhost_vsock_bits）。
 *
 * 参考：linux/vhost.h；内核 drivers/vhost/vsock.c、net/vmw_vsock/；OASIS VirtIO 1.4 第 5.10
 * 节（Socket Device）。
 */
#ifndef VMM_VHOST_VSOCK_H
#define VMM_VHOST_VSOCK_H

#include <stdbool.h>
#include <stdint.h>
#include <linux/virtio_vsock.h>

#include "vhost/vhost.h"
#include "virtio/virtio.h"

#define VHOST_VSOCK_NR_VQS  2       /* 接收、发送，和 virtio 的队列号相同 */

struct vhost_vsock {
    struct virtio_dev          vd;      /* 必须是第一个成员 */
    struct virtio_vsock_config cfg;     /* 小端 */
    struct vmm_vm             *vm;
    uint32_t                   guest_cid;
    struct vhost_instance      in;      /* fd 是 -1 表示复位时没能重新打开 */
    bool                       started; /* 这个实例交出去过队列，复位时要换掉 */
    struct vhost_vq            vq[VHOST_VSOCK_NR_VQS];
};

/* 打开实例、占住 CID，填好 v->vd。v 已清零。在事件循环启动之前调用。失败时已打印原因 */
int  vhost_vsock_init(struct vhost_vsock *v, const char *name, uint32_t guest_cid,
                      struct vmm_vm *vm, struct event_loop *loop);

/* 进程退出、事件循环停下之后：关闭实例，host 上连着的程序看到连接被重置 */
void vhost_vsock_close(struct vhost_vsock *v);

#endif /* VMM_VHOST_VSOCK_H */
