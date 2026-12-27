/* include/virtio/net.h — virtio 网卡（--device virtio-net-pci|virtio-net-mmio,netdev=ID[,mac=MAC]
 * [,rss=on][,hash=on]）
 *
 * 队列按收发对组织（spec 5.1.2）：第 k 对是 2k 接收、2k+1 发送，控制队列在所有
 * 收发对之后。netdev 有 N 个队列（queues=N）时设备有 N 对，N > 1 才提供
 * VIRTIO_NET_F_MQ 和配置空间的 max_virtqueue_pairs，所以 N=1 时 guest 看到的
 * 设备和单队列网卡完全一样。MQ 和 RSS 都没协商时只有第一对可用，控制队列在 2；协商了
 * 在 2N。transport 报的队列数总是 2N+1，没协商时 3..2N 不被使用。
 *
 * 用几对（virtqueue_pairs）由驱动的 VQ_PAIRS_SET 决定，复位后是 1。第 k 对和
 * TAP 的第 k 个队列一一对应：发送队列 k 的帧写进 TAP 队列 k，TAP 队列 k 读出的
 * 帧放进接收队列 k。TAP 队列跟着 virtqueue_pairs 挂上或摘下，host 内核只往挂着
 * 的队列分流；同一条流的回包进同号队列是内核的流表做到的（net/netdev.h）。
 * 摘下之前已经读出来的帧、以及复位后到 TAP 跟上之前的帧，落在 virtqueue_pairs
 * 之外的队列上时丢弃：spec 规定设备从放回 VQ_PAIRS_SET 那一刻起不能再往那些
 * 接收队列放包。发送队列不受 virtqueue_pairs 限制：驱动在命令之前放进去的帧
 * 仍要发出去，之后驱动不再往那里放。
 *
 * 一帧进哪个接收队列有两种规则（spec 的 Device operation in multiqueue mode），由驱动最后一条
 * MQ 类命令决定，两种都由 TAP 在帧到达时执行：
 *   自动  VQ_PAIRS_SET 和 HASH_CONFIG 之后。就是上面说的内核流表。
 *   RSS   rss=on 才提供 VIRTIO_NET_F_RSS。RSS_CONFIG 给出哈希的 key、间接表和没算哈希的帧去
 *         哪个队列，用 netdev_set_rss 交给 TAP 上的程序。挂着的 TAP 队列数取表里最大的队列号
 *         加 1，它可以小于驱动说的发送队列数：发送不要求队列挂着。
 * hash=on 提供 VIRTIO_NET_F_HASH_REPORT：网络头多出 8 字节，带上这一帧的哈希值和类型，guest 就
 * 不用自己算。TAP 没有这个字段，由本进程按同样的规则算出来，所以它不能和 vhost=on 一起用。
 *
 * 收发队列有三种处理方，后两种在本进程之外，经 virtio/net_handler.h 使唤：
 *   本进程（默认）  每对收发队列是一组（virtio/virtio.h 的“线程模型”），和同号的
 *                  TAP 队列在同一个事件循环上，持自己的锁收发。用户给了 iothreads=
 *                  时各对分到几个线程上，没有给时都在主循环上。控制队列的命令改的是
 *                  所有收发队列要看的状态，执行时整个设备停下，所以命令归还之后，
 *                  没有哪一对还按旧的设置收发。
 *   vhost-net      netdev 的 vhost=on。每对队列一个内核线程，在 DRIVER_OK 时交
 *                  出去、复位时收回（vhost/net.h）。控制队列始终留在本进程，
 *                  因为 vhost-net 只搬运帧，不认识命令。guest 看到的设备和上一种完全一样。
 *   vhost-user     netdev 的类型是 vhost-user。交给另一个进程，时机和 vhost-net 相同；提供
 *                  哪些 feature 随对方的能力变，见 vhost/user_net.h。
 * 下面“发送”“接收”“接收缓冲”三段只适用于本进程处理；交给 vhost-net 之后本设备
 * 看不到帧，控制命令改用别的办法达到同样的效果：
 *   对数    VQ_PAIRS_SET 减少时先停多出来的接收，再摘 TAP 队列，见 set_pairs。
 *   offload 减少时停下接收、排空 TAP 再恢复，见 set_guest_offloads。
 *   过滤    把 MAC 表设成 TAP 的过滤器，见 tap_filter。内核的精确匹配位置放不下
 *           时放行得更宽，规范的 Setting MAC Address Filtering 一节允许这样。
 *
 * 本进程和 vhost-net 用的后端是 net/netdev.h 的 TAP，带 virtio 网络头打开。校验和与 TSO 的元数据在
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
#include "net/rss_config.h"
#include "virtio/net_handler.h"
#include "virtio/virtio.h"

/* 第一对收发队列；没协商 MQ 时控制队列紧跟其后 */
#define VIRTIO_NET_RXQ          0
#define VIRTIO_NET_TXQ          1
#define VIRTIO_NET_CTRLQ        2

