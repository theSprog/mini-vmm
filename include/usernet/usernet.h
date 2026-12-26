/* include/usernet/usernet.h — 用户态网络协议栈：guest 网线另一端的虚拟网关
 *
 * guest 看到的是一个只有两台主机的以太网：它自己，和这个协议栈扮演的网关。两者之间没有内核的
 * 参与，guest 发出的每一帧都由这里解析，guest 收到的每一帧都由这里生成。地址沿用 QEMU 的
 * user 网络，为它写的 guest 配置可以直接用：
 *
 *   10.0.2.0/24     这个网络
 *   10.0.2.2        网关，也是 DHCP 服务器。MAC 是 52:55:0a:00:02:02（后四个字节就是 IP 地址）
 *   10.0.2.3        DNS 服务器，和网关是同一台主机，所以 MAC 也相同
 *   10.0.2.15 起    由 DHCP 分给 guest
 *
 * 同一根网线上还有 IPv6，地址和上面的一一对应：
 *
 *   fd6d:766d:6d00::/64      这个网络。guest 从路由通告里得到这一段，自己决定后一半
 *   fd6d:766d:6d00::2        网关，在链路本地是 fe80::2
 *   fd6d:766d:6d00::3        DNS 服务器
 *
 * 发往别处的 UDP 和 ping 由网关转发，像家里的路由器那样做地址转换：guest 的每个（地址，端口）
 * 对应一条流，每条流占用 host 的一个 socket，外面的主机看到的是 host 自己在通信。TCP 连接在协议栈
 * 里终结：guest 和它之间是一条连接，host 的一个流 socket 和外面的主机之间是另一条，中间只传字节，
 * 所以丢包、窗口这些事两段各管各的。两个地址有特别的含义：发给网关而它自己不处理的，送到 host 的
 * 环回地址（可以关掉）；发给虚拟 DNS 服务器的查询，送到 host 正在用的 DNS 服务器。
 *
 * 两种 IP 之间不互相转换：guest 用 IPv6 联系外面，host 就要有 IPv6。没有的话 guest 马上得到“没有路由”
 * 的错误，它的程序就会去试 IPv4 的地址。
 *
 * 反过来，外面的主机看不到 guest，只能由调用者在 host 上开一个端口，把来的东西转进来。guest 看到的
 * 是对方在直接联系它；对方的地址在这个网络里说不通时（例如 host 自己的 127.0.0.1），看到的是网关。
 *
 * 协议栈是纯粹的计算：输入一帧或者外面来的内容，经回调输出，不碰 fd、不看时钟、不开线程。
 * 时间和 socket 都由调用者提供（struct usernet_ops），所以单元测试和 fuzz 直接喂字节就行，超时
 * 不必真的等，“host 报告不可达”这样的事也能随意制造。
 *
 * 一个实例的所有函数都在同一个线程上调用，里面没有锁。输入的内容完全由 guest 决定，任何字节都
 * 不能让它越界；不合规矩的帧在认出问题的那一层丢掉，记进那一层的计数。
 */
#ifndef USERNET_USERNET_H
#define USERNET_USERNET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <linux/if_ether.h>

/* 线上的帧最长这么多字节，不含 FCS：1500 字节的 MTU 加以太网头 */
#define USERNET_FRAME_MAX   ETH_FRAME_LEN
/* 还没有切成段的帧最长这么多：IP 首部里的长度字段只有 16 位 */
#define USERNET_LARGE_MAX   (ETH_HLEN + UINT16_MAX)

/* 一条 TCP 连接的每个方向最多有这么多字节在路上。只要放得下几个大段，两边就不用每发一帧都停下来等对方。
 * 发送者会一口气发满，所以调用者的网线每个方向都要装得下这么多，否则就整帧地丢，丢一个大段就是几十个小段；
 * 这也是它不再大一些的原因 */
#define USERNET_WINDOW      (256u * 1024)

/* usernet_input 要求帧的起始地址除以 4 余 2。以太网头有 14 个字节，这样排在它后面的 IP 首部
 * 正好对齐到 4，里面的 32 位字段可以直接读 */
#define USERNET_FRAME_ALIGN 2

