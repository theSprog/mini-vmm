/* include/net/netdev.h — 网络后端（--netdev）与网卡前端之间的接口
 *
 * 分层：网卡模型（e1000、virtio-net）是前端，只和 guest 的寄存器、描述符环
 * 打交道；后端负责把以太网帧送进、送出 host。前端不碰后端
 * fd，后端不认识任何寄存器，两者之间只有三个动作，都带队列号 qi：
 *
 *   TX  前端调用 netdev_send()，一次一整帧，可以是多段 iovec；发完一批之后调用一次
 *       netdev_send_end()，后端可以攒到这时才一起发出去
 *   RX  后端在这个队列的 I/O 线程上调用前端注册的 receive()，一次一整帧；从同一个
 *       队列读完一批之后再调一次 rx_batch_end()，前端可以把这一批的完成
 *       一次发布、一次通知
 *   流控 前端某个队列没有空闲 RX 缓冲时 receive() 返回 NETDEV_RX_FULL；后端
 *       留住这一帧、停止读这个队列，直到前端调用 netdev_rx_resume()（guest
 *       补充了缓冲，例如 e1000 的 RDT 写）。反方向上，后端收不下时 netdev_send() 返回
 *       NETDEV_TX_FULL，帧还是前端的，它停止发送，直到后端调用 tx_ready()；前端没有
 *       登记 tx_ready 时这一帧就丢了。各队列互不影响
 *
 * 多队列（queues=N）：TAP 以 IFF_MULTI_QUEUE 打开 N 次，每个 fd 是一个队列。
 * 收包时由 host 内核挑队列（drivers/net/tun.c tun_automq_select_queue）：
 * 一条流从某个 fd 发出过，它的回包就进同一个 fd（流表按对称哈希记录）；
 * 没有记录的流按哈希散到各个队列。所以前端只要让 TAP 队列 k 和自己的第 k
 * 对收发队列一一对应，“同一条流的收发落在同号的一对上”就由内核保证了。
 * 前端用 netdev_set_queues 决定用前几个队列，其余的从 TAP 上摘下
 * （TUNSETQUEUE IFF_DETACH_QUEUE），内核不再往那里送帧。
 *
 * RSS：前端也可以自己规定每条流进哪个队列（netdev_set_rss）。规则由挂在 TAP 上的一段 eBPF
 * 程序执行，这时内核不再记流表。装载程序要 CAP_BPF，没有时由 rss-fds=PROG:MAP 给出别的进程
 * 装好的，见 net/rss_steer.h。
 *
 * 帧不经过本进程的后端（netdev_is_outside）有两种，这时上面三个动作都不发生，也没有逐帧的计数，
 * 只有登记时声明 outside 的前端能用。
 *
 * vhost=on：收发由内核的 vhost-net 直接在 TAP 队列和 guest 的 virtqueue 之间
 * 进行，前端把队列 fd 交给它（vhost/net.h）。挂几个队列、offload、
 * 接收过滤仍由前端经本接口设在 TAP 上。
 *
 * vhost-user：收发由另一个进程直接在 guest 的 virtqueue 上进行（vhost/user_net.h），host 上没有
 * 对应的接口，也就没有 fd。本接口只记下连接它的路径和队列数，设置队列数和 offload 都没有动作：
 * 对方从 feature 协商和环的启停得知。
 *
 * 生命周期分两个阶段，和 --device 一致（见 devices/device.h）：
 *   解析阶段  netdev_parse 检查参数，只分配对象，不打开任何 fd；所有
 *            --device、--netdev 都解析完之后，netdev_link 把每个前端的
 *            netdev= 引用解析成对象，并检查一一对应
 *   启动阶段  前端 attach 时 netdev_set_frontend 登记回调；然后
 *            netdev_open 打开 TAP、注册到 I/O 线程（必须在 evl_start 前）
 * 对象不释放，理由同 --device：注册进 I/O 线程之后一直被引用到进程退出。
 *
 * 帧格式：不带 FCS、不带 TAP 的 packet information 头（IFF_NO_PI）。前端
 * 在登记时选择要不要 virtio 网络头：
 *   不要  收发的都是线上的普通以太网帧，校验和与 TSO 分段由前端在设备模型
 *        里完成。全模拟网卡（e1000）的 offload 语义属于那块硬件，只能这样。
 *   要    TAP 以 IFF_VNET_HDR 打开，每帧前面是 12 字节的 struct
 *        virtio_net_hdr_v1（TUNSETVNETHDRSZ），校验和与分段的元数据原样在
 *        guest 和 host 内核之间传递，由 host 内核完成。TAP 交给前端的帧可以
 *        带 GSO（大于 MTU）或只有部分校验和，前提是前端用
 *        netdev_set_offload 打开了对应的 TUN_F_*；没打开的，内核在交给 TAP
 *        之前用软件完成。前端发给 TAP 的帧不受这个设置限制。
 */