/* 收发对加一个控制队列要放进 transport 的队列表 */
#define VIRTIO_NET_MAX_PAIRS    ((VIRTIO_MAX_QUEUES - 1) / 2)

#define VIRTIO_NET_QUEUE_SIZE   256

/* 一次 handle_queue 最多发送的帧数，和后端一次读的帧数（NETDEV_RX_BATCH）
 * 取一样，收发两个方向一批的分量相当 */
#define VIRTIO_NET_TX_BATCH     64

/* 单播、组播各自的 MAC 表容量，和 QEMU 的 MAC_TABLE_ENTRIES 一样 */
#define VIRTIO_NET_MAC_TABLE    64

/* 配置空间只到 status，提供 MQ 时再加 max_virtqueue_pairs，提供 RSS 或 HASH_REPORT 时到
 * supported_hash_types（中间的 mtu、speed、duplex 依赖没有提供的 feature，驱动不会读）。
 * 不用 sizeof(struct virtio_net_config)，它随编译机的头文件版本增长 */
#define VIRTIO_NET_CONFIG_LEN    (offsetof(struct virtio_net_config, max_virtqueue_pairs))
#define VIRTIO_NET_CONFIG_LEN_MQ (offsetof(struct virtio_net_config, mtu))

#define VIRTIO_NET_CONFIG_LEN_RSS                                             \
    (offsetof(struct virtio_net_config, supported_hash_types) + sizeof(uint32_t))

/* 带扩展头的那三种（_EX）不提供：它们要从目的选项头里取家乡地址，只有移动 IPv6 用得到，Linux
 * 驱动也不接受 */
#define VIRTIO_NET_HASH_TYPES                                                 \
    (VIRTIO_NET_RSS_HASH_TYPE_IPv4 | VIRTIO_NET_RSS_HASH_TYPE_TCPv4 |         \
     VIRTIO_NET_RSS_HASH_TYPE_UDPv4 | VIRTIO_NET_RSS_HASH_TYPE_IPv6 |         \
     VIRTIO_NET_RSS_HASH_TYPE_TCPv6 | VIRTIO_NET_RSS_HASH_TYPE_UDPv6)

#define VIRTIO_NET_DEFAULT_MAC  "52:54:00:12:34:57"

/* guest 能接受的 offload，也就是 CTRL_GUEST_OFFLOADS 能开关的位 */
#define VIRTIO_NET_GUEST_OFFLOADS                                             \
    ((1ULL << VIRTIO_NET_F_GUEST_CSUM) | (1ULL << VIRTIO_NET_F_GUEST_TSO4) |  \
     (1ULL << VIRTIO_NET_F_GUEST_TSO6))

/* 交给 guest 的网络头，没协商 HASH_REPORT 时只有前 12 字节。没用头文件里的 struct
 * virtio_net_hdr_v1_hash，它的成员在不同版本里不一样 */
struct virtio_net_rx_hdr {
    struct virtio_net_hdr_v1 h;
    uint32_t                 hash_value;    /* 以下是小端 */
    uint16_t                 hash_report;
    uint16_t                 padding;
};

struct virtio_net_filter {
    bool    promisc, allmulti;
    bool    uni_overflow, multi_overflow;   /* 表装不下：这一类全部接收 */
    unsigned n_uni, n_multi;
    uint8_t uni[VIRTIO_NET_MAC_TABLE][6];
    uint8_t multi[VIRTIO_NET_MAC_TABLE][6];
};

/* 处理一对收发队列用的内存。不同的对可以同时在几个线程上收发，所以每对一份。数组的容量是
 * Queue Size，合法的 chain 不会因为段数被拒绝 */
