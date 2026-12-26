/* src/usernet/icmp.c — 回答 ping，报告送不到的包（RFC 792、RFC 1122 3.2.2） */
#include <string.h>
#include <arpa/inet.h>
#include <linux/icmp.h>
#include <linux/ip.h>

#include "usernet/stack.h"

/* 出错的包在差错消息里带回去多少。发送者的内核靠它找到是哪个 socket 发的，所以至少要有 IP 首部
 * 和后面的 8 个字节，端口号在里面；带得更多方便人看。整个差错消息不超过每台主机都一定能收的
 * 576 字节 */
#define ICMP_QUOTE_MAX  (576 - sizeof(struct iphdr) - sizeof(struct icmphdr))

/* 标识、序号和数据原样送回：发送方用标识找到是哪个 ping 进程，用序号对上是哪一次，有的还会把
 * 发送时间放在数据里、或者逐字节比较数据 */
static void icmp_echo_reply(struct usernet *un, const struct icmphdr *request,
                            const struct rx_pkt *data, const struct ipv4_info *ip)
{
    struct tx_pkt p;
    struct icmphdr *reply;

    tx_init(&p);
    reply = tx_append(&p, sizeof(*reply));
    *reply = (struct icmphdr){ .type = ICMP_ECHOREPLY, .un.echo = request->un.echo };
    memcpy(tx_append(&p, data->len), data->data, data->len);
    reply->checksum = un_checksum(p.data, p.len);
    un->counters[USERNET_ICMP_ECHO]++;
    un_ipv4_output(un, &p, ip->dst, ip->src, IPPROTO_ICMP);
}

void un_icmp_unreachable(struct usernet *un, const struct ipv4_info *ip, uint8_t code)
{
    size_t quote = ip->packet.len < ICMP_QUOTE_MAX ? ip->packet.len : ICMP_QUOTE_MAX;
    struct tx_pkt p;
    struct icmphdr *icmp;

    /* 对广播的包报错，会让一个包引来网络里每台主机的一个回应（RFC 1122 3.2.2） */
    if (un_is_broadcast(ip->dst))
        return;
    tx_init(&p);
    icmp = tx_append(&p, sizeof(*icmp));
    *icmp = (struct icmphdr){ .type = ICMP_DEST_UNREACH, .code = code };
    memcpy(tx_append(&p, quote), ip->packet.data, quote);
    icmp->checksum = un_checksum(p.data, p.len);
    un_ipv4_output(un, &p, ip->dst, ip->src, IPPROTO_ICMP);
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
    if (un_is_broadcast(ip->dst)) {
        un_drop(un, ICMP_BROADCAST, "from " IPV4_FMT, IPV4_ARG(ip->src));
        return;
    }
    icmp_echo_reply(un, icmp, &p, ip);
}
