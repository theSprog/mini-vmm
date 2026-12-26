/* include/net/rss_classify.h — RSS：从一帧里取出参加哈希的字节，再算 Toeplitz 哈希
 *
 * 这个文件编译两遍：一遍进 VMM，给网络头填哈希值；一遍由 clang 编成 eBPF（tools/bpf/
 * rss_steer.c），在 host 内核里替 TAP 挑队列。两边用同一份代码，guest 从网络头里读到的哈希
 * 和它收到这一帧的队列才一定对得上。所以这里只用 verifier 也接受的写法：循环次数有常数上
 * 限，下标在用之前收进范围，不调用任何函数。
 *
 * 包含它之前要定义 RSS_LOAD(pkt, off, dst, len)：从帧的第 off 个字节起拷 len 个到 dst，成功
 * 返回 0，帧不够长返回非 0。
 *
 * 规则见 OASIS VirtIO 的 Hash calculation for incoming packets。规范没有写明的两处：
 *   IP 分片  只有第一片带端口。按“有端口就用端口”算，同一个包的各片会进不同的队列，所以
 *            分片一律当作没有端口，只用地址（Microsoft RSS 的规定也是这样）。
 *   VLAN     跳过标签看里面的 IP 头，同一条流不因为带不带标签而换队列。
 */
#ifndef NET_RSS_CLASSIFY_H
#define NET_RSS_CLASSIFY_H

#include <stdint.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/virtio_net.h>

#include "net/rss_config.h"

/* 参加哈希的是源和目的地址（IPv4 时是 addr 的前 8 个字节），has_ports 时后面接着 port */
struct rss_input {
    uint8_t  addr[RSS_INPUT_MAX - 4];
    uint8_t  port[4];
    uint32_t is_ipv6;
    uint32_t has_ports;
    uint32_t report;            /* VIRTIO_NET_HASH_REPORT_*，NONE 表示这一帧不算哈希 */
};

#define RSS_IPV6_EXT_MAX 8      /* 扩展头最多跳过几个，再多就当作没有端口 */

/* 跳过 IPv6 扩展头。*off 从第一个扩展头变到传输层头，返回传输层协议号；没有端口可用时返回
 * IPPROTO_NONE */
static inline __attribute__((always_inline))
uint8_t rss_ipv6_transport(const void *pkt, uint32_t *off, uint8_t proto)
{
    uint8_t h[4];
    int i;

    for (i = 0; i <= RSS_IPV6_EXT_MAX; i++) {
        if (proto != IPPROTO_HOPOPTS && proto != IPPROTO_ROUTING && proto != IPPROTO_DSTOPTS &&
            proto != IPPROTO_FRAGMENT && proto != IPPROTO_AH)
            return proto;
        if (proto == IPPROTO_FRAGMENT || RSS_LOAD(pkt, *off, h, sizeof(h)))
            return IPPROTO_NONE;
        /* 长度字段的单位：AH 是 4 字节，少算 2 个；其余是 8 字节，少算 1 个 */
        *off += proto == IPPROTO_AH ? ((uint32_t)h[1] + 2) * 4 : ((uint32_t)h[1] + 1) * 8;
        proto = h[0];
    }
    return IPPROTO_NONE;
}

/* 找到 IP 头，返回 ethertype，不是 IP 时返回 0。最多跳过两层 VLAN 标签 */
static inline __attribute__((always_inline))
uint16_t rss_ip_header(const void *pkt, uint32_t *off)
{
    uint8_t t[2];
    uint16_t type;
    int i;

    *off = ETH_HLEN;
    for (i = 0; i < 3; i++) {
        if (RSS_LOAD(pkt, *off - 2, t, sizeof(t)))
            return 0;
        type = (uint16_t)(t[0] << 8 | t[1]);
        if (type == ETH_P_IP || type == ETH_P_IPV6)
            return type;
        if (type != ETH_P_8021Q && type != ETH_P_8021AD)
            return 0;
        *off += 4;
    }
    return 0;
}

