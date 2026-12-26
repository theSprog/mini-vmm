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
 * 协议栈是纯粹的计算：输入一帧，经回调输出零到多帧，不碰 fd、不看时钟、不开线程。时间由调用者
 * 告诉它，所以单元测试和 fuzz 直接喂字节就行，超时不必真的等。
 *
 * 一个实例的所有函数都在同一个线程上调用，里面没有锁。输入的内容完全由 guest 决定，任何字节都
 * 不能让它越界；不合规矩的帧在认出问题的那一层丢掉，记进那一层的计数。
 */
#ifndef USERNET_USERNET_H
#define USERNET_USERNET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/if_ether.h>

/* 收发的帧最长这么多字节，不含 FCS：1500 字节的 MTU 加以太网头 */
#define USERNET_FRAME_MAX   ETH_FRAME_LEN

/* usernet_input 要求帧的起始地址除以 4 余 2。以太网头有 14 个字节，这样排在它后面的 IP 首部
 * 正好对齐到 4，里面的 32 位字段可以直接读 */
#define USERNET_FRAME_ALIGN 2

/* 每个计数的名字是“层.事件”。除了 rx、tx、echo、ack 和 nak，别的都是一帧被丢弃的原因 */
#define USERNET_COUNTERS(X)                                                             \
    X(ETH_RX,              "eth.rx")            /* 收到的帧，好坏都算 */                \
    X(ETH_TX,              "eth.tx")            /* 生成的帧 */                          \
    X(ETH_TX_DROPPED,      "eth.tx_dropped")    /* 对方收不下，丢了 */                  \
    X(ETH_BAD_LENGTH,      "eth.bad_length")    /* 短于以太网头，或长于 MTU 允许的 */   \
    X(ETH_BAD_SOURCE,      "eth.bad_source")    /* 源地址是组播或广播 */                \
    X(ETH_NOT_FOR_US,      "eth.not_for_us")                                            \
    X(ETH_UNKNOWN_TYPE,    "eth.unknown_type")                                          \
    X(ARP_RX,              "arp.rx")            /* 合格的 ARP 包 */                     \
    X(ARP_BAD_PACKET,      "arp.bad_packet")    /* 太短，或不是以太网上的 IPv4 */       \
    X(ARP_BAD_SENDER,      "arp.bad_sender")    /* 发送者的地址不可能是一台主机的 */    \
    X(ARP_CONFLICT,        "arp.conflict")      /* 有人声称这台主机的 IP 是它的 */      \
    X(ARP_UNRESOLVED,      "arp.unresolved")    /* 等地址时被更新的包顶掉的包 */        \
    X(IPV4_RX,             "ipv4.rx")           /* 合格的、发给这台主机的包 */          \
    X(IPV4_BAD_VERSION,    "ipv4.bad_version")                                          \
    X(IPV4_BAD_HEADER_LEN, "ipv4.bad_header_len")                                       \
    X(IPV4_BAD_LENGTH,     "ipv4.bad_length")   /* 总长度和收到的字节数矛盾 */          \
    X(IPV4_BAD_CHECKSUM,   "ipv4.bad_checksum")                                         \
    X(IPV4_BAD_SOURCE,     "ipv4.bad_source")   /* 不是这个网络里别的主机 */            \
    X(IPV4_NOT_FOR_US,     "ipv4.not_for_us")                                           \
    X(IPV4_LINK_BROADCAST, "ipv4.link_broadcast") /* 装在广播帧里的单播包 */            \
    X(IPV4_FRAGMENT,       "ipv4.fragment")     /* 还不会重组 */                        \
    X(IPV4_UNKNOWN_PROTO,  "ipv4.unknown_protocol")                                     \
    X(ICMP_ECHO,           "icmp.echo")         /* 回答了的 ping */                     \
    X(ICMP_BAD_LENGTH,     "icmp.bad_length")                                           \
    X(ICMP_BAD_CHECKSUM,   "icmp.bad_checksum")                                         \
    X(ICMP_BROADCAST,      "icmp.broadcast")    /* 广播 ping，不回答 */                 \
    X(ICMP_UNKNOWN_TYPE,   "icmp.unknown_type")                                         \
    X(UDP_RX,              "udp.rx")            /* 合格的 UDP 包 */                     \
    X(UDP_BAD_LENGTH,      "udp.bad_length")                                            \
    X(UDP_BAD_CHECKSUM,    "udp.bad_checksum")                                          \
    X(UDP_NO_LISTENER,     "udp.no_listener")   /* 端口上没有服务 */                    \
    X(DHCP_RX,             "dhcp.rx")           /* 合格的、发给这个服务器的消息 */      \
    X(DHCP_ACK,            "dhcp.ack")          /* 分出或延长了一个地址 */              \
    X(DHCP_NAK,            "dhcp.nak")          /* 要的地址不是它的 */                  \
    X(DHCP_BAD_MESSAGE,    "dhcp.bad_message")                                          \
    X(DHCP_RELAYED,        "dhcp.relayed")      /* 替别的网络里的客户端转来的 */        \
    X(DHCP_OTHER_SERVER,   "dhcp.other_server")                                         \
    X(DHCP_UNKNOWN_CLIENT, "dhcp.unknown_client") /* 要续一个没有记录的租约 */          \
    X(DHCP_NO_ADDRESS,     "dhcp.no_address")   /* 地址都分出去了 */

enum usernet_counter {
#define X(sym, name) USERNET_##sym,
    USERNET_COUNTERS(X)
#undef X
    USERNET_NR_COUNTERS
};

struct usernet;

/* 送出一帧，frame 只在调用期间有效。返回 false 表示对方现在收不下，这一帧就丢了 */
typedef bool (*usernet_output_fn)(void *opaque, const uint8_t *frame, size_t len);

/* name 出现在日志里，要一直有效。内存不足时返回 NULL */
struct usernet *usernet_create(const char *name, usernet_output_fn output, void *opaque);
void usernet_destroy(struct usernet *un);

/* 告诉协议栈现在的时间，单位毫秒，只能不变或增加，从哪里算起都行。输入一批帧之前调用一次 */
void usernet_set_time(struct usernet *un, uint64_t now_ms);

/* guest 发来一帧。回应在返回之前就经 output 送出 */
void usernet_input(struct usernet *un, const uint8_t *frame, size_t len);

uint64_t    usernet_counter(const struct usernet *un, enum usernet_counter c);
const char *usernet_counter_name(enum usernet_counter c);

#endif /* USERNET_USERNET_H */
