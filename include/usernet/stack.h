/* include/usernet/stack.h — 协议栈各层之间的接口，只给 src/usernet/ 用
 *
 * 一帧在协议栈里走两遍，方向相反：
 *
 *   收  un_eth_input → un_ipv4_input → un_udp_input → 应用     每层从前面取走自己的头
 *   发  应用 → un_udp_header → un_ipv4_output → un_eth_output  每层在前面加上自己的头
 *
 * “应用”是 DHCP 服务器、回答 ping 的代码，或者一条流：它把内容交给 host 的 socket，外面来的内容
 * 再从它这里往下走。TCP 代替图里的 UDP 时，“应用”是 host 的一个流 socket。
 *
 * 两种动作对应下面的两个类型：struct rx_pkt 只会变短，struct tx_pkt 只会变长。IP 地址在函数
 * 之间一律用主机字节序的 uint32_t 传，只有读写包里的字段时才转换。
 */
#ifndef USERNET_STACK_H
#define USERNET_STACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>
#include <linux/if_ether.h>
#include <linux/ip.h>

#include "vmm.h"
#include "usernet/usernet.h"

/* ------------------------------------------------------------------ */
/* 这个网络                                                            */
/* ------------------------------------------------------------------ */

#define IPV4(a, b, c, d)  ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

#define UN_NET       IPV4(10, 0, 2, 0)
#define UN_NETMASK   IPV4(255, 255, 255, 0)
#define UN_GATEWAY   IPV4(10, 0, 2, 2)
#define UN_DNS       IPV4(10, 0, 2, 3)
#define UN_BROADCAST (UN_NET | ~UN_NETMASK)
#define UN_MTU       ETH_DATA_LEN

#define IPV4_FMT     "%u.%u.%u.%u"
#define IPV4_ARG(ip) (ip) >> 24, (ip) >> 16 & 0xff, (ip) >> 8 & 0xff, (ip) & 0xff

extern const uint8_t un_gateway_mac[ETH_ALEN];
extern const uint8_t un_broadcast_mac[ETH_ALEN];

/* 协议栈扮演的这台主机自己的地址 */
static inline bool un_is_local(uint32_t ip)
{
    return ip == UN_GATEWAY || ip == UN_DNS;
}

/* 发给这个网络里所有主机的地址 */
static inline bool un_is_broadcast(uint32_t ip)
{
    return ip == UN_BROADCAST || ip == INADDR_BROADCAST;
}

static inline bool un_in_net(uint32_t ip)
{
    return (ip & UN_NETMASK) == UN_NET;
}

/* 是不是这个网络之外的一台主机的地址，网关要把发给它的包转发出去。127.0.0.0/8 不能出现在一台
 * 主机之外（RFC 1122 3.2.1.3 (g)），转发的话 guest 就能冒充 host 自己的程序；0.0.0.0/8 不是目的
 * 地址；224.0.0.0 起是组播和保留的地址 */
static inline bool un_is_outside(uint32_t ip)
{
    return !un_in_net(ip) && ip >> 24 != 0 && ip >> 24 != 127 && ip < IPV4(224, 0, 0, 0);
}

/* 是不是这个网络里的另一台主机的地址 */
static inline bool un_is_peer(uint32_t ip)
{
    return un_in_net(ip) && ip != UN_NET && ip != UN_BROADCAST && !un_is_local(ip);
}

/* ------------------------------------------------------------------ */
/* 收到的包：指向还没解析的部分                                        */
/* ------------------------------------------------------------------ */

struct rx_pkt {
    const uint8_t *data;
    size_t         len;
};

/* 从前面取走 n 个字节，返回它们的地址；不够长时返回 NULL，包不变。解析一个头只有这一条路，
 * 所以长度检查不会漏 */
static inline const void *rx_pull(struct rx_pkt *p, size_t n)
{
    const uint8_t *head = p->data;

    if (p->len < n)
        return NULL;
    p->data += n;
    p->len -= n;
    return head;
}

/* 去掉末尾多出来的字节。len 不大于现在的长度 */
static inline void rx_trim(struct rx_pkt *p, size_t len)
{
    p->len = len;
}

/* ------------------------------------------------------------------ */
/* 要发的包：从最里层开始往外写                                        */
/* ------------------------------------------------------------------ */

/* 给各层的头留的空间，4 的倍数，这样 14 字节的以太网头之外，每个头都对齐到 4 */
#define TX_HEADROOM  64