struct virtio_net_pair {
    /* 接收队列有 push 了还没发布的 buffer，复位清零 */
    bool          rx_pushed;
    uint64_t      rx_csum_fixed;    /* guest 不接受部分校验和、由设备补算的帧数 */
    uint64_t      tx_dropped;       /* 网络头要求了没有协商的 offload、丢掉的帧数 */
    struct vq_seg seg[VIRTIO_NET_QUEUE_SIZE];
    struct iovec  iov[VIRTIO_NET_QUEUE_SIZE + 1];
    /* 接收一帧用到的各个 buffer，push 之前先记下来；num_buffers 在第一个
     * buffer 里的两个字节，帧放完才知道它的值 */
    struct vq_ref rx_ref[VIRTIO_NET_QUEUE_SIZE];
    uint32_t      rx_len[VIRTIO_NET_QUEUE_SIZE];
    uint8_t      *rx_nbuf[2];
    /* guest 不接受部分校验和时，帧拷到这里补算 */
    uint8_t       fixbuf[NETDEV_RX_BUF - NETDEV_VNET_HDR_LEN];
};

struct virtio_net {
    struct virtio_dev        vd;
    struct netdev           *net;
    struct virtio_net_handler *handler;     /* NULL 时收发由本进程处理 */
    struct virtio_net_config cfg;
    uint8_t                  perm_mac[6];   /* mac= 的值，复位时恢复 */

    unsigned                 max_pairs;     /* netdev 的队列数 */

    /* 协商结果和控制队列设置的状态，复位清零。收发时都要看，所以只在设备停下时改 */
    bool                     mrg_rxbuf;
    bool                     mq;                /* 协商了 MQ 或 RSS，所有的对都可用 */
    bool                     hash_report;       /* 协商了 HASH_REPORT */
    unsigned                 hdr_len;           /* 网络头的长度，两个方向一样 */
    unsigned                 pairs;             /* virtqueue_pairs，复位后 1 */
    uint64_t                 guest_offloads;    /* VIRTIO_NET_GUEST_OFFLOADS 的子集 */
    struct virtio_net_filter filter;
    /* 最近一次 RSS_CONFIG 或 HASH_CONFIG 的内容。rss_on 时 TAP 正按它分流；不分流时其中的
     * key 和 hash_types 仍用来算报告给 guest 的哈希。rss_new 是正在解析的命令 */
    bool                     rss_on;
    struct rss_config        rss, rss_new;

    struct virtio_net_pair   pair[VIRTIO_NET_MAX_PAIRS];
    /* 控制队列的 chain */
    struct vq_seg            ctrl_seg[VIRTIO_NET_QUEUE_SIZE];
    struct iovec             ctrl_iov[VIRTIO_NET_QUEUE_SIZE];
};

/* 填好 n->vd，之后交给某个 transport 挂载。n 已清零，收发对数取 net 的队列数，
 * 调用方保证不超过 VIRTIO_NET_MAX_PAIRS */
void virtio_net_init(struct virtio_net *n, const char *name, struct netdev *net,
                     const uint8_t mac[6]);

/* 在 virtio_net_init 之后调用：提供 RSS（steer）和 HASH_REPORT（report） */
void virtio_net_offer_rss(struct virtio_net *n, bool steer, bool report);

/* netdev 的前端回调，在第 qi 对的 I/O 线程上调用，自己拿这一对的锁。qi 是 TAP 队列号，也就是
 * 收发对的编号。放在这里给单元测试直接调 */
enum netdev_rx_result virtio_net_receive(void *opaque, unsigned qi,
                                         const uint8_t *frame, size_t len);
void virtio_net_rx_batch_end(void *opaque, unsigned qi);
void virtio_net_tx_ready(void *opaque, unsigned qi);

/* netdev 关闭时的回调（struct netdev_frontend 的 close） */
void virtio_net_backend_close(void *opaque);

/* 配置空间里的链路状态变成断开，直到进程结束。持 io_lock */
void virtio_net_link_down(struct virtio_net *n);

extern const struct vmm_device_type virtio_net_pci_device_type;
extern const struct vmm_device_type virtio_net_mmio_device_type;

#endif /* VMM_VIRTIO_NET_H */