/* 每个计数的名字是“层.事件”。标着 DROP 的是一个包被丢弃的原因，EVENT 是正常的事件 */
#define USERNET_COUNTERS(X)                                                             \
    X(EVENT, ETH_RX,              "eth.rx")     /* 收到的帧，好坏都算 */                \
    X(EVENT, ETH_TX,              "eth.tx")     /* 生成的帧 */                          \
    X(DROP,  ETH_TX_REFUSED,      "eth.tx_refused") /* 对方收不下。TCP 会再发，别的丢了 */ \
    X(DROP,  ETH_BAD_LENGTH,      "eth.bad_length") /* 短于以太网头，或长于 MTU 允许的 */ \
    X(DROP,  ETH_BAD_SOURCE,      "eth.bad_source") /* 源地址是组播或广播 */            \
    X(DROP,  ETH_NOT_FOR_US,      "eth.not_for_us")                                     \
    X(DROP,  ETH_UNKNOWN_TYPE,    "eth.unknown_type")                                   \
    X(EVENT, ARP_RX,              "arp.rx")     /* 合格的 ARP 包 */                     \
    X(DROP,  ARP_BAD_PACKET,      "arp.bad_packet") /* 太短，或不是以太网上的 IPv4 */   \
    X(DROP,  ARP_BAD_SENDER,      "arp.bad_sender") /* 发送者的地址不可能是一台主机的 */ \
    X(DROP,  ARP_CONFLICT,        "arp.conflict") /* 有人声称这台主机的 IP 是它的 */    \
    X(EVENT, NDP_RX,              "ndp.rx")     /* 合格的邻居发现消息 */                \
    X(EVENT, NDP_ADVERTISED,      "ndp.advertised") /* 发出的路由通告 */                \
    X(DROP,  NDP_BAD_MESSAGE,     "ndp.bad_message") /* 不合格，或者不是从这根网线来的 */ \
    X(DROP,  NDP_CONFLICT,        "ndp.conflict") /* 有人声称这台主机的地址是它的 */    \
    X(DROP,  NEIGH_UNRESOLVED,    "neigh.unresolved") /* 等地址时被更新的包顶掉的包 */  \
    X(EVENT, IPV4_RX,             "ipv4.rx")    /* 合格的、完整的包 */                  \
    X(DROP,  IPV4_BAD_VERSION,    "ipv4.bad_version")                                   \
    X(DROP,  IPV4_BAD_HEADER_LEN, "ipv4.bad_header_len")                                \
    X(DROP,  IPV4_BAD_LENGTH,     "ipv4.bad_length") /* 总长度和收到的字节数矛盾 */     \
    X(DROP,  IPV4_BAD_CHECKSUM,   "ipv4.bad_checksum")                                  \
    X(EVENT, IPV6_RX,             "ipv6.rx")    /* 合格的、完整的包 */                  \
    X(DROP,  IPV6_BAD_VERSION,    "ipv6.bad_version")                                   \
    X(DROP,  IPV6_BAD_LENGTH,     "ipv6.bad_length") /* 长度和收到的字节数矛盾 */       \
    X(DROP,  IPV6_MAPPED,         "ipv6.mapped") /* 地址是写成 IPv6 样子的 IPv4 地址 */ \
    X(DROP,  IPV6_BAD_EXTENSION,  "ipv6.bad_extension") /* 扩展首部不对，或不能照办 */  \
    X(DROP,  IP_BAD_SOURCE,       "ip.bad_source") /* 不是这个网络里别的主机 */         \
    X(DROP,  IP_NOT_FOR_US,       "ip.not_for_us") /* 不该由网关转发的地址 */           \
    X(DROP,  IP_LINK_GROUP,       "ip.link_group") /* 装在广播或组播帧里的单播包 */     \
    X(DROP,  IP_TTL_EXPIRED,      "ip.ttl_expired")                                     \
    X(DROP,  IP_UNKNOWN_PROTO,    "ip.unknown_protocol")                                \
    X(EVENT, FRAG_RX,             "frag.rx")    /* 合格的分片 */                        \
    X(EVENT, FRAG_REASSEMBLED,    "frag.reassembled")                                   \
    X(EVENT, FRAG_TX,             "frag.tx")    /* 生成的分片 */                        \
    X(DROP,  FRAG_BAD,            "frag.bad")   /* 长度不可能，或和别的片矛盾 */        \
    X(DROP,  FRAG_TIMEOUT,        "frag.timeout") /* 没有在时限内到齐 */                \
    X(DROP,  FRAG_EVICTED,        "frag.evicted") /* 同时重组的包太多，最早的让位 */    \
    X(EVENT, ICMP_ECHO,           "icmp.echo")  /* 回答了的 ping */                     \
    X(EVENT, ICMP_ERROR_TX,       "icmp.error_tx") /* 发给 guest 的差错消息 */          \
    X(DROP,  ICMP_BAD_LENGTH,     "icmp.bad_length")                                    \
    X(DROP,  ICMP_BAD_CHECKSUM,   "icmp.bad_checksum")                                  \
    X(DROP,  ICMP_BROADCAST,      "icmp.broadcast") /* 广播 ping，不回答 */             \
    X(DROP,  ICMP_UNKNOWN_TYPE,   "icmp.unknown_type")                                  \
    X(EVENT, UDP_RX,              "udp.rx")     /* 合格的 UDP 包 */                     \
    X(DROP,  UDP_BAD_LENGTH,      "udp.bad_length")                                     \
    X(DROP,  UDP_BAD_CHECKSUM,    "udp.bad_checksum")                                   \
    X(DROP,  UDP_NO_LISTENER,     "udp.no_listener") /* 端口上没有服务 */               \
    X(EVENT, TCP_RX,              "tcp.rx")     /* 合格的段 */                          \
    X(EVENT, TCP_TX,              "tcp.tx")     /* 生成的段 */                          \
    X(DROP,  TCP_BAD_HEADER,      "tcp.bad_header") /* 首部的长度不可能 */              \
    X(DROP,  TCP_BAD_CHECKSUM,    "tcp.bad_checksum")                                   \
    X(DROP,  TCP_BROADCAST,       "tcp.broadcast")                                      \
    X(DROP,  TCP_NO_CONNECTION,   "tcp.no_connection") /* 不属于任何连接，回 RST */     \
    X(DROP,  TCP_TABLE_FULL,      "tcp.table_full")                                     \
    X(DROP,  TCP_UNACCEPTABLE,    "tcp.unacceptable") /* 序号或确认号在窗口之外 */      \
    X(EVENT, TCP_EARLY,           "tcp.early")  /* 前面缺了一段，先留着 */              \
    X(DROP,  TCP_OUT_OF_ORDER,    "tcp.out_of_order") /* 同上，但是缺口太多，留不下 */  \
    X(EVENT, TCP_RETRANSMITTED,   "tcp.retransmitted") /* 重传的段 */                   \
    X(EVENT, TCP_RECOVERY,        "tcp.recovery") /* 从 SACK 或重复的 ACK 发现丢了段 */ \
    X(EVENT, TCP_RTO,             "tcp.rto")    /* 等确认超时 */                        \
    X(EVENT, TCP_PROBE,           "tcp.probe")  /* 窗口关着，主动去问 */                \
    X(EVENT, TCP_OPENED,          "tcp.opened") /* guest 要连接外面 */                  \
    X(EVENT, TCP_ACCEPTED,        "tcp.accepted") /* 外面要连接 guest */                \
    X(EVENT, TCP_CONNECT_FAILED,  "tcp.connect_failed") /* host 连不上 */               \
    X(EVENT, TCP_CONNECTED,       "tcp.connected") /* 和 guest 握手完成 */              \
    X(EVENT, TCP_RST_RX,          "tcp.rst_rx") /* guest 断开了连接 */                  \
    X(EVENT, TCP_ABORTED,         "tcp.aborted") /* 没有走完四次挥手就结束，原因都算 */ \
    X(EVENT, TCP_EXPIRED,         "tcp.expired") /* 太久没有动静 */                     \
    X(EVENT, TCP_CLOSED,          "tcp.closed") /* 释放了，前两种之和减它是还在的 */   \
    X(EVENT, FLOW_OPENED,         "flow.opened")                                        \
    X(EVENT, FLOW_ACCEPTED,       "flow.accepted") /* 由外面开始的 */                   \
    X(EVENT, FLOW_EXPIRED,        "flow.expired") /* 太久没有包经过 */                  \
    X(EVENT, FLOW_EVICTED,        "flow.evicted") /* 流太多，最久没用的让位 */          \
    X(EVENT, FLOW_TX,             "flow.tx")    /* 交给 host 发出去的数据报 */          \
    X(EVENT, FLOW_RX,             "flow.rx")    /* 从外面收到、转给 guest 的数据报 */   \
    X(EVENT, FLOW_ERROR,          "flow.error") /* 外面报告的差错，转给了 guest */      \
    X(DROP,  FLOW_NO_SOCKET,      "flow.no_socket") /* host 不给 socket */              \
    X(DROP,  FLOW_SEND_FAILED,    "flow.send_failed")                                   \
    X(DROP,  FLOW_BAD_SENDER,     "flow.bad_sender") /* 外面来的，地址在 guest 看来不成立 */ \
    X(DROP,  FLOW_BAD_DATA,       "flow.bad_data") /* 外面来的，不是要的那种消息 */     \
    X(EVENT, DHCP_RX,             "dhcp.rx")    /* 合格的、发给这个服务器的消息 */      \
    X(EVENT, DHCP_ACK,            "dhcp.ack")   /* 分出或延长了一个地址 */              \
    X(EVENT, DHCP_NAK,            "dhcp.nak")   /* 要的地址不是它的 */                  \
    X(DROP,  DHCP_BAD_MESSAGE,    "dhcp.bad_message")                                   \
    X(DROP,  DHCP_RELAYED,        "dhcp.relayed") /* 替别的网络里的客户端转来的 */      \
    X(DROP,  DHCP_OTHER_SERVER,   "dhcp.other_server")                                  \
    X(DROP,  DHCP_UNKNOWN_CLIENT, "dhcp.unknown_client") /* 要续一个没有记录的租约 */   \
    X(DROP,  DHCP_NO_ADDRESS,     "dhcp.no_address") /* 地址都分出去了 */