struct tx_pkt {
    uint8_t *data;              /* 指向 buf 里包的第一个字节 */
    size_t   len;
    _Alignas(4) uint8_t buf[TX_HEADROOM + UN_MTU];
};

static inline void tx_init(struct tx_pkt *p)
{
    p->data = p->buf + TX_HEADROOM;
    p->len = 0;
}

/* 在末尾、在前面空出 n 个字节，返回它们的地址，内容由调用者写。放不下是调用者的错，长度应该
 * 早就检查过，继续写会越界，所以直接终止 */
void *tx_append(struct tx_pkt *p, size_t n);
void *tx_push(struct tx_pkt *p, size_t n);

/* Internet 校验和（RFC 1071）：16 位反码和的反码，直接写进首部的字段。对校验和字段填好了的
 * 数据再算一次，结果是 0 */
uint16_t un_checksum(const void *data, size_t len);

/* 分几段累加：un_sum(sum, ...) 把一段加进去，最后取反就是校验和。除了最后一段，长度都要是偶数 */
uint16_t un_sum(uint16_t sum, const void *data, size_t len);
/* UDP 和 TCP 的校验和从这个值开始累加：首部和数据前面当作还有一个伪首部（RFC 768），len 是它们
 * 的总长度。它把两个 IP 地址也算进来，IP 首部传错了地址时由此发现 */
uint16_t un_sum_pseudo(uint32_t src, uint32_t dst, uint8_t protocol, size_t len);

/* ------------------------------------------------------------------ */
/* 实例                                                                */
/* ------------------------------------------------------------------ */

/* 地址表的大小。网络里通常只有 guest 一台主机，多出来的给它换地址、或者把网卡桥接给里面的
 * 容器用。满了就顶掉最久没更新的 */
#define ARP_TABLE_SIZE  16

struct arp_entry {
    uint32_t ip;                /* 0 表示空项 */
    uint8_t  mac[ETH_ALEN];
    bool     resolved;          /* mac 有效 */
    bool     requested;         /* 在问，还没有回答。asked_ms 和 requested_ms 有效 */
    uint64_t updated_ms;        /* 上次从 ARP 包里得知 mac 的时间 */
    uint64_t asked_ms;          /* 开始问的时间 */
    uint64_t requested_ms;      /* 上次发出请求的时间 */
    bool     has_waiting;       /* waiting 里有一个等着地址的 IP 包 */
    struct tx_pkt waiting;
};

/* DHCP 分出去的地址从这里开始连续排。guest 通常只要一个，多出来的给换了客户端标识的它，和桥接
 * 在它后面的容器用 */
#define DHCP_POOL_START USERNET_FIRST_GUEST
#define DHCP_POOL_SIZE  16

/* 一个地址分给了谁。到期或者释放之后记录还在，同一个客户端回来时给它同一个地址 */
struct dhcp_lease {
    uint64_t held_until_ms;     /* 在这之前不能分给别人 */
    uint8_t  client_len;        /* 0 表示没有分过 */
    uint8_t  client[UINT8_MAX]; /* 客户端标识 */
};

/* 同时开着多少条流，也就是占用 host 多少个 socket。满了就关掉最久没用的：正在用的流不受影响，
 * 而拒绝新的流会让 guest 在几分钟里什么也连不上 */
#define FLOW_TABLE_SIZE 256

/* guest 的一个端点（地址加 UDP 端口，或者地址加 ping 的标识）和 host 的一个 socket。它发往任何
 * 地方的包都用同一个 socket，外面看到的就是同一个端点，这是 RFC 4787 REQ-1 要求的。
 *
 * 由外面开始的流（inbound）不一样：socket 是转发的端口上的，所有的对方共用，所以每个对方一条流，记着
 * guest 的回答该发给谁 */
struct usernet_flow {
    struct usernet_socket *socket;      /* NULL 表示空项 */
    uint64_t               used_ms;     /* 上次有包经过 */
    uint32_t               guest;
    uint16_t               id;          /* UDP 端口，或者 ping 的标识 */
    uint8_t                protocol;
    /* 不为 0 表示这条流在向 10.0.2.3 查询 DNS，这是替它回答的服务器。和同一个端点发往别处的包
     * 分开，否则这个服务器的回答到了，分不清 guest 当初问的是 10.0.2.3 还是它 */
    uint32_t               resolver;

    bool                   inbound;     /* 下面几项有效 */
    uint32_t               outside;     /* 对方真正的地址 */
    uint16_t               outside_port;
    uint32_t               local;       /* 它发往 host 的哪个地址 */
    uint32_t               peer;        /* guest 看到的对方 */
    uint16_t               peer_port;
};

