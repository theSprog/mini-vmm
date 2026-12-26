/* include/usernet/stack.h — 协议栈各层之间的接口，只给 src/usernet/ 用
 *
 * 一帧在协议栈里走两遍，方向相反：
 *
 *   收  un_eth_input → un_ipv4_input ┐→ un_ip_deliver → un_udp_input → 应用
 *                      un_ipv6_input ┘                      每层从前面取走自己的头
 *   发  应用 → un_udp_header → un_ip_output → un_neigh_output → un_eth_output
 *                                                           每层在前面加上自己的头
 *
 * “应用”是 DHCP 服务器、回答 ping 的代码，或者一条流：它把内容交给 host 的 socket，外面来的内容
 * 再从它这里往下走。TCP 代替图里的 UDP 时，“应用”是 host 的一个流 socket。
 *
 * IP 有两种，分岔只在 ip.c 以下：它上面的代码拿着 struct ip_info 和地址，不知道包是哪一种 IP 送来的。
 *
 * 两种动作对应下面的两个类型：struct rx_pkt 只会变短，struct tx_pkt 只会变长。
 */
#ifndef USERNET_STACK_H
#define USERNET_STACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/if_ether.h>

#include "vmm.h"
#include "usernet/addr.h"
#include "usernet/usernet.h"

#define UN_MTU       ETH_DATA_LEN

extern const uint8_t un_gateway_mac[ETH_ALEN];
extern const uint8_t un_broadcast_mac[ETH_ALEN];

/* ------------------------------------------------------------------ */
/* 收到的包：指向还没解析的部分                                        */
/* ------------------------------------------------------------------ */

struct rx_pkt {
    const uint8_t *data;
    size_t         len;
    bool           unsummed;    /* guest 没有算 TCP 或 UDP 的校验和，不用查 */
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

/* 给各层的头留的空间，最多的是以太网、IPv6 加 TCP。它是 4 的倍数，这样 14 字节的以太网头之外，每个头都
 * 对齐到 4 */
#define TX_HEADROOM  80

struct tx_pkt {
    uint8_t *data;              /* 指向 buf 里包的第一个字节 */
    size_t   len;
    /* 传输层留给 guest 做的事，见 struct usernet_offload。unsummed 指向 buf 里要从哪里开始算，NULL 表示
     * 都做好了。前面还会加上首部，所以到 un_eth_output 才换算成帧里的位置 */
    const uint8_t *unsummed;
    uint16_t csum_offset, gso_size, gso_hdr_len;    /* 位置从 unsummed 算起 */
    /* 通常只用到 MTU 那么多，有 gso_size 时才会更长 */
    _Alignas(4) uint8_t buf[TX_HEADROOM + UINT16_MAX];
};

static inline void tx_init(struct tx_pkt *p)
{
    p->data = p->buf + TX_HEADROOM;
    p->len = 0;
    p->unsummed = NULL;
    p->csum_offset = p->gso_size = p->gso_hdr_len = 0;
}
/* 把 from 复制到 to，只复制用到的部分 */
void tx_copy(struct tx_pkt *to, const struct tx_pkt *from);

/* 在末尾、在前面空出 n 个字节，返回它们的地址，内容由调用者写。放不下是调用者的错，长度应该
 * 早就检查过，继续写会越界，所以直接终止 */
void *tx_append(struct tx_pkt *p, size_t n);
void *tx_push(struct tx_pkt *p, size_t n);

/* Internet 校验和（RFC 1071）：16 位反码和的反码，直接写进首部的字段。对校验和字段填好了的
 * 数据再算一次，结果是 0 */
uint16_t un_checksum(const void *data, size_t len);

/* 分几段累加：un_sum(sum, ...) 把一段加进去，最后取反就是校验和。除了最后一段，长度都要是偶数 */
uint16_t un_sum(uint16_t sum, const void *data, size_t len);
/* UDP、TCP 和 ICMPv6 的校验和从这个值开始累加：首部和数据前面当作还有一个伪首部（RFC 768、RFC 8200
 * 8.1），len 是它们的总长度。它把两个 IP 地址也算进来，IP 首部传错了地址时由此发现 */
uint16_t un_sum_pseudo(struct in6_addr src, struct in6_addr dst, uint8_t protocol, size_t len);

/* ------------------------------------------------------------------ */
/* 实例                                                                */
/* ------------------------------------------------------------------ */

/* 地址表的大小。网络里通常只有 guest 一台主机，但是它的 IPv6 地址有好几个：链路本地的、固定的，加上
 * 每天换一个的临时地址（RFC 8981）。多出来的给桥接在它后面的容器用。满了就顶掉最久没更新的 */
#define NEIGH_TABLE_SIZE  32

/* 一个 IP 地址对应的 MAC 地址，由 ARP 或者邻居发现得知 */
struct neigh_entry {
    struct in6_addr ip;         /* 没有地址表示空项 */
    uint8_t  mac[ETH_ALEN];
    bool     resolved;          /* mac 有效 */
    bool     requested;         /* 在问，还没有回答。asked_ms 和 requested_ms 有效 */
    uint64_t updated_ms;        /* 上次得知 mac 的时间 */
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
    struct in6_addr        guest;
    uint16_t               id;          /* UDP 端口，或者 ping 的标识 */
    uint8_t                protocol;
    /* 有地址表示这条流在向虚拟的 DNS 服务器查询，这是替它回答的服务器，可能是另一种 IP 的。和同一个
     * 端点发往别处的包分开，否则这个服务器的回答到了，分不清 guest 当初问的是谁 */
    struct in6_addr        resolver;