#ifndef NET_NETDEV_H
#define NET_NETDEV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <limits.h>
#include <pthread.h>
#include <net/if.h>
#include <sys/uio.h>

#include "backend.h"
#include "net/link_sim.h"
#include "net/pcap.h"
#include "net/rss_steer.h"
#include "net/user_forward.h"

struct event_loop;
struct link_relay;
struct vmm_device;
struct netdev_ops;
struct netdev_user;

/* virtio 网络头的长度：VIRTIO_F_VERSION_1 之后 num_buffers 总是存在 */
#define NETDEV_VNET_HDR_LEN  12

/* 一次 read() 的缓冲大小，按 TAP 能交出的最长帧取。不带 GSO 的帧受 TAP 的
 * MTU 限制，上限是 65535 减以太网头（drivers/net/tun.c tun_net_init 的
 * max_mtu）；GSO 帧受 IP 包总长 65535 限制。两种都再加以太网头和可能插回的
 * 4 字节 VLAN tag（tun_put_user），较长的是 GSO 帧的 65553，再加网络头。
 * tun_put_user 在缓冲不够时截断拷贝、但仍返回整帧长度，所以 read() 返回
 * 值大于缓冲就是截断，按错误丢弃。 */
#define NETDEV_RX_BUF     (NETDEV_VNET_HDR_LEN + 65535 + 14 + 4)

/* 一次回调里最多读多少帧。到达上限就返回事件循环，让同一批里别的 fd
 * 也有机会被处理；水平触发保证剩下的帧下一轮还会报上来。 */
#define NETDEV_RX_BATCH   64

/* queues= 的上限。每个队列占两个 fd 和一块 NETDEV_RX_BUF 的接收缓冲，上限
 * 挡住写错的大数；前端能用几个队列由前端自己检查 */
#define NETDEV_MAX_QUEUES 16

/* 命令行里 hostfwd= 最多几个，运行中再加的不受它限制 */
#define NETDEV_MAX_FORWARDS 16

enum netdev_rx_result {
    NETDEV_RX_DONE    = 0,  /* 帧交给了 guest */
    NETDEV_RX_FULL    = 1,  /* 前端没有空闲缓冲，帧原样保留，稍后重试 */
    NETDEV_RX_DROPPED = 2,  /* 前端按自己的规则丢弃：目的地址过滤、长度、
                               网卡没在工作。不重试 */
};

/* netdev_send 的返回值之一：后端现在收不下，帧没有发出去，之后会调用 tx_ready */
#define NETDEV_TX_FULL  1

/* 前端登记的回调，在队列 qi 的 I/O 线程上调用，不同的队列可以同时进来；qi 是帧从哪个
 * TAP 队列读出来的 */