/* 同时有多少条 TCP 连接，包括 TIME-WAIT 里的。满了之后的处理见 tcp.c */
#define TCP_TABLE_SIZE  256

/* 同时重组多少个 IP 包，每个最多占用 64 KiB */
#define REASM_TABLE_SIZE  8

struct reasm;                   /* 见 reasm.c */

struct usernet {
    const char               *name;
    const struct usernet_ops *ops;
    void                     *opaque;
    uint64_t                  now_ms;
    uint64_t                  counters[USERNET_NR_COUNTERS];
    struct arp_entry          arp[ARP_TABLE_SIZE];
    struct dhcp_lease         leases[DHCP_POOL_SIZE];
    struct usernet_flow       flows[FLOW_TABLE_SIZE];
    struct reasm             *reasm[REASM_TABLE_SIZE];  /* NULL 表示空项 */
    uint16_t                  next_ip_id;               /* 下一个要分片的包的标识 */
    struct usernet_conn      *conns[TCP_TABLE_SIZE];    /* 见 tcp.h。NULL 表示空项 */
    size_t                    next_conn;                /* usernet_flush 从这一项开始 */
    const struct tcp_cc_ops  *cc;                       /* 新连接用的拥塞控制算法 */
    bool                      host_loopback;            /* 10.0.2.2 能不能通到 host 的 127.0.0.1 */
    bool                      link_full;                /* 最近的一帧对方收不下 */
};

