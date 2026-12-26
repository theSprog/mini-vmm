/* include/usernet/stack.h — 协议栈各层之间的接口，只给 src/usernet/ 用
 *
 * 一帧在协议栈里走两遍，方向相反：
 *
 *   收  un_eth_input → un_ipv4_input → un_icmp_input     每层从前面取走自己的头
 *   发  un_icmp_input → un_ipv4_output → un_eth_output   每层在前面加上自己的头
 *
 * 两种动作对应下面的两个类型：struct rx_pkt 只会变短，struct tx_pkt 只会变长。IP 地址在函数
 * 之间一律用主机字节序的 uint32_t 传，只有读写包里的字段时才转换。
 */
#ifndef USERNET_STACK_H
#define USERNET_STACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/if_ether.h>

#include "vmm.h"
#include "usernet/usernet.h"

/* ------------------------------------------------------------------ */
/* 这个网络                                                            */
/* ------------------------------------------------------------------ */

#define IPV4(a, b, c, d)  ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

#define UN_NET       IPV4(10, 0, 2, 0)
#define UN_NETMASK   IPV4(255, 255, 255, 0)
#define UN_GATEWAY   IPV4(10, 0, 2, 2)
#define UN_BROADCAST (UN_NET | ~UN_NETMASK)
#define UN_MTU       ETH_DATA_LEN

#define IPV4_FMT     "%u.%u.%u.%u"
#define IPV4_ARG(ip) (ip) >> 24, (ip) >> 16 & 0xff, (ip) >> 8 & 0xff, (ip) & 0xff

extern const uint8_t un_gateway_mac[ETH_ALEN];
extern const uint8_t un_broadcast_mac[ETH_ALEN];

/* 是不是这个网络里、网关以外的一台主机的地址 */
static inline bool un_is_peer(uint32_t ip)
{
    return (ip & UN_NETMASK) == UN_NET && ip != UN_NET && ip != UN_BROADCAST && ip != UN_GATEWAY;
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
    bool     requested;         /* requested_ms 有效 */
    uint64_t updated_ms;        /* 上次从 ARP 包里得知 mac 的时间 */
    uint64_t requested_ms;      /* 上次发出请求的时间 */
    bool     has_waiting;       /* waiting 里有一个等着地址的 IP 包 */
    struct tx_pkt waiting;
};

struct usernet {
    const char       *name;
    usernet_output_fn output;
    void             *opaque;
    uint64_t          now_ms;
    uint64_t          counters[USERNET_NR_COUNTERS];
    struct arp_entry  arp[ARP_TABLE_SIZE];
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
/* 加上以太网头，补到以太网的最短长度，送出去 */
void un_eth_output(struct usernet *un, struct tx_pkt *p, const uint8_t dst[ETH_ALEN],
                   uint16_t type);

void un_arp_input(struct usernet *un, struct rx_pkt p);
/* 把一个 IP 包送给同一网络里的 dst。不知道它的 MAC 时发出 ARP 请求，包先留着，等到回答再送 */
void un_arp_output(struct usernet *un, struct tx_pkt *p, uint32_t dst);

/* 上层看到的地址信息 */
struct ipv4_info {
    uint32_t src, dst;
};

void un_ipv4_input(struct usernet *un, struct rx_pkt p);
/* 从网关发给 dst。p 里是上层协议的内容，不超过 UN_MTU 减 IP 首部 */
void un_ipv4_output(struct usernet *un, struct tx_pkt *p, uint32_t dst, uint8_t protocol);

void un_icmp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip);

#endif /* USERNET_STACK_H */