struct netdev_frontend {
    /* 一帧到达。frame 只在调用期间有效；vnet_hdr 时以网络头开头，len 含网络头 */
    enum netdev_rx_result (*receive)(void *opaque, unsigned qi,
                                     const uint8_t *frame, size_t len);
    /* 可选。队列 qi 上次调用之后至少交付过一帧（NETDEV_RX_DONE），而后端
     * 这一轮不再从它交付时调用：读满一批、TAP 队列读空、或者前端返回
     * NETDEV_RX_FULL 之后。前端在 receive 里只把帧放进 guest 的缓冲，到这里
     * 才让 guest 看到，一批帧只需一次发布和一次中断；返回 FULL 之后的这次
     * 调用让 guest 看到已经交付的帧，它才会去补充缓冲 */
    void (*rx_batch_end)(void *opaque, unsigned qi);
    /* 可选。netdev_send 从队列 qi 返回过 NETDEV_TX_FULL，现在又收得下了 */
    void (*tx_ready)(void *opaque, unsigned qi);
    /* 可选。netdev_close 关闭队列 fd 之前调用，I/O 线程已经停止。前端在这里
     * 停掉别的使用者（vhost-net） */
    void (*close)(void *opaque);
    bool outside;       /* 前端会把自己的 virtqueue 交给本进程之外的处理方 */
    bool vnet_hdr;      /* 帧前面带 NETDEV_VNET_HDR_LEN 字节的 virtio 网络头 */
};

/* 一个队列的计数。RX 只由这个队列的 I/O 线程更新，TX 在 netdev_send 里更新，前端发送时
 * 持着这个队列的锁，所以每个数同时只有一个线程写。读者只在 VM 停下后读，不需要原子。
 * GSO 计数只在 vnet_hdr 时有意义：网络头里 gso_type 不是 NONE 的帧，也就是
 * 大于 MTU、由 host 内核或 guest 负责分段的帧 */
struct netdev_stats {
    uint64_t rx_frames, rx_bytes;   /* 交给前端并被接受（NETDEV_RX_DONE） */
    uint64_t rx_dropped;            /* 前端丢弃（NETDEV_RX_DROPPED） */
    uint64_t rx_errors;             /* read() 出错或帧被截断 */
    uint64_t rx_pauses;             /* 因前端缓冲用尽而暂停读 fd 的次数 */
    uint64_t tx_frames, tx_bytes;
    uint64_t tx_errors;             /* writev() 失败或写不全，帧丢失 */
    uint64_t tx_pauses;             /* 返回 NETDEV_TX_FULL 的次数 */
    uint64_t rx_gso, tx_gso;
};

struct netdev;

/* TAP 的一个队列 */
struct netdev_queue {
    struct netdev *nd;
    unsigned    index;
    struct event_loop *loop;        /* 读这个队列的线程 */
    int         fd;                 /* TAP，O_NONBLOCK；未打开时为 -1 */
    int         wake_fd;            /* eventfd，netdev_rx_resume 用它唤醒 I/O 线程 */
    bool        rx_unflushed;       /* 上次 rx_batch_end 之后交付过帧；只有
                                       I/O 线程访问 */

    /* RX 流控，见 netdev.c 里 rx_pause 的注释 */
    bool        rx_blocked;         /* 原子访问：I/O 线程置位，任意线程清零 */
    size_t      pending_len;        /* >0 表示 frame 指着的一帧还没被前端接受；
                                       只有 I/O 线程访问 */

    /* 事件循环关心 fd 的哪些事件。收由 I/O 线程开关，发由发送的线程打开，所以要一把锁 */
    pthread_mutex_t events_lock;
    uint32_t    events;

    struct netdev_stats stats;
    const uint8_t *frame;           /* 指向 rxbuf，或者后端自己的内存 */
    uint8_t     rxbuf[NETDEV_RX_BUF];
};

struct netdev {
    BACKEND_HDR;                    /* id、arg、user，见 backend.h */
    const struct netdev_ops *ops;

    struct netdev_frontend fe;
    void       *opaque;

