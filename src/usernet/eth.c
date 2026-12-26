/* src/usernet/eth.c — 以太网层：认出发给网关的帧，按类型交给上一层
 *
 * 帧里没有长度字段，也没有 FCS：虚拟的线路不会出错，网卡模型和后端之间不传 FCS。所以这一层
 * 能检查的只有长度的上下限和地址。
 */
#include <string.h>

#include "usernet/stack.h"

static bool is_multicast(const uint8_t *mac)
{
    return mac[0] & 1;          /* 广播地址也满足 */
}

/* 装着 IPv6 组播包的帧。MAC 里只有组播地址的最后 4 个字节，是不是真的要收得看 IP 首部 */
static bool is_multicast6(const uint8_t *mac)
{
    return mac[0] == 0x33 && mac[1] == 0x33;
}

void un_eth_input(struct usernet *un, struct rx_pkt p, size_t max)
{
    size_t frame_len = p.len;
    const struct ethhdr *eth;

    un->counters[USERNET_ETH_RX]++;
    eth = rx_pull(&p, sizeof(*eth));
    if (!eth || frame_len > max) {
        un_drop(un, ETH_BAD_LENGTH, "%zu bytes", frame_len);
        return;
    }
    if (memcmp(eth->h_dest, un_gateway_mac, ETH_ALEN) &&
        memcmp(eth->h_dest, un_broadcast_mac, ETH_ALEN) && !is_multicast6(eth->h_dest)) {
        un_drop(un, ETH_NOT_FOR_US, "to %02x:%02x:%02x:%02x:%02x:%02x", eth->h_dest[0],
                eth->h_dest[1], eth->h_dest[2], eth->h_dest[3], eth->h_dest[4], eth->h_dest[5]);
        return;
    }
    if (is_multicast(eth->h_source)) {
        un_drop(un, ETH_BAD_SOURCE, "a group address sends no frames");
        return;
    }
    switch (ntohs(eth->h_proto)) {
    case ETH_P_ARP:
        un_arp_input(un, p);
        break;
    case ETH_P_IP:
        un_ipv4_input(un, p, is_multicast(eth->h_dest));
        break;
    case ETH_P_IPV6:
        un_ipv6_input(un, p, is_multicast(eth->h_dest));
        break;
    default:
        un_drop(un, ETH_UNKNOWN_TYPE, "0x%04x", ntohs(eth->h_proto));
    }
}

/* 传输层留下的事，位置换算成从帧的开头算起 */
static struct usernet_offload frame_offload(const struct tx_pkt *p)
{
    uint16_t start;

    if (!p->unsummed)
        return (struct usernet_offload){ 0 };
    start = (uint16_t)(p->unsummed - p->data);
    return (struct usernet_offload){
        .csum_start = start,
        .csum_offset = p->csum_offset,
        .gso_size = p->gso_size,
        .hdr_len = p->gso_size ? start + p->gso_hdr_len : 0,
    };
}

bool un_eth_output(struct usernet *un, struct tx_pkt *p, const uint8_t dst[ETH_ALEN],
                   uint16_t type)
{
    struct ethhdr *eth = tx_push(p, sizeof(*eth));
    const struct usernet_offload todo = frame_offload(p);

    memcpy(eth->h_dest, dst, ETH_ALEN);
    memcpy(eth->h_source, un_gateway_mac, ETH_ALEN);
    eth->h_proto = htons(type);
    /* 线上没有比 ETH_ZLEN 更短的帧，发送方负责补齐。补的字节必须清零：缓冲里可能留着别的包的
     * 内容，原样发出去就泄漏了 */
    if (p->len < ETH_ZLEN) {
        size_t pad = ETH_ZLEN - p->len;

        memset(tx_append(p, pad), 0, pad);
    }
    un->counters[USERNET_ETH_TX]++;
    un->link_full = !un->ops->output(un->opaque, p->data, p->len, &todo);
    if (un->link_full)
        un_drop(un, ETH_TX_REFUSED, "%zu bytes, the guest does not keep up", p->len);
    return !un->link_full;
}
