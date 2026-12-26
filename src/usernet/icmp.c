/* src/usernet/icmp.c — 回答和转发 ping，生成差错消息，两种 IP 的都在这里（RFC 792、RFC 1122 3.2.2、
 * RFC 1191、RFC 4443）
 *
 * ICMP 和 ICMPv6 是两个协议，但是首部的格式一样，ping 的做法也一样。不同的是类型的编号，和 ICMPv6 的
 * 校验和多算一个伪首部。
 */
#include <errno.h>
#include <string.h>
#include <netinet/icmp6.h>
#include <linux/icmp.h>         /* 要在 glibc 的头文件之后，它们都定义 struct in6_addr */

#include "usernet/stack.h"

/* 差错消息不超过这么长，它是路上每一段都一定放得下的：IPv4 是每台主机都要能收的 576 字节，IPv6 是最小
 * 的 MTU */
#define ERROR_MAX_V4  576
#define ERROR_MAX_V6  1280

uint16_t un_icmp_checksum(struct in6_addr src, struct in6_addr dst, const void *icmp, size_t len)
{
    uint16_t sum = addr_is_v4(dst) ? 0 : un_sum_pseudo(src, dst, IPPROTO_ICMPV6, len);

    return (uint16_t)~un_sum(sum, icmp, len);
}

/* 发出一条消息，icmp 是首部，校验和由这里填。ping 的数据可以很长 */
static void icmp_output(struct usernet *un, struct in6_addr src, struct in6_addr dst,
                        struct icmphdr icmp, const void *data, size_t len)
{
    bool v4 = addr_is_v4(dst);
    uint16_t sum = v4 ? 0 : un_sum_pseudo(src, dst, IPPROTO_ICMPV6, sizeof(icmp) + len);

    icmp.checksum = 0;
    icmp.checksum = (uint16_t)~un_sum(un_sum(sum, &icmp, sizeof(icmp)), data, len);
    un_ip_output_long(un, src, dst, v4 ? IPPROTO_ICMP : IPPROTO_ICMPV6, &icmp, sizeof(icmp),
                      data, len);
}

/* ------------------------------------------------------------------ */
/* 差错消息                                                            */
/* ------------------------------------------------------------------ */

/* 出错的包在差错消息里带回去多少。发送者的内核靠它找到是哪个 socket 发的，所以至少要有 IP 首部和后面
 * 的 8 个字节，端口号在里面；带得更多方便人看 */
size_t un_icmp_quote_max(struct in6_addr dst)
{
    return (addr_is_v4(dst) ? ERROR_MAX_V4 : ERROR_MAX_V6) - un_ip_header_len(dst) -
           sizeof(struct icmphdr);
}

void un_icmp_error_output(struct usernet *un, struct in6_addr src, struct in6_addr dst,
                          uint8_t type, uint8_t code, uint32_t info, const struct rx_pkt *packet)
{
    struct icmphdr icmp = { .type = type, .code = code };
    size_t max = un_icmp_quote_max(dst);

    if (!addr_is_v4(dst))
        icmp.un.gateway = htonl(info);  /* 首部的后 4 个字节是一个数 */
    else if (type == ICMP_DEST_UNREACH && code == ICMP_FRAG_NEEDED)
        icmp.un.frag.mtu = htons(info < UINT16_MAX ? (uint16_t)info : UINT16_MAX);
    un->counters[USERNET_ICMP_ERROR_TX]++;
    icmp_output(un, src, dst, icmp, packet->data, packet->len < max ? packet->len : max);
}

/* 上层协议从 ip->packet 的哪里开始。最后一个扩展首部开头的字节就是说明协议的那个，后面是它的长度；
 * 分片首部是定长的，那个字节是保留的 0 */
static size_t upper_at(const struct ip_info *ip)
{
    const uint8_t *packet = ip->packet.data;

    if (addr_is_v4(ip->dst))
        return (packet[0] & 15) * 4u;
    if (ip->protocol_at == IPV6_NEXT_HEADER_AT)
        return IPV6_HEADER_LEN;
    return ip->protocol_at + 8u + packet[ip->protocol_at + 1] * 8u;
}