    unsigned    nr_queues;          /* queues=，至少 1 */
    bool        vhost;              /* vhost=on */
    char        pcap_path[PATH_MAX];  /* pcap=，没给时是空串 */
    struct pcap pcap;
    bool        has_link;           /* 给出了线路的属性，网卡和后端之间要接一条坏线路 */
    struct link_params link;
    struct link_relay *relay;       /* 打开着、并且 has_link 时 */
    /* 挂在 TAP 上的是前 nr_attached 个队列，其余摘下。由 netdev_set_queues
     * 改变，调用者之间自己串行 */
    unsigned    nr_attached;

    struct {                        /* 类型是 tap 时 */
        char    ifname[IFNAMSIZ];
        int     rss_fds[2];         /* rss-fds= 给的程序和 map，没给时是 -1 */
        struct rss_steer steer;     /* netdev_rss_open 之后可用 */
        bool    steering;           /* 程序挂在 TAP 上 */
    } tap;

    struct {                        /* 类型是 user 时 */
        char    congestion[16];     /* congestion=，没给时是空串 */
        char    trace_path[PATH_MAX];   /* tcp-trace=，没给时是空串 */
        bool    host_loopback;      /* host-loopback= */
        int     nr_forwards;        /* hostfwd= 可以给好几个 */
        struct user_forward_rule forwards[NETDEV_MAX_FORWARDS];
    } user_opts;
    struct netdev_user *user_stack; /* 类型是 user、并且打开着时 */
    void       *priv;               /* 类型自己的选项和状态，见 netdev_ops 的 priv_size */

    struct netdev_queue q[];        /* nr_queues 个 */
};

/* --netdev 的参数值，如 "tap,id=n0,ifname=tap0,queues=4,vhost=on"。对象用 free() 释放
 * （只在出错和测试里需要）。失败时已打印原因 */
int  netdev_parse(const char *arg, struct netdev **out);

/* --netdev help 的输出 */
void netdev_list_types(FILE *f);

/* 所有参数解析完之后调用一次：把每个设备的 netdev= 解析成对象，要求
 * 引用的 id 存在、每个 netdev 恰好被一个设备引用。nets 里 id 重复也在
 * 这里报。失败时已打印原因。 */
int  netdev_link(struct vmm_device *devs, int nr_devs,
                 struct netdev *const *nets, int nr_nets);

/* 帧在 guest 的 virtqueue 和本进程之外的处理方之间直接来往 */
bool netdev_is_outside(const struct netdev *nd);

/* 类型是 vhost-user 时，后端的 socket */
const char *netdev_vhost_user_path(const struct netdev *nd);

/* 前端 attach 时调用，netdev_open 之前。fe 被复制 */
void netdev_set_frontend(struct netdev *nd, const struct netdev_frontend *fe,
                         void *opaque);

/* 队列依次分给 loops 里的 nr 个事件循环，第 i 个归第 i % nr 个。netdev_open 之前调用，没
 * 调用过或者 nr 为 0 时都用 netdev_open 的 loop */
void netdev_set_loops(struct netdev *nd, struct event_loop *const *loops, unsigned nr);

/* 各队列的计数之和，VM 停下之后调用 */
struct netdev_stats netdev_total(const struct netdev *nd);

/* 打开 TAP 的每个队列，把它们和各自唤醒用的 eventfd 注册到事件循环（vhost=on 时
 * 不注册，读 TAP 的只有 vhost-net）。必须在
 * evl_start 之前、前端登记之后调用。打开之后挂着的是 netdev_set_queues 定下的
 * 前几个队列（没调用过就是全部）。失败时已打印原因，包括怎样预先建好 TAP
 * 的提示。 */
int  netdev_open(struct netdev *nd, struct event_loop *loop);