enum usernet_counter {
#define X(kind, sym, name) USERNET_##sym,
    USERNET_COUNTERS(X)
#undef X
    USERNET_NR_COUNTERS
};

/* 下面的地址都是 struct in6_addr，IPv4 的写成 ::ffff:a.b.c.d，见 usernet/addr.h */

/* DHCP 分出去的第一个地址，只有一个 guest 时就是它的。主机字节序 */
#define USERNET_FIRST_GUEST  0x0a00020fu        /* 10.0.2.15 */
/* addr 能不能是这个网络里一台主机的地址 */
bool usernet_is_guest(struct in6_addr addr);

struct usernet;
struct usernet_flow;            /* 协议栈的一条流 */
struct usernet_socket;          /* 替一条流和外面通信的 socket，由调用者定义 */
struct usernet_conn;            /* 协议栈的一条 TCP 连接 */
struct usernet_stream;          /* 替一条连接和外面通信的流 socket，由调用者定义 */

/* 一个数据报，地址和端口是外面那一端的，端口是主机字节序。协议是 ICMP 时 data 从 ICMP 首部开始，没有
 * 端口；协议是 UDP 时 data 不含首部 */
struct usernet_dgram {
    struct in6_addr addr;
    uint16_t    port;
    uint8_t     ttl;            /* 只在发送时有意义，至少是 1 */
    bool        dont_fragment;  /* 同上 */
    struct in6_addr local;      /* 用 host 的哪个地址收到的，回答也要从它发。没有地址表示随 host 选 */
    const void *data;
    size_t      len;
};

