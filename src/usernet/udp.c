/* src/usernet/udp.c — UDP 首部，把包交给目的端口上的服务（RFC 768、RFC 1122 4.1） */
#include <arpa/inet.h>
#include <linux/icmp.h>
#include <linux/udp.h>

#include "usernet/stack.h"

/* 去掉首部，p 里剩下数据。首部不对时丢弃并返回 NULL */
static const struct udphdr *udp_pull_header(struct usernet *un, struct rx_pkt *p,
                                            const struct ipv4_info *ip)
{
    struct rx_pkt whole = *p;
    const struct udphdr *udp = rx_pull(p, sizeof(*udp));
    size_t len = udp ? ntohs(udp->len) : 0;

    if (len < sizeof(*udp) || len > whole.len) {
        un_drop(un, UDP_BAD_LENGTH, "%zu bytes claimed, %zu received", len, whole.len);
        return NULL;
    }
    /* 0 表示发送者没有算。算出来正好是 0 的，发送者会写成同样表示零的 0xffff */
    if (udp->check && un_checksum_pseudo(ip->src, ip->dst, IPPROTO_UDP, udp, len) != 0) {
        un_drop(un, UDP_BAD_CHECKSUM, "0x%04x", ntohs(udp->check));
        return NULL;
    }
    rx_trim(p, len - sizeof(*udp));
    return udp;
}

void un_udp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip)
{
    const struct udphdr *udp = udp_pull_header(un, &p, ip);
    uint16_t port;

    if (!udp)
        return;
    port = ntohs(udp->dest);
    un->counters[USERNET_UDP_RX]++;
    if (port == DHCP_SERVER_PORT && ip->dst != UN_DNS) {
        un_dhcp_input(un, p);
        return;
    }
    un_drop(un, UDP_NO_LISTENER, "to " IPV4_FMT " port %u", IPV4_ARG(ip->dst), port);
    un_icmp_unreachable(un, ip, ICMP_PORT_UNREACH);
}

void un_udp_header(struct tx_pkt *p, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport)
{
    struct udphdr *udp = tx_push(p, sizeof(*udp));

    *udp = (struct udphdr){
        .source = htons(sport),
        .dest = htons(dport),
        .len = htons((uint16_t)p->len),
    };
    udp->check = un_checksum_pseudo(src, dst, IPPROTO_UDP, udp, p->len);
    /* 首部里的 0 已经用来表示“没有算”，而 0xffff 在反码里和 0 是同一个数 */
    if (!udp->check)
        udp->check = 0xffff;
}