/* ip 本身是不是一条差错消息。不能对它再报错，否则两台主机可以没完没了地互相报错。看不出来的当作是 */
static bool is_icmp_error(const struct ip_info *ip)
{
    bool v4 = addr_is_v4(ip->dst);
    uint8_t type;

    if (ip->protocol != (v4 ? IPPROTO_ICMP : IPPROTO_ICMPV6))
        return false;
    if (ip->packet.len <= upper_at(ip))
        return true;
    type = ip->packet.data[upper_at(ip)];
    if (!v4)
        return !(type & ICMP6_INFOMSG_MASK);
    return type == ICMP_DEST_UNREACH || type == ICMP_SOURCE_QUENCH || type == ICMP_REDIRECT ||
           type == ICMP_TIME_EXCEEDED || type == ICMP_PARAMETERPROB;
}

void un_ip_error(struct usernet *un, const struct ip_info *ip, enum un_error why, uint32_t info)
{
    static const struct {
        uint8_t type4, code4, type6, code6;
    } messages[] = {
        [UN_ERR_NO_ROUTE] = { ICMP_DEST_UNREACH, ICMP_NET_UNREACH,
                              ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_NOROUTE },
        [UN_ERR_HOST] = { ICMP_DEST_UNREACH, ICMP_HOST_UNREACH,
                          ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_ADDR },
        [UN_ERR_PROHIBITED] = { ICMP_DEST_UNREACH, ICMP_PKT_FILTERED,
                                ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_ADMIN },
        [UN_ERR_PORT] = { ICMP_DEST_UNREACH, ICMP_PORT_UNREACH,
                          ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_NOPORT },
        [UN_ERR_PROTOCOL] = { ICMP_DEST_UNREACH, ICMP_PROT_UNREACH,
                              ICMP6_PARAM_PROB, ICMP6_PARAMPROB_NEXTHEADER },
        [UN_ERR_TOO_BIG] = { ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED, ICMP6_PACKET_TOO_BIG, 0 },
        [UN_ERR_TTL] = { ICMP_TIME_EXCEEDED, ICMP_EXC_TTL,
                         ICMP6_TIME_EXCEEDED, ICMP6_TIME_EXCEED_TRANSIT },
        [UN_ERR_REASSEMBLY] = { ICMP_TIME_EXCEEDED, ICMP_EXC_FRAGTIME,
                                ICMP6_TIME_EXCEEDED, ICMP6_TIME_EXCEED_REASSEMBLY },
        [UN_ERR_SCOPE] = { 0, 0, ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_BEYONDSCOPE },
        [UN_ERR_HEADER] = { 0, 0, ICMP6_PARAM_PROB, ICMP6_PARAMPROB_HEADER },
        [UN_ERR_OPTION] = { 0, 0, ICMP6_PARAM_PROB, ICMP6_PARAMPROB_OPTION },
    };
    bool v4 = addr_is_v4(ip->dst);
    struct in6_addr from;

    /* 对发给一组主机的包报错，会让一个包引来每台主机的一个回应。不认识的选项例外：选项自己说了要回应
     * 才会到这里 */
    if ((un_is_group(ip->dst) && why != UN_ERR_OPTION) || !un_is_peer(ip->src) || is_icmp_error(ip))
        return;
    /* 发给这台主机的包由收包的那个地址报告；别的由网关报告，它是路上的一台路由器，不能冒充目的主机 */
    from = un_is_local(ip->dst) ? ip->dst : un_gateway_for(ip->src);
    un_icmp_error_output(un, from, ip->src, v4 ? messages[why].type4 : messages[why].type6,
                         v4 ? messages[why].code4 : messages[why].code6, info, &ip->packet);
}