/* 外面传回来的一条 ICMP 差错消息，说的是一条流之前发出的某个数据报 */
struct usernet_error {
    uint8_t     type, code;     /* 是哪一种 ICMP，看 about.addr */
    uint32_t    info;           /* 首部里剩下的 4 个字节里的数：能通过的大小，或者出错的位置 */
    struct in6_addr reporter;   /* 谁报告的，路上的一台路由器或者目的主机 */
    struct usernet_dgram about; /* 出错的那个：发往哪里，以及内容的开头，可能一个字节也没有 */
};

/* 一条连接发送方向的状态，用来画出它随时间的变化。窗口和 pipe 的单位是字节 */
struct usernet_tcp_sample {
    const char *event;          /* 为什么有这一条："ack"、"recovery"（快速恢复）或 "timeout" */
    uint64_t    now_ms;
    uint16_t    guest_port;     /* 和下面两项一起说明是哪条连接 */
    struct in6_addr peer;
    uint16_t    peer_port;
    uint32_t    acked;          /* guest 一共确认了多少，算上 SYN */
    uint32_t    cwnd, ssthresh, pipe, snd_wnd;
    double      srtt_ms;
    unsigned    rto_ms;
};

/* 一帧里留给接收者做的事。网线是虚拟的：帧在两边的内存之间传递，不会出错，也没有长度的限制，所以给每个包
 * 算校验和、再由对方验算一遍，把数据切成 1500 字节的段、再由对方拼起来，都是白费工夫。发送者可以不做，写在
 * 这里；帧真的要上线路时，由那时的网卡或者内核补做。全是 0 表示没有这样的事。
 *
 * 各项和 virtio 网络头（struct virtio_net_hdr_v1）里的同名，单位是字节，位置从以太网头算起 */