    bool                   inbound;     /* 下面几项有效 */
    struct in6_addr        outside;     /* 对方真正的地址 */
    uint16_t               outside_port;
    struct in6_addr        local;       /* 它发往 host 的哪个地址 */
    struct in6_addr        peer;        /* guest 看到的对方 */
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
    struct neigh_entry        neigh[NEIGH_TABLE_SIZE];
    struct dhcp_lease         leases[DHCP_POOL_SIZE];
    struct usernet_flow       flows[FLOW_TABLE_SIZE];
    struct reasm             *reasm[REASM_TABLE_SIZE];  /* NULL 表示空项 */
    uint32_t                  next_ip_id;               /* 下一个要分片的包的标识 */
    struct usernet_conn      *conns[TCP_TABLE_SIZE];    /* 见 tcp.h。NULL 表示空项 */
    size_t                    next_conn;                /* usernet_flush 从这一项开始 */
    const struct tcp_cc_ops  *cc;                       /* 新连接用的拥塞控制算法 */
    uint64_t                  ra_at_ms;                 /* 下一次路由通告，0 表示还没有人需要 */
    _Atomic unsigned          offload;                  /* 见 usernet_set_offload */
    bool                      host_loopback;            /* 网关的地址能不能通到 host 的环回地址 */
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

/* max 是这一帧最长可以有多少字节 */
void un_eth_input(struct usernet *un, struct rx_pkt p, size_t max);
/* 加上以太网头，补到以太网的最短长度，送出去。下面几层的输出函数和它一样，返回包交出去了没有 */
bool un_eth_output(struct usernet *un, struct tx_pkt *p, const uint8_t dst[ETH_ALEN],
                   uint16_t type);

/* 收到 ARP 包，和发出请求。问到的结果记进地址表 */
void un_arp_input(struct usernet *un, struct rx_pkt p);
void un_arp_ask(struct usernet *un, struct in6_addr ip);

/* 收到邻居发现的一条消息（RFC 4861），p 从 ICMPv6 首部开始，校验和已经查过 */
struct ip_info;
void un_ndp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
/* 找 ip 的 MAC。mac 是原来知道的那个，只去问它还在不在；NULL 表示不知道，问所有人 */
void un_ndp_ask(struct usernet *un, struct in6_addr ip, const uint8_t *mac);
uint64_t un_ndp_deadline(const struct usernet *un);
void un_ndp_expire(struct usernet *un);

/* 地址表。把一个 IP 包送给同一网络里的 dst。不知道它的 MAC 时去问，包先留着，等到回答再送，但是只留得
 * 住最新的一个 */
bool un_neigh_output(struct usernet *un, struct tx_pkt *p, struct in6_addr dst);
/* 现在知不知道 dst 的 MAC。不知道时去问，一秒最多一次，调用者要隔一阵再来问 */
bool un_neigh_ready(struct usernet *un, struct in6_addr dst);
#define NEIGH_ASK_EVERY_MS  1000        /* RFC 1122 2.3.2.1、RFC 4861 10 */
/* 已经问了几秒都没有回答，dst 多半不在 */
bool un_neigh_failed(struct usernet *un, struct in6_addr dst);
/* ip 的表项，没有时返回 NULL */
struct neigh_entry *un_neigh_find(struct usernet *un, struct in6_addr ip);
/* 得知 ip 在 mac。没有表项时 create 决定要不要加一个 */
void un_neigh_learn(struct usernet *un, struct in6_addr ip, const uint8_t mac[ETH_ALEN],
                    bool create);

/* 上层看到的 IP 包，已经重组好。src 是这个网络里的一台主机，或者（只在 dst 是一组主机时）没有地址，
 * 表示发送者还没有。dst 是这台主机的地址、要收的一组主机，或者外面的一台主机 */
struct ip_info {
    struct in6_addr src, dst;
    uint8_t         protocol;
    uint8_t         ttl;                /* IPv6 里叫 hop limit */
    bool            dont_fragment;      /* 路上的路由器不许分片 */
    uint16_t        protocol_at;        /* 说明协议是什么的那个字节在 packet 里的位置 */
    struct rx_pkt   packet;             /* 从 IP 首部开始，没有补齐的字节 */
};

/* group 表示装它的以太网帧是广播或者组播 */
void un_ipv4_input(struct usernet *un, struct rx_pkt p, bool group);
void un_ipv6_input(struct usernet *un, struct rx_pkt p, bool group);
/* 源地址和目的地址说得通吗，保证 struct ip_info 的约定。说不通的已经处理掉了 */
bool un_ip_check(struct usernet *un, const struct ip_info *ip, bool group);
/* 处理一个完整的 IP 包，p 是所有的首部之后的内容 */
void un_ip_deliver(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
/* 处理一个刚拼好的包，ip->protocol 是分片里写的 */
void un_ip_reassembled(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
/* 继续读 IPv6 的扩展首部，读完交给 un_ip_deliver。whole 表示分片已经处理过了 */
void un_ipv6_upper(struct usernet *un, struct rx_pkt p, struct ip_info *ip, bool whole);

/* 下面的函数从地址看出用哪一种 IP，src 和 dst 是同一种 */

/* 在 p 前面加上 IP 首部。这个包不许分片 */
void un_ip_header(struct tx_pkt *p, struct in6_addr src, struct in6_addr dst, uint8_t protocol);
/* 从 src 发给 dst。p 里是上层协议的内容，不超过 un_ip_room(dst) */
bool un_ip_output(struct usernet *un, struct tx_pkt *p, struct in6_addr src, struct in6_addr dst,
                  uint8_t protocol);
/* 内容是 hdr 后面接着 data，可以比 MTU 长，这时分片发送。总长度不超过 un_ip_data_max(dst) */
void un_ip_output_long(struct usernet *un, struct in6_addr src, struct in6_addr dst,
                       uint8_t protocol, const void *hdr, size_t hdr_len, const void *data,
                       size_t data_len);
/* 发给 dst 的一个包，不分片时首部之后放得下多少字节；以及不管分不分片，最多有多少 */
size_t un_ip_header_len(struct in6_addr dst);
static inline size_t un_ip_room(struct in6_addr dst)
{
    return UN_MTU - un_ip_header_len(dst);
}
size_t un_ip_data_max(struct in6_addr dst);

/* 每一种 IP 自己的首部。hdr 指向它的位置，data_len 是首部之后的长度 */
#define IPV4_HEADER_LEN     20
#define IPV6_HEADER_LEN     40
#define UN_DEFAULT_TTL      64
/* 几个字段在首部里的位置 */
#define IPV4_PROTOCOL_AT    9
#define IPV6_LENGTH_AT      4
#define IPV6_NEXT_HEADER_AT 6
/* IPv4 首部里和分片有关的标志，和片偏移（单位 8 字节）在同一个字段里 */
#define IPV4_DF             0x4000      /* 不许分片 */
#define IPV4_MF             0x2000      /* 后面还有分片 */
#define IPV4_OFFSET         0x1fff
/* id 和 frag 写在 IPv4 的首部里 */
void un_ipv4_fill(void *hdr, const struct ip_info *ip, uint16_t id, uint16_t frag, size_t data_len);
void un_ipv6_fill(void *hdr, const struct ip_info *ip, size_t data_len);
/* IPv6 的写在另一个首部里，加在 p 前面。more 表示后面还有分片 */
void un_ipv6_push_fragment(struct tx_pkt *p, uint8_t protocol, uint32_t id, size_t first, bool more);

/* 一个分片。ip.packet 是这一片自己，只用来报告差错 */
struct ip_fragment {
    struct ip_info ip;
    uint32_t       id;
    size_t         first;               /* 它的内容从整个包的哪里开始 */
    bool           more;                /* 后面还有 */
    uint16_t       first_at;            /* first 写在 ip.packet 的哪里 */
};

/* 收到一个分片，p 是它的内容。凑齐了就调用 un_ip_reassembled */
void un_reasm_input(struct usernet *un, struct rx_pkt p, const struct ip_fragment *f);
uint64_t un_reasm_deadline(const struct usernet *un);
void un_reasm_expire(struct usernet *un);
void un_reasm_destroy(struct usernet *un);

/* 一个包没有送到的原因。两种 ICMP 用不同的数字说同样的事 */
enum un_error {
    UN_ERR_NO_ROUTE,            /* 没有去那个网络的路 */
    UN_ERR_HOST,                /* 网络到了，主机不回答 */
    UN_ERR_PROHIBITED,          /* 不放行 */
    UN_ERR_PORT,                /* 端口上没有人。只有目的主机能说，下一个也是 */
    UN_ERR_PROTOCOL,            /* 不认识这个协议 */
    UN_ERR_TOO_BIG,             /* 不许分片，又放不下。info 是能通过的大小 */
    UN_ERR_TTL,                 /* 经过了太多台路由器 */
    UN_ERR_REASSEMBLY,          /* 分片没有在时限内到齐 */
    /* 下面的只有 IPv6 有。info 是出错的字节在包里的位置 */
    UN_ERR_SCOPE,               /* 源地址在外面不成立 */
    UN_ERR_HEADER,              /* 首部里有个字段不对 */
    UN_ERR_OPTION,              /* 不认识一个必须认识的选项 */
};

/* 收到一条 ICMP 消息，两种 IP 的都是它 */
void un_icmp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
/* 告诉发送者 ip 这个包没有送到。不该报错的包（RFC 1122 3.2.2、RFC 4443 2.4 (e)）什么也不做 */
void un_ip_error(struct usernet *un, const struct ip_info *ip, enum un_error why, uint32_t info);
/* 同上，原因是 host 的内核在转交这个包时给出的 err，一个负的 errno。host 的内核在这里扮演第一台
 * 路由器，它给的理由翻译成路由器会发的消息，guest 的程序就得到同样的错误。mtu 只用于 -EMSGSIZE */
void un_ip_error_errno(struct usernet *un, const struct ip_info *ip, int err, uint32_t mtu);
/* 从 src 发给 dst 一条差错消息，packet 是出错的包，从 IP 首部开始。type 和 code 是 dst 那种 ICMP 的 */
void un_icmp_error_output(struct usernet *un, struct in6_addr src, struct in6_addr dst,
                          uint8_t type, uint8_t code, uint32_t info, const struct rx_pkt *packet);
/* 发给 dst 的差错消息最多带回出错的包多少字节 */
size_t un_icmp_quote_max(struct in6_addr dst);
/* 外面来的一个 ping 的回答，d 从 ICMP 首部开始 */
void un_icmp_from_host(struct usernet *un, const struct usernet_flow *f, struct in6_addr src,
                       const struct usernet_dgram *d);
/* 两种 ICMP 的校验和，icmp 从首部开始。填好了的再算一次，结果是 0 */
uint16_t un_icmp_checksum(struct in6_addr src, struct in6_addr dst, const void *icmp, size_t len);

void un_udp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
/* 在 p 前面加上 UDP 首部。校验和里有两个 IP 地址，之后要用同样的地址发送 */
void un_udp_header(struct tx_pkt *p, struct in6_addr src, uint16_t sport, struct in6_addr dst,
                   uint16_t dport);
void un_udp_from_host(struct usernet *un, const struct usernet_flow *f, struct in6_addr src,
                      const struct usernet_dgram *d);

/* guest 发往 dst 的内容，host 应该发给谁：网关是 host 自己，虚拟的 DNS 服务器是 host 正在用的那个，别的
 * 不变。没有 DNS 服务器、或者不许访问 host 自己时返回的不是地址 */
struct in6_addr un_host_address(struct usernet *un, struct in6_addr dst);
/* 外面的 addr 联系 guest 时，guest 该看到谁 */
static inline struct in6_addr un_outside_address(struct in6_addr addr)
{
    return un_is_outside(addr) ? addr : un_gateway_for(addr);
}
/* 换一个端口。几个对方在 guest 看来是同一个地址（都是网关）、端口又碰巧相同时，靠它分开 */
static inline uint16_t un_next_port(uint16_t port)
{
    return port < 1024 || port == UINT16_MAX ? 1024 : port + 1;
}

/* 把 guest 的包 ip 里的内容交给它的流。id 是 guest 一端的端口或 ping 的标识，port 是另一端的 */
void un_flow_output(struct usernet *un, const struct ip_info *ip, uint16_t id, uint16_t port,
                    const struct rx_pkt *data);
uint64_t un_flow_deadline(const struct usernet *un);
void un_flow_expire(struct usernet *un);
void un_flow_report(const struct usernet *un, FILE *f);
void un_flow_destroy(struct usernet *un);

/* TCP，见 tcp.h */
void un_tcp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip);
uint64_t un_tcp_deadline(const struct usernet *un);
void un_tcp_expire(struct usernet *un);
void un_tcp_report(const struct usernet *un, FILE *f);
void un_tcp_destroy(struct usernet *un);

#define DHCP_SERVER_PORT 67
#define DNS_PORT         53

/* 客户端发给 DHCP 服务器的一条消息 */
void un_dhcp_input(struct usernet *un, struct rx_pkt p);

#endif /* USERNET_STACK_H */
