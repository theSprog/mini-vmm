/* src/usernet/icmp.c — 回答和转发 ping，生成差错消息（RFC 792、RFC 1122 3.2.2、RFC 1191） */
#include <errno.h>
#include <string.h>
#include <arpa/inet.h>
#include <linux/icmp.h>

#include "usernet/stack.h"

/* 出错的包在差错消息里带回去多少。发送者的内核靠它找到是哪个 socket 发的，所以至少要有 IP 首部
 * 和后面的 8 个字节，端口号在里面；带得更多方便人看。整个差错消息不超过每台主机都一定能收的
 * 576 字节 */
#define ICMP_QUOTE_MAX  (576 - sizeof(struct iphdr) - sizeof(struct icmphdr))

/* 发出一条消息，icmp 是首部，校验和由这里填。ping 的数据可以很长 */
static void icmp_output(struct usernet *un, uint32_t src, uint32_t dst, struct icmphdr icmp,
                        const void *data, size_t len)
{
    icmp.checksum = 0;
    icmp.checksum = (uint16_t)~un_sum(un_sum(0, &icmp, sizeof(icmp)), data, len);
    un_ipv4_output_long(un, src, dst, IPPROTO_ICMP, &icmp, sizeof(icmp), data, len);
}

/* ------------------------------------------------------------------ */
/* 差错消息                                                            */
/* ------------------------------------------------------------------ */

void un_icmp_error_output(struct usernet *un, uint32_t src, uint32_t dst, uint8_t type,
                          uint8_t code, uint16_t mtu, const struct rx_pkt *packet)
{
    struct icmphdr icmp = { .type = type, .code = code };

    if (type == ICMP_DEST_UNREACH && code == ICMP_FRAG_NEEDED)
        icmp.un.frag.mtu = htons(mtu);
    un->counters[USERNET_ICMP_ERROR_TX]++;
    icmp_output(un, src, dst, icmp, packet->data,
                packet->len < ICMP_QUOTE_MAX ? packet->len : ICMP_QUOTE_MAX);
}

/* packet 本身是不是一条差错消息。不能对它再报错，否则两台主机可以没完没了地互相报错 */
static bool is_icmp_error(const struct ipv4_info *ip)
{
    size_t hdr_len = (ip->packet.data[0] & 15) * 4u;
    uint8_t type;

    if (ip->protocol != IPPROTO_ICMP || ip->packet.len <= hdr_len)
        return false;
    type = ip->packet.data[hdr_len];
    return type == ICMP_DEST_UNREACH || type == ICMP_SOURCE_QUENCH || type == ICMP_REDIRECT ||
           type == ICMP_TIME_EXCEEDED || type == ICMP_PARAMETERPROB;
}

void un_icmp_error(struct usernet *un, const struct ipv4_info *ip, uint8_t type, uint8_t code,
                   uint16_t mtu)
{
    /* 对广播的包报错，会让一个包引来网络里每台主机的一个回应（RFC 1122 3.2.2） */
    if (un_is_broadcast(ip->dst) || is_icmp_error(ip))
        return;
    /* 发给这台主机的包由收包的那个地址报告；要转发出去的由网关报告，它是路上的一台路由器，不能
     * 冒充目的主机 */
    un_icmp_error_output(un, un_is_outside(ip->dst) ? UN_GATEWAY : ip->dst, ip->src, type, code,
                         mtu, &ip->packet);
}

void un_icmp_error_errno(struct usernet *un, const struct ipv4_info *ip, int err, uint16_t mtu)
{
    switch (err) {
    case -EMSGSIZE:
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED, mtu);
        break;
    case -ENETUNREACH:
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_NET_UNREACH, 0);
        break;
    case -EHOSTUNREACH:
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_HOST_UNREACH, 0);
        break;
    case -EACCES:               /* 广播地址，或者路由表里写着 prohibit */
    case -EPERM:                /* 被防火墙拦下 */
        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PKT_FILTERED, 0);
        break;
    default:                    /* 例如发送缓冲满了：和路上丢了一样，不报告 */
        break;
    }
}

/* ------------------------------------------------------------------ */
/* ping                                                                */
/* ------------------------------------------------------------------ */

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
    /* guest 报告的差错（例如回包到的时候程序已经退出）送不出去：非特权的 socket 只能发 ping */
    if (icmp->type != ICMP_ECHO || icmp->code) {
        un_drop(un, ICMP_UNKNOWN_TYPE, "type %u code %u", icmp->type, icmp->code);
        return;
    }
    if (un_is_broadcast(ip->dst)) {
        un_drop(un, ICMP_BROADCAST, "from " IPV4_FMT, IPV4_ARG(ip->src));
        return;
    }
    if (!un_is_local(ip->dst)) {
        un_flow_output(un, ip, ntohs(icmp->un.echo.id), 0, &whole);
        return;
    }
    /* 标识、序号和数据原样送回：发送方用标识找到是哪个 ping 进程，用序号对上是哪一次，有的还会
     * 把发送时间放在数据里、或者逐字节比较数据 */
    un->counters[USERNET_ICMP_ECHO]++;
    icmp_output(un, ip->dst, ip->src,
                (struct icmphdr){ .type = ICMP_ECHOREPLY, .un.echo = icmp->un.echo },
                p.data, p.len);
}

void un_icmp_from_host(struct usernet *un, const struct usernet_flow *f, uint32_t src,
                       const struct usernet_dgram *d)
{
    struct rx_pkt p = { .data = d->data, .len = d->len };
    const struct icmphdr *icmp = rx_pull(&p, sizeof(*icmp));
    struct icmphdr reply = { .type = ICMP_ECHOREPLY, .un.echo.id = htons(f->id) };

    if (!icmp || icmp->type != ICMP_ECHOREPLY) {
        un_drop(un, FLOW_BAD_DATA, "%zu bytes are no echo reply", d->len);
        return;
    }
    /* 标识不能照抄，host 的内核把它换成了给这个 socket 分配的 */
    reply.un.echo.sequence = icmp->un.echo.sequence;
    un->counters[USERNET_FLOW_RX]++;
    icmp_output(un, src, f->guest, reply, p.data, p.len);
}