/* 按 types 决定这一帧用哪几个字段，拷进 in */
static inline __attribute__((always_inline))
void rss_classify(const void *pkt, uint32_t types, struct rss_input *in)
{
    uint32_t off, ip_type, tcp_type, udp_type, ip_report;
    uint8_t h[20], proto;
    uint16_t eth;

    in->is_ipv6 = 0;
    in->has_ports = 0;
    in->report = VIRTIO_NET_HASH_REPORT_NONE;
    eth = rss_ip_header(pkt, &off);
    if (!eth)
        return;
    if (eth == ETH_P_IP) {
        if (RSS_LOAD(pkt, off, h, 20) || h[0] >> 4 != 4 || (h[0] & 15) < 5)
            return;
        __builtin_memcpy(in->addr, h + 12, 8);
        off += (uint32_t)(h[0] & 15) * 4;
        /* More Fragments 或者偏移不为 0 */
        proto = (h[6] & 0x3F) || h[7] ? IPPROTO_NONE : h[9];
        ip_type = VIRTIO_NET_RSS_HASH_TYPE_IPv4;
        tcp_type = VIRTIO_NET_RSS_HASH_TYPE_TCPv4;
        udp_type = VIRTIO_NET_RSS_HASH_TYPE_UDPv4;
        ip_report = VIRTIO_NET_HASH_REPORT_IPv4;
    } else {
        if (RSS_LOAD(pkt, off, h, 8) || h[0] >> 4 != 6 || RSS_LOAD(pkt, off + 8, in->addr, 32))
            return;
        in->is_ipv6 = 1;
        off += 40;
        proto = rss_ipv6_transport(pkt, &off, h[6]);
        ip_type = VIRTIO_NET_RSS_HASH_TYPE_IPv6;
        tcp_type = VIRTIO_NET_RSS_HASH_TYPE_TCPv6;
        udp_type = VIRTIO_NET_RSS_HASH_TYPE_UDPv6;
        ip_report = VIRTIO_NET_HASH_REPORT_IPv6;
    }

    /* 两族的报告编号都是 IP、TCP、UDP 依次加 1。端口在两种传输层头里都是头 4 个字节 */
    if (((proto == IPPROTO_TCP && (types & tcp_type)) ||
         (proto == IPPROTO_UDP && (types & udp_type))) &&
        !RSS_LOAD(pkt, off, in->port, 4)) {
        in->has_ports = 1;
        in->report = ip_report + (proto == IPPROTO_TCP ? 1 : 2);
    } else if (types & ip_type) {
        in->report = ip_report;
    }
}

/* 编成 eBPF 时循环要完全展开、下标要是常数：装载者只有 CAP_BPF、没有 CAP_PERFMON 时，verifier 不
 * 允许用变量作下标访问栈上的数组，也不允许同一条指令在不同的路径上给 map 的指针加不同的常数
 * （防 Spectre）。地址和端口分开放、两种地址长度各算一遍都是因为这个。RSS_NO_MERGE 让编译器不把
 * 这两遍合成一遍：它不合并带内联汇编的代码 */
#ifdef __bpf__
#define RSS_UNROLL      _Pragma("clang loop unroll(full)")
#define RSS_NO_MERGE(v) asm volatile("" : "+r"(v))
#else
#define RSS_UNROLL
#define RSS_NO_MERGE(v) (void)(v)
#endif

static inline __attribute__((always_inline))
uint32_t rss_toeplitz_n(const struct rss_config *c, const struct rss_input *in, uint32_t addr_len)
{
    uint32_t h = 0, i;

    RSS_UNROLL
    for (i = 0; i < addr_len; i++)
        h ^= c->toeplitz[i][in->addr[i]];
    if (in->has_ports) {
        RSS_UNROLL
        for (i = 0; i < sizeof(in->port); i++)
            h ^= c->toeplitz[addr_len + i][in->port[i]];
    }
    RSS_NO_MERGE(h);
    return h;
}

/* in->report 不是 NONE 时才有意义 */
static inline __attribute__((always_inline))
uint32_t rss_toeplitz(const struct rss_config *c, const struct rss_input *in)
{
    return in->is_ipv6 ? rss_toeplitz_n(c, in, 32) : rss_toeplitz_n(c, in, 8);
}

/* 这一帧应该进第几对收发队列 */
static inline __attribute__((always_inline))
uint16_t rss_queue(const struct rss_config *c, const struct rss_input *in)
{
    if (in->report == VIRTIO_NET_HASH_REPORT_NONE)
        return c->unclassified;
    return c->table[rss_toeplitz(c, in) & c->table_mask & (RSS_TABLE_LEN - 1)];
}

#endif /* NET_RSS_CLASSIFY_H */
