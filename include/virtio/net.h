/* include/virtio/net.h — virtio 网卡（--device virtio-net-pci|virtio-net-mmio,netdev=ID[,mac=MAC]）
 *
 * 三个队列：0 接收、1 发送、2 控制。只有一对收发队列：所有队列都在同一个 I/O
 * 线程上依次处理，多队列在这里带不来并行。
 *
 * 后端是 net/netdev.h 的 TAP，带 virtio 网络头打开。校验和与 TSO 的元数据在
 * guest 和 host 内核之间原样传递，设备不做分段：
 *   发送  guest 写的网络头复制一份、检查过再交给 TAP（不直接用 guest 内存里
 *        的那份，guest 可以在检查之后改它）。要求的 offload 没有协商时整帧
 *        丢弃：TAP 会照做，那样 guest 就绕过了协商。
 *   接收  TAP 能交来哪些 offload 由 TUNSETOFFLOAD 决定，设备让它始终等于
 *        guest 当前接受的 GUEST_CSUM/TSO4/TSO6（协商结果，或者控制队列的
 *        GUEST_OFFLOADS_SET 改过之后的值）。改设置之前已经进了 TAP 队列的帧
 *        仍按旧设置，所以每帧仍要检查：只有部分校验和的帧由设备补算，
 *        GSO 帧丢弃（设备不做分段）。
 *
 * 接收缓冲：协商了 MRG_RXBUF 时一帧可以拆进多个 buffer（num_buffers），没协商
 * 时一个 buffer 必须装下整帧，装不下就丢弃这一帧、buffer 留给后面的帧。环里的
 * buffer 不够放一帧时返回 NETDEV_RX_FULL，后端暂停读 TAP；设备这时才请驱动
 * 补充缓冲后 kick，平时接收队列不要 kick，否则驱动每补一次缓冲都是一次 exit。
 * 一批帧（netdev 的 rx_batch_end）只发布一次 used、只判断一次中断，这一批在
 * 同一刻全部完成，攒着不会拖住谁。
 *
 * 接收过滤（spec 5.1.6.5.1、5.1.6.5.2）：协商了 CTRL_RX 时按 promisc、allmulti、
 * 本机 MAC 和 MAC 表过滤，广播总是接收；表项超过 VIRTIO_NET_MAC_TABLE 时那一类
 * 全部接收（spec 允许过滤得更宽）。复位后 promisc 是打开的：没协商 CTRL_RX 的
 * 驱动没法设置过滤，设备也就不能替它丢帧；Linux 驱动打开网卡时会明确关掉。
 *
 * 参考：OASIS VirtIO 1.3 第 5.1 节（Network Device）；linux/virtio_net.h。
 */
#ifndef VMM_VIRTIO_NET_H
#define VMM_VIRTIO_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>
#include <linux/virtio_net.h>

#include "devices/device.h"
#include "net/netdev.h"
#include "virtio/virtio.h"

#define VIRTIO_NET_RXQ          0
#define VIRTIO_NET_TXQ          1
#define VIRTIO_NET_CTRLQ        2
#define VIRTIO_NET_NR_QUEUES    3

#define VIRTIO_NET_QUEUE_SIZE   256

/* 一次 handle_queue 最多发送的帧数，和后端一次读的帧数（NETDEV_RX_BATCH）
 * 取一样，收发两个方向一批的分量相当 */
#define VIRTIO_NET_TX_BATCH     64

/* 单播、组播各自的 MAC 表容量，和 QEMU 的 MAC_TABLE_ENTRIES 一样 */
#define VIRTIO_NET_MAC_TABLE    64

/* 配置空间只到 status：max_virtqueue_pairs 之后的字段依赖没有提供的 feature。
 * 不用 sizeof(struct virtio_net_config)，它随编译机的头文件版本增长 */
#define VIRTIO_NET_CONFIG_LEN   (offsetof(struct virtio_net_config, max_virtqueue_pairs))

#define VIRTIO_NET_DEFAULT_MAC  "52:54:00:12:34:57"

/* guest 能接受的 offload，也就是 CTRL_GUEST_OFFLOADS 能开关的位 */
#define VIRTIO_NET_GUEST_OFFLOADS                                             \
    ((1ULL << VIRTIO_NET_F_GUEST_CSUM) | (1ULL << VIRTIO_NET_F_GUEST_TSO4) |  \
     (1ULL << VIRTIO_NET_F_GUEST_TSO6))

struct virtio_net_filter {
    bool    promisc, allmulti;
    bool    uni_overflow, multi_overflow;   /* 表装不下：这一类全部接收 */
    unsigned n_uni, n_multi;
    uint8_t uni[VIRTIO_NET_MAC_TABLE][6];
    uint8_t multi[VIRTIO_NET_MAC_TABLE][6];
};

/* 设备自己的计数，netdev 的计数之外只有后端看不到的那些 */
struct virtio_net_stats {
    uint64_t rx_csum_fixed;     /* guest 不接受部分校验和，设备补算 */
    uint64_t tx_dropped;        /* 网络头要求了没有协商的 offload */
};

struct virtio_net {
    struct virtio_dev        vd;
    struct netdev           *net;
    struct virtio_net_config cfg;
    uint8_t                  perm_mac[6];   /* mac= 的值，复位时恢复 */

    /* 协商结果和控制队列设置的状态，复位清零 */
    bool                     mrg_rxbuf;
    uint64_t                 guest_offloads;    /* VIRTIO_NET_GUEST_OFFLOADS 的子集 */
    struct virtio_net_filter filter;

    bool                     rx_pushed;     /* 有 push 了还没发布的接收 buffer */
    struct virtio_net_stats  stats;

    /* 收发都在 I/O 线程上持 io_lock 进行，共用一份。容量是 Queue Size，合法的
     * chain 不会因为段数被拒绝 */
    struct vq_seg            seg[VIRTIO_NET_QUEUE_SIZE];
    struct iovec             iov[VIRTIO_NET_QUEUE_SIZE + 1];
    /* 接收一帧用到的各个 buffer，push 之前先记下来；num_buffers 在第一个
     * buffer 里的两个字节，帧放完才知道它的值 */
    uint16_t                 rx_head[VIRTIO_NET_QUEUE_SIZE];
    uint32_t                 rx_len[VIRTIO_NET_QUEUE_SIZE];
    uint8_t                 *rx_nbuf[2];
    /* guest 不接受部分校验和时，帧拷到这里补算 */
    uint8_t                  fixbuf[NETDEV_RX_BUF - NETDEV_VNET_HDR_LEN];
};

/* 填好 n->vd，之后交给某个 transport 挂载。n 已清零 */
void virtio_net_init(struct virtio_net *n, const char *name, struct netdev *net,
                     const uint8_t mac[6]);

/* netdev 的前端回调，I/O 线程上调用，自己拿 io_lock。放在这里给单元测试直接调 */
enum netdev_rx_result virtio_net_receive(void *opaque, const uint8_t *frame, size_t len);
void virtio_net_rx_batch_end(void *opaque);

extern const struct vmm_device_type virtio_net_pci_device_type;
extern const struct vmm_device_type virtio_net_mmio_device_type;

#endif /* VMM_VIRTIO_NET_H */
