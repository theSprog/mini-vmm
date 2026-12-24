/* include/virtio/vsock.h — virtio socket 设备：guest 和 host 的程序用 socket 通信，不经过网卡
 *
 * 地址是 (CID, 端口)：CID 标识一台机器，host 固定是 2，guest 的由命令行给定，写在配置空
 * 间里。guest 里的程序用普通的 socket API，地址族换成 AF_VSOCK，不需要 IP 地址、路由和防
 * 火墙规则，guest 的网络配置坏了也照样能用。
 *
 * 三个队列：0 是 host 发给 guest 的包，1 是 guest 发给 host 的包，2 是事件（迁移之后告诉
 * 驱动 CID 可能变了；这里没有要报的事件，驱动放进来的 buffer 一直留着）。包的含义在
 * vsock/conn.h，本层只负责从队列里取 buffer、把包放进去。
 *
 * 两个方向不能互相等：guest 发来一堆要回 RST 的包，而接收队列没有 buffer 时，发送队列也
 * 要尽量往前走，否则驱动等着发送完成、设备等着接收 buffer，谁也动不了。能记住的 RST 有
 * 上限，记满了才停下，发出一些之后继续。
 *
 * 只提供 SOCK_STREAM。SEQPACKET 要保留消息边界，host 后端是字节流，没有地方放边界。
 *
 * 参考：OASIS VirtIO 1.4 第 5.10 节（Socket Device）；linux/virtio_vsock.h。
 */
#ifndef VMM_VIRTIO_VSOCK_H
#define VMM_VIRTIO_VSOCK_H

#include <stdio.h>
#include <linux/virtio_vsock.h>

#include "devices/device.h"
#include "virtio/virtio.h"
#include "vsock/conn.h"

struct monitor;

enum { VSOCK_RXQ, VSOCK_TXQ, VSOCK_EVENTQ, VSOCK_NR_QUEUES };

#define VIRTIO_VSOCK_QUEUE_SIZE  256
/* 一次回调最多处理的包数，之后让出 io_lock */
#define VIRTIO_VSOCK_BATCH       64

struct virtio_vsock {
    struct virtio_dev          vd;
    struct virtio_vsock_config cfg;     /* 小端 */
    struct vsock               proto;
    bool                       filling;     /* 正在往接收队列里放包 */
    bool                       tx_blocked;  /* 记不下更多 RST，发送队列停下了 */
    struct vq_seg              seg[VIRTIO_VSOCK_QUEUE_SIZE];
};

/* 填好 s->vd。s 已清零，s->proto 的 guest_cid、ops、host、vm、loop 已填好；其余字段由这
 * 里填写。在 evl_start 之前 */
int  virtio_vsock_init(struct virtio_vsock *s, const char *name);

/* --device virtio-vsock-pci / virtio-vsock-mmio，属性：
 *   guest-cid=N     guest 的 CID，3 以上，同一台 host 上由使用者保证不重复
 *   uds-path=PATH   host 一侧的 unix socket，见 vsock/uds.h
 *   vhost=on        换成 host 内核处理，见 vhost/vsock.h，这时没有 uds-path */
extern const struct vmm_device_type virtio_vsock_pci_device_type;
extern const struct vmm_device_type virtio_vsock_mmio_device_type;

/* 进程退出、I/O 线程停下之后：关闭连接，删除 socket 文件 */
void virtio_vsock_close_all(void);
/* 每个设备和它的连接 */
void virtio_vsock_report(FILE *f);
/* monitor 的 info vsock */
int  virtio_vsock_monitor_register(struct monitor *m);

#endif /* VMM_VIRTIO_VSOCK_H */