struct usernet_offload {
    /* 不为 0：从 csum_start 到末尾的校验和还没有算。结果应该写在 csum_start + csum_offset，那里现在是
     * 伪首部的和 */
    uint16_t csum_start, csum_offset;
    /* 不为 0：里面有几个 TCP 段还没有切开，整帧可以比 MTU 长。前 hdr_len 个字节是首部，后面的数据每
     * gso_size 个字节是一段。这时校验和一定也没有算 */
    uint16_t gso_size, hdr_len;
};

/* 协议栈要调用者做的事。都在调用协议栈的函数期间被调用，不能在里面再调用协议栈 */
struct usernet_ops {
    /* 送出一帧，frame 和 todo 只在调用期间有效。返回 false 表示对方现在收不下，这一帧就丢了；等到又能收时
     * 调用一次 usernet_flush，TCP 会接着发 */
    bool (*output)(void *opaque, const uint8_t *frame, size_t len,
                   const struct usernet_offload *todo);
    /* 为 flow 开一个数据报 socket，发往 to 那种 IP 的地址，protocol 是 IPPROTO_UDP、IPPROTO_ICMP 或
     * IPPROTO_ICMPV6。之后这个 socket 上
     * 来的东西带着 flow 交给 usernet_flow_input 和 usernet_flow_error。开不了时返回 NULL */
    struct usernet_socket *(*open)(void *opaque, struct in6_addr to, int protocol,
                                   struct usernet_flow *flow);
    /* 发送一个数据报。返回 0，或者负的 errno；-EMSGSIZE 时在 *mtu 里给出能通过的大小 */
    int (*send)(struct usernet_socket *s, const struct usernet_dgram *d, uint32_t *mtu);
    /* 返回之后不会再有这条流的输入 */
    void (*close)(struct usernet_socket *s);

    /* 开始连接外面的一台主机，立即返回，结果之后用 usernet_conn_connected 报告。这时就能断定失败的
     * 返回 NULL，在 *err 里给出负的 errno */
    struct usernet_stream *(*connect)(void *opaque, struct in6_addr addr, uint16_t port,
                                      struct usernet_conn *c, int *err);
    /* 从连上的 socket 读、往里写，不阻塞。返回字节数，读到头是 0；现在不行是 -EAGAIN，之后又可以时
     * 用 usernet_conn_ready 通知；其他负的 errno 表示连接断了 */
    ssize_t (*read)(struct usernet_stream *s, const struct iovec *iov, int n);
    ssize_t (*write)(struct usernet_stream *s, const struct iovec *iov, int n);
    /* 不再写了，写过的送完之后让外面读到头。还可以继续读 */
    void (*shutdown)(struct usernet_stream *s);
    /* 关闭，没有连上的也可以。返回之后不会再有这条连接的通知。reset 时丢掉没有送完的，让外面知道
     * 连接是断掉的，不是正常结束的 */
    void (*hangup)(struct usernet_stream *s, bool reset);

    /* host 现在用的 DNS 服务器，没有时返回的不是地址 */
    struct in6_addr (*resolver)(void *opaque);

    /* 可选。每次有数据被确认、发现丢包的时候调用 */
    void (*tcp_sample)(void *opaque, const struct usernet_tcp_sample *s);
};

/* name 出现在日志里，和 ops 一样要一直有效。内存不足时返回 NULL */
struct usernet *usernet_create(const char *name, const struct usernet_ops *ops, void *opaque);
/* 之后的 TCP 连接用哪种拥塞控制算法："cubic"（一开始就是它）或 "reno"。没有这个名字时返回 false */
bool usernet_set_congestion(struct usernet *un, const char *name);
/* 关闭还开着的 socket */
void usernet_destroy(struct usernet *un);
/* guest 能不能经网关的地址访问 host 的环回地址，一开始能。只影响之后的连接和数据报 */
void usernet_set_host_loopback(struct usernet *un, bool allowed);

