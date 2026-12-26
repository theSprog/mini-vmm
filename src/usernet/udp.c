/* src/usernet/udp.c — UDP 首部，把包交给目的端口上的服务或者一条流（RFC 768、RFC 1122 4.1） */
#include <string.h>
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
    if (udp->check &&
        un_sum(un_sum_pseudo(ip->src, ip->dst, IPPROTO_UDP, len), udp, len) != 0xffff) {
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
    if (port == DHCP_SERVER_PORT && (ip->dst == UN_GATEWAY || un_is_broadcast(ip->dst))) {
        un_dhcp_input(un, p);
        return;
    }
    if (un_is_broadcast(ip->dst) || (ip->dst == UN_DNS && port != DNS_PORT)) {
        un_drop(un, UDP_NO_LISTENER, "to " IPV4_FMT " port %u", IPV4_ARG(ip->dst), port);
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, 0);
        return;
    }
    un_flow_output(un, ip, ntohs(udp->source), port, &p);
}

/* 首部后面接着 data */
static struct udphdr udp_header(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                                const void *data, size_t len)
{
    size_t total = sizeof(struct udphdr) + len;
    struct udphdr udp = {
        .source = htons(sport),
        .dest = htons(dport),
        .len = htons((uint16_t)total),
    };
    uint16_t sum = un_sum_pseudo(src, dst, IPPROTO_UDP, total);

    udp.check = (uint16_t)~un_sum(un_sum(sum, &udp, sizeof(udp)), data, len);
    /* 首部里的 0 已经用来表示“没有算”，而 0xffff 在反码里和 0 是同一个数 */
    if (!udp.check)
        udp.check = 0xffff;
    return udp;
}

void un_udp_header(struct tx_pkt *p, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport)
{
    struct udphdr udp = udp_header(src, sport, dst, dport, p->data, p->len);

    memcpy(tx_push(p, sizeof(udp)), &udp, sizeof(udp));
}

void un_udp_from_host(struct usernet *un, const struct usernet_flow *f, uint32_t src,
                      const struct usernet_dgram *d)
{
    struct udphdr udp = udp_header(src, d->port, f->guest, f->id, d->data, d->len);

    un->counters[USERNET_FLOW_RX]++;
    un_ipv4_output_long(un, src, f->guest, IPPROTO_UDP, &udp, sizeof(udp), d->data, d->len);
}