/* 记下一帧为什么丢掉。计数总是有，细节只在 debug 日志里：内容由 guest 决定，它可以一直发 */
#define un_drop(un, counter, fmt, ...)                                                  \
    do {                                                                                \
        (un)->counters[USERNET_##counter]++;                                            \
        vmm_dbg("usernet %s: dropped, %s: " fmt, (un)->name,                            \
                usernet_counter_name(USERNET_##counter), ##__VA_ARGS__);                \
    } while (0)

/* ------------------------------------------------------------------ */
/* 各层                                                                */
/* ------------------------------------------------------------------ */

void un_eth_input(struct usernet *un, struct rx_pkt p);
/* 加上以太网头，补到以太网的最短长度，送出去。下面几层的输出函数和它一样，返回包交出去了没有 */
bool un_eth_output(struct usernet *un, struct tx_pkt *p, const uint8_t dst[ETH_ALEN],
                   uint16_t type);

void un_arp_input(struct usernet *un, struct rx_pkt p);
/* 把一个 IP 包送给同一网络里的 dst。不知道它的 MAC 时发出 ARP 请求，包先留着，等到回答再送，但是只
 * 留得住最新的一个 */
bool un_arp_output(struct usernet *un, struct tx_pkt *p, uint32_t dst);
/* 现在知不知道 dst 的 MAC。不知道时发出请求，一秒最多一次，调用者要隔一阵再来问 */
bool un_arp_ready(struct usernet *un, uint32_t dst);
#define ARP_REQUEST_EVERY_MS  1000      /* RFC 1122 2.3.2.1 */
/* 已经问了几秒都没有回答，dst 多半不在 */
bool un_arp_failed(struct usernet *un, uint32_t dst);

/* 上层看到的 IP 包，已经重组好。src 是一台主机，或者（只在 dst 是广播时）是 0，表示发送者还没有
 * 地址。dst 是这台主机的地址、广播，或者外面的一台主机 */
struct ipv4_info {
    uint32_t      src, dst;
    uint8_t       protocol;
    uint8_t       ttl;
    bool          dont_fragment;
    struct rx_pkt packet;       /* 从 IP 首部开始，没有补齐的字节 */
};

/* broadcast 表示装它的以太网帧是广播 */
void un_ipv4_input(struct usernet *un, struct rx_pkt p, bool broadcast);
/* 处理一个完整的 IP 包，p 是首部之后的内容 */
void un_ipv4_deliver(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip);

/* 在 p 前面加上 IP 首部。这个包不许分片 */
void un_ipv4_header(struct tx_pkt *p, uint32_t src, uint32_t dst, uint8_t protocol);
/* 从 src 发给 dst。p 里是上层协议的内容，不超过 UN_MTU 减 IP 首部 */
bool un_ipv4_output(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                    uint8_t protocol);
/* 同上，但是不问 dst 的 MAC，直接送到 mac */
void un_ipv4_output_to(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                       uint8_t protocol, const uint8_t mac[ETH_ALEN]);
/* 内容是 hdr 后面接着 data，可以比 MTU 长，这时分片发送。总长度不超过 UN_IP_DATA_MAX */
void un_ipv4_output_long(struct usernet *un, uint32_t src, uint32_t dst, uint8_t protocol,
                         const void *hdr, size_t hdr_len, const void *data, size_t data_len);

/* 一个 IP 包去掉首部之后最多这么多字节，由 16 位的总长度字段决定 */
#define UN_IP_DATA_MAX  (UINT16_MAX - 20)

/* 收到一个分片，p 是首部之后的内容。凑齐了就调用 un_ipv4_deliver */
void un_reasm_input(struct usernet *un, struct rx_pkt p, const struct iphdr *ip);
uint64_t un_reasm_deadline(const struct usernet *un);
void un_reasm_expire(struct usernet *un);
void un_reasm_destroy(struct usernet *un);

void un_icmp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip);
/* 告诉发送者 ip 这个包没有送到，type 和 code 是 ICMP 的，mtu 只用于“需要分片”。不该报错的包
 * （RFC 1122 3.2.2）什么也不做 */
void un_icmp_error(struct usernet *un, const struct ipv4_info *ip, uint8_t type, uint8_t code,
                   uint16_t mtu);
/* 同上，原因是 host 的内核在转交这个包时给出的 err，一个负的 errno。host 的内核在这里扮演第一台
 * 路由器，它给的理由翻译成路由器会发的消息，guest 的程序就得到同样的错误。mtu 只用于 -EMSGSIZE */
void un_icmp_error_errno(struct usernet *un, const struct ipv4_info *ip, int err, uint16_t mtu);
/* 从 src 发给 dst 一条差错消息，packet 是出错的包，从 IP 首部开始 */
void un_icmp_error_output(struct usernet *un, uint32_t src, uint32_t dst, uint8_t type,
                          uint8_t code, uint16_t mtu, const struct rx_pkt *packet);
/* 外面来的一个 ping 的回答，d 从 ICMP 首部开始 */
void un_icmp_from_host(struct usernet *un, const struct usernet_flow *f, uint32_t src,
                       const struct usernet_dgram *d);

void un_udp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip);
/* 在 p 前面加上 UDP 首部。校验和里有两个 IP 地址，之后要用同样的地址发送 */
void un_udp_header(struct tx_pkt *p, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport);
void un_udp_from_host(struct usernet *un, const struct usernet_flow *f, uint32_t src,
                      const struct usernet_dgram *d);

/* guest 发往 dst 的内容，host 应该发给谁：10.0.2.2 是 host 自己，10.0.2.3 是 host 正在用的 DNS
 * 服务器，别的不变。没有 DNS 服务器、或者不许访问 host 自己时返回 0 */
uint32_t un_host_address(struct usernet *un, uint32_t dst);
/* 外面的 addr 联系 guest 时，guest 该看到谁 */
static inline uint32_t un_outside_address(uint32_t addr)
{
    return un_is_outside(addr) ? addr : UN_GATEWAY;
}
/* 换一个端口。几个对方在 guest 看来是同一个地址（都是网关）、端口又碰巧相同时，靠它分开 */
static inline uint16_t un_next_port(uint16_t port)
{
    return port < 1024 || port == UINT16_MAX ? 1024 : port + 1;
}

/* 把 guest 的包 ip 里的内容交给它的流。id 是 guest 一端的端口或 ping 的标识，port 是另一端的 */
void un_flow_output(struct usernet *un, const struct ipv4_info *ip, uint16_t id, uint16_t port,
                    const struct rx_pkt *data);
uint64_t un_flow_deadline(const struct usernet *un);
void un_flow_expire(struct usernet *un);
void un_flow_report(const struct usernet *un, FILE *f);
void un_flow_destroy(struct usernet *un);

/* TCP，见 tcp.h */
void un_tcp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip);
uint64_t un_tcp_deadline(const struct usernet *un);
void un_tcp_expire(struct usernet *un);
void un_tcp_report(const struct usernet *un, FILE *f);
void un_tcp_destroy(struct usernet *un);

#define DHCP_SERVER_PORT 67
#define DNS_PORT         53

/* 客户端发给 DHCP 服务器的一条消息 */
void un_dhcp_input(struct usernet *un, struct rx_pkt p);

#endif /* USERNET_STACK_H */