/* 从现在起 output 的帧可以留下哪些事，USERNET_CSUM 等的组合，一开始是 0。分段要和 USERNET_CSUM 一起给。
 * 这是唯一可以在别的线程上调用的函数，因为 guest 随时可能改主意；同时正在生成的几帧可能还是原来的样子 */
#define USERNET_CSUM  1u        /* TCP 的校验和 */
#define USERNET_TSO4  2u        /* IPv4 上的 TCP 分段 */
#define USERNET_TSO6  4u
void usernet_set_offload(struct usernet *un, unsigned allowed);

/* 告诉协议栈现在的时间，单位毫秒，只能不变或增加，从哪里算起都行。调用下面任何一个 usernet_
 * 函数输入一批东西之前调用一次 */
void usernet_set_time(struct usernet *un, uint64_t now_ms);

/* 到这个时刻要调用 usernet_expire，没有要等的事时是 UINT64_MAX。输入之后可能提前，调用者要重新
 * 问；晚一点调用没有害处，早了什么也不会发生 */
uint64_t usernet_deadline(const struct usernet *un);
/* 处理已经到时限的事：收回空闲的流和连接，放弃没有到齐的分片 */
void usernet_expire(struct usernet *un);

/* 一批输入（帧，或者连接的通知）都交进来之后调用一次。TCP 的数据和确认在这里才收发：一批里的几个段
 * 只需要一个确认、一次读写 */
void usernet_flush(struct usernet *un);

/* guest 发来一帧，todo 是它留下没有做的事。这里总是接受，不管 usernet_set_offload。TCP 以外的回应在返回之前
 * 就经 output 送出 */
void usernet_input(struct usernet *un, const uint8_t *frame, size_t len,
                   const struct usernet_offload *todo);

/* flow 的 socket 收到了一个数据报，或者一条差错消息 */
void usernet_flow_input(struct usernet *un, struct usernet_flow *flow,
                        const struct usernet_dgram *d);
void usernet_flow_error(struct usernet *un, struct usernet_flow *flow,
                        const struct usernet_error *e);

/* c 的 socket 连上了（err 是 0），或者连不上，err 是负的 errno */
void usernet_conn_connected(struct usernet *un, struct usernet_conn *c, int err);
/* c 的 socket 可能又能读或者能写了。只在 read 或 write 返回过 -EAGAIN 之后才必须通知，多通知没有
 * 害处 */
void usernet_conn_ready(struct usernet *un, struct usernet_conn *c);

/* 外面的主机从 from:from_port 连上了 host 的一个端口，s 是这条连接，替它去连 guest:port。guest 不
 * 接受的话，s 会被断开。没有地方放时返回 NULL，s 仍然归调用者 */
struct usernet_conn *usernet_conn_accept(struct usernet *un, struct usernet_stream *s,
                                         struct in6_addr from, uint16_t from_port,
                                         struct in6_addr guest, uint16_t port);

/* 外面发往 host 的一个 UDP 端口的数据报，转给 guest:port。s 是调用者在那个端口上开的 socket，所有的
 * 对方共用它，guest 的回答也从它发出去 */
void usernet_forward_input(struct usernet *un, struct usernet_socket *s, struct in6_addr guest,
                           uint16_t port, const struct usernet_dgram *d);
/* 从 s 发出的一个回答引来了差错 */
void usernet_forward_error(struct usernet *un, struct usernet_socket *s,
                           const struct usernet_error *e);
/* s 要关闭了，协议栈不再用它 */
void usernet_forward_closed(struct usernet *un, struct usernet_socket *s);

uint64_t    usernet_counter(const struct usernet *un, enum usernet_counter c);
const char *usernet_counter_name(enum usernet_counter c);
/* 列出现在的连接和流，每行一条 */
void        usernet_report(const struct usernet *un, FILE *f);
/* 这个计数是不是一种丢弃的原因 */
bool        usernet_counter_is_drop(enum usernet_counter c);

#endif /* USERNET_USERNET_H */