/* 让前 n 个队列挂在 TAP 上，其余摘下。1 <= n <= nr_queues。netdev_open 之前
 * 调用只记下 n，打开时生效。任意线程；摘下的队列 fd 仍留在事件循环里：
 * 内核不再往它送帧、并清空它已有的帧（__tun_detach），poll 不再报可读，
 * 所以不需要 I/O 线程配合。摘下或挂上失败时已打印原因，返回 VMM_ERR_SYS，
 * nr_attached 停在失败之前的位置 */
int  netdev_set_queues(struct netdev *nd, unsigned n);

/* 从队列 qi 发送一帧，任意线程。发到摘下的队列也照常发出（tun_get_user
 * 不检查），只是内核不为它记流表。帧丢失时返回 VMM_ERR_SYS 并计入
 * tx_errors；以太网本来就允许丢帧，调用方通常只需要继续处理下一帧。登记了 tx_ready 的前端还
 * 可能得到 NETDEV_TX_FULL。 */
int  netdev_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt);

/* 前端在队列 qi 上发完了一批，包括停在 NETDEV_TX_FULL 的时候。不调用的话，最后几帧可能一直留在
 * 后端里 */
void netdev_send_end(struct netdev *nd, unsigned qi);

/* 帧能不能带着没做完的校验和与分段来往。不能时，前端不能让 guest 发出这样的帧 */
bool netdev_has_offload(const struct netdev *nd);

/* 设置 TAP 可以交给前端的 offload（TUN_F_* 的组合，TUNSETOFFLOAD），作用于
 * 整个接口而不是某个队列。只在 vnet_hdr 时可用，任意线程。内核要求 TSO 以
 * TUN_F_CSUM 为前提，不满足时返回 VMM_ERR_INVAL。失败时已打印原因，TAP
 * 保持原来的设置 */
int  netdev_set_offload(struct netdev *nd, unsigned tun_flags);

/* 前端给队列 qi 补充了 RX 缓冲之后调用，任意线程。后端没有暂停时几乎没有
 * 开销（一次原子交换），所以前端每次补充缓冲都可以调用。 */
void netdev_rx_resume(struct netdev *nd, unsigned qi);

/* 关闭 fd。调用前 I/O 线程必须已经停止（evl_stop） */
void netdev_close(struct netdev *nd);

/* ------------------------------------------------------------------ */
/* 只有 TAP 支持，前端用到它们的条件（vhost=on、多个队列）别的后端都不满足 */
/* ------------------------------------------------------------------ */

/* 准备好 RSS 用的 eBPF 程序。前端要用 netdev_set_rss 时在 attach 时调用一次。失败时已打印原因
 * 和处理建议 */
int  netdev_rss_open(struct netdev *nd);

/* 按规则 c 给每一帧挑队列，c 为 NULL 时恢复内核自己的分流。规则里的队列都要小于
 * nr_attached：内核对程序的结果取余，超出的会进别的队列。调用者之间自己串行。已经排在队列里
 * 的帧不受影响。失败时已打印原因，分流保持原样 */
int  netdev_set_rss(struct netdev *nd, const struct rss_config *c);

/* 让 TAP 丢掉目的地址不在 addrs（n 个）里的帧；allmulti 时组播全部放行。
 * 广播也要列出来才放行。n 为 0 时不过滤。内核只有 8 个精确匹配的位置，多出来的
 * 组播地址按哈希放行，多出来的单播地址使过滤整个失效，所以结果只会更宽。作用于
 * 整个接口，已经排在队列里的帧不受影响。只在 vhost=on 时需要：别的情况下前端
 * 自己逐帧过滤。失败时已打印原因 */
int  netdev_set_rx_filter(struct netdev *nd, bool allmulti, const uint8_t (*addrs)[6],
                          unsigned n);

/* 丢掉此刻排在各个 TAP 队列里的帧，之后才到的帧可能也丢几个。只在 vhost=on 且
 * 没有别人在读 TAP 时调用。失败时已打印原因 */
int  netdev_rx_drain(struct netdev *nd);

#endif /* NET_NETDEV_H */
