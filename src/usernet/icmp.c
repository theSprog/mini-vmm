/* src/usernet/icmp.c — 回答 ping（RFC 792、RFC 1122 3.2.2.6） */
#include <string.h>
#include <arpa/inet.h>
#include <linux/icmp.h>

#include "usernet/stack.h"

/* 标识、序号和数据原样送回：发送方用标识找到是哪个 ping 进程，用序号对上是哪一次，有的还会把
 * 发送时间放在数据里、或者逐字节比较数据 */
static void icmp_echo_reply(struct usernet *un, const struct icmphdr *request,
                            const struct rx_pkt *data, uint32_t dst)
{
    struct tx_pkt p;
    struct icmphdr *reply;

    tx_init(&p);
    reply = tx_append(&p, sizeof(*reply));
    *reply = (struct icmphdr){ .type = ICMP_ECHOREPLY, .un.echo = request->un.echo };
    memcpy(tx_append(&p, data->len), data->data, data->len);
    reply->checksum = un_checksum(p.data, p.len);
    un->counters[USERNET_ICMP_ECHO]++;
    un_ipv4_output(un, &p, dst, IPPROTO_ICMP);
}

void un_icmp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip)
{
    struct rx_pkt whole = p;
    const struct icmphdr *icmp = rx_pull(&p, sizeof(*icmp));

    if (!icmp) {
        un_drop(un, ICMP_BAD_LENGTH, "%zu bytes", whole.len);
        return;
    }
    /* 和 IP 首部不同，ICMP 的校验和连数据一起算 */
    if (un_checksum(whole.data, whole.len) != 0) {
        un_drop(un, ICMP_BAD_CHECKSUM, "0x%04x", ntohs(icmp->checksum));
        return;
    }
    if (icmp->type != ICMP_ECHO) {
        un_drop(un, ICMP_UNKNOWN_TYPE, "%u", icmp->type);
        return;
    }
    if (ip->dst != UN_GATEWAY) {
        un_drop(un, ICMP_BROADCAST, "from " IPV4_FMT, IPV4_ARG(ip->src));
        return;
    }
    icmp_echo_reply(un, icmp, &p, ip->src);
}