void un_ip_error_errno(struct usernet *un, const struct ip_info *ip, int err, uint32_t mtu)
{
    switch (err) {
    case -EMSGSIZE:
        un_ip_error(un, ip, UN_ERR_TOO_BIG, mtu);
        break;
    case -ENETUNREACH:
    case -EADDRNOTAVAIL:        /* host 关掉了 IPv6：没有路由，也没有能当源地址的地址，先报后一样 */
        un_ip_error(un, ip, UN_ERR_NO_ROUTE, 0);
        break;
    case -EHOSTUNREACH:
        un_ip_error(un, ip, UN_ERR_HOST, 0);
        break;
    case -EACCES:               /* 广播地址，或者路由表里写着 prohibit */
    case -EPERM:                /* 被防火墙拦下 */
        un_ip_error(un, ip, UN_ERR_PROHIBITED, 0);
        break;
    default:                    /* 例如发送缓冲满了：和路上丢了一样，不报告 */
        break;
    }
}

/* ------------------------------------------------------------------ */
/* ping                                                                */
/* ------------------------------------------------------------------ */

void un_icmp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    bool v4 = addr_is_v4(ip->dst);
    struct rx_pkt whole = p;
    const struct icmphdr *icmp = rx_pull(&p, sizeof(*icmp));

    if (!icmp) {
        un_drop(un, ICMP_BAD_LENGTH, "%zu bytes", whole.len);
        return;
    }
    /* 和 IP 首部不同，ICMP 的校验和连数据一起算 */
    if (un_icmp_checksum(ip->src, ip->dst, whole.data, whole.len) != 0) {
        un_drop(un, ICMP_BAD_CHECKSUM, "0x%04x", ntohs(icmp->checksum));
        return;
    }
    if (!v4 && icmp->type >= ND_ROUTER_SOLICIT && icmp->type <= ND_REDIRECT) {
        un_ndp_input(un, whole, ip);
        return;
    }
    /* guest 报告的差错（例如回包到的时候程序已经退出）送不出去：非特权的 socket 只能发 ping */
    if (icmp->type != (v4 ? ICMP_ECHO : ICMP6_ECHO_REQUEST) || icmp->code) {
        un_drop(un, ICMP_UNKNOWN_TYPE, "type %u code %u", icmp->type, icmp->code);
        return;
    }
    /* IPv4 的广播 ping 不回答，那是放大攻击的老办法。IPv6 的组播 ping 出不了这根网线，要回答（RFC 4443
     * 4.2），“ping ff02::1”是找出网上有谁的常用办法 */
    if (un_is_group(ip->dst) && (v4 || !un_is_peer(ip->src))) {
        un_drop(un, ICMP_BROADCAST, "from %s", ADDR_TEXT(ip->src));
        return;
    }
    if (un_is_outside(ip->dst)) {
        un_flow_output(un, ip, ntohs(icmp->un.echo.id), 0, &whole);
        return;
    }
    /* 标识、序号和数据原样送回：发送方用标识找到是哪个 ping 进程，用序号对上是哪一次，有的还会
     * 把发送时间放在数据里、或者逐字节比较数据 */
    un->counters[USERNET_ICMP_ECHO]++;
    icmp_output(un, un_is_group(ip->dst) ? un_gateway_for(ip->src) : ip->dst, ip->src,
                (struct icmphdr){ .type = v4 ? ICMP_ECHOREPLY : ICMP6_ECHO_REPLY,
                                  .un.echo = icmp->un.echo },
                p.data, p.len);
}

void un_icmp_from_host(struct usernet *un, const struct usernet_flow *f, struct in6_addr src,
                       const struct usernet_dgram *d)
{
    uint8_t type = addr_is_v4(f->guest) ? ICMP_ECHOREPLY : ICMP6_ECHO_REPLY;
    struct rx_pkt p = { .data = d->data, .len = d->len };
    const struct icmphdr *icmp = rx_pull(&p, sizeof(*icmp));
    struct icmphdr reply = { .type = type, .un.echo.id = htons(f->id) };

    if (!icmp || icmp->type != type) {
        un_drop(un, FLOW_BAD_DATA, "%zu bytes are no echo reply", d->len);
        return;
    }
    /* 标识不能照抄，host 的内核把它换成了给这个 socket 分配的 */
    reply.un.echo.sequence = icmp->un.echo.sequence;
    un->counters[USERNET_FLOW_RX]++;
    icmp_output(un, src, f->guest, reply, p.data, p.len);
}
