/* src/usernet/ip.c — 两种 IP 共同的部分：把包交给上层，替上层发送（RFC 1122 3.2.1、RFC 8200）
 *
 * TCP、UDP、ping 和流只经过这里收发。包用哪一种 IP，看地址就知道；和格式有关的在 ipv4.c 和 ipv6.c。
 */
#include <string.h>

#include "usernet/stack.h"

#define FRAGMENT_HEADER_LEN  8          /* IPv6 的分片首部。IPv4 的写在 IP 首部里 */

/* ------------------------------------------------------------------ */
/* 接收                                                                */
/* ------------------------------------------------------------------ */

bool un_ip_check(struct usernet *un, const struct ip_info *ip, bool group)
{
    bool nobody = addr_is_none(ip->src) || addr_equal(ip->src, addr_v4(INADDR_ANY));

    /* 还没有得到地址的主机只能发给一组主机：没有人能单独回答它（RFC 1122 3.2.1.3 (a)、RFC 4291
     * 2.5.2）。除此以外必须是一台主机，因为回应要送回去：是一组主机的话一个包能引来一群回应，是这台
     * 主机自己的话回应送给了自己 */
    if (!un_is_peer(ip->src) && !(nobody && un_is_group(ip->dst))) {
        un_drop(un, IP_BAD_SOURCE, "%s", ADDR_TEXT(ip->src));
        return false;
    }
    /* 发给同一网络里别的主机的不转发：它们本来就能直接收到 */
    if (!un_is_local(ip->dst) && !un_in_group(ip->dst) && !un_is_outside(ip->dst)) {
        un_drop(un, IP_NOT_FOR_US, "to %s", ADDR_TEXT(ip->dst));
        return false;
    }
    /* 好些主机都会收到这一帧，地址却只写了一台，多半是发错了。RFC 1122 3.3.6 要求丢掉，否则上层看到
     * 单播地址就会回应 */
    if (group && !un_is_group(ip->dst)) {
        un_drop(un, IP_LINK_GROUP, "to %s", ADDR_TEXT(ip->dst));
        return false;
    }
    /* 链路本地的地址出了这根网线就不知道是谁了，回答回不来（RFC 4007 第 9 节） */
    if (un_is_link_local(ip->src) && un_is_outside(ip->dst)) {
        un_drop(un, IP_BAD_SOURCE, "%s to %s", ADDR_TEXT(ip->src), ADDR_TEXT(ip->dst));
        un_ip_error(un, ip, UN_ERR_SCOPE, 0);
        return false;
    }
    return true;
}

void un_ip_deliver(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    bool outside = un_is_outside(ip->dst), v4 = addr_is_v4(ip->dst);

    un->counters[v4 ? USERNET_IPV4_RX : USERNET_IPV6_RX]++;
    /* 转发要把 TTL 减一，减到 0 就到此为止。traceroute 靠这个回应认出第一台路由器。发给这台主机
     * 自己的不经过转发，TTL 是多少都收 */
    if (outside && ip->ttl <= 1) {
        un_drop(un, IP_TTL_EXPIRED, "to %s", ADDR_TEXT(ip->dst));
        un_ip_error(un, ip, UN_ERR_TTL, 0);
        return;
    }
    if (ip->protocol == IPPROTO_UDP) {
        un_udp_input(un, p, ip);
    } else if (ip->protocol == IPPROTO_TCP) {
        un_tcp_input(un, p, ip);
    } else if (ip->protocol == (v4 ? IPPROTO_ICMP : IPPROTO_ICMPV6)) {
        un_icmp_input(un, p, ip);
    } else {
        un_drop(un, IP_UNKNOWN_PROTO, "%u", ip->protocol);
        /* “不认识这个协议”只有目的主机能说；网关能说的是它不放行 */
        if (outside)
            un_ip_error(un, ip, UN_ERR_PROHIBITED, 0);
        else
            un_ip_error(un, ip, UN_ERR_PROTOCOL, ip->protocol_at);
    }
}

void un_ip_reassembled(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    struct ip_info info = *ip;

    if (addr_is_v4(ip->dst))
        un_ip_deliver(un, p, ip);
    else
        un_ipv6_upper(un, p, &info, true);
}

/* ------------------------------------------------------------------ */
/* 发送                                                                */
/* ------------------------------------------------------------------ */

size_t un_ip_header_len(struct in6_addr dst)
{
    return addr_is_v4(dst) ? IPV4_HEADER_LEN : IPV6_HEADER_LEN;
}

/* 首部里的长度字段是 16 位，IPv4 的把首部也算进去，IPv6 的不算 */
size_t un_ip_data_max(struct in6_addr dst)
{
    return addr_is_v4(dst) ? UINT16_MAX - IPV4_HEADER_LEN : UINT16_MAX;
}

void un_ip_header(struct tx_pkt *p, struct in6_addr src, struct in6_addr dst, uint8_t protocol)
{
    const struct ip_info ip = {
        .src = src, .dst = dst, .protocol = protocol, .ttl = UN_DEFAULT_TTL,
    };
    size_t len = p->len;

    /* 标识只在分片时有用（RFC 6864 4.1），所以填 0 */
    if (addr_is_v4(dst))
        un_ipv4_fill(tx_push(p, IPV4_HEADER_LEN), &ip, 0, IPV4_DF, len);
    else
        un_ipv6_fill(tx_push(p, IPV6_HEADER_LEN), &ip, len);
}

bool un_ip_output(struct usernet *un, struct tx_pkt *p, struct in6_addr src, struct in6_addr dst,
                  uint8_t protocol)
{
    un_ip_header(p, src, dst, protocol);
    return un_neigh_output(un, p, dst);
}

/* 从整个包的 first 处开始的一片 */
static void output_fragment(struct usernet *un, struct tx_pkt *p, const struct ip_info *ip,
                            uint32_t id, size_t first, bool more)
{
    struct ip_info outer = *ip;
    size_t len = p->len;

    if (addr_is_v4(ip->dst)) {
        un_ipv4_fill(tx_push(p, IPV4_HEADER_LEN), ip, (uint16_t)id,
                     (uint16_t)(first / 8 | (more ? IPV4_MF : 0)), len);
    } else {
        un_ipv6_push_fragment(p, ip->protocol, id, first, more);
        outer.protocol = IPPROTO_FRAGMENT;
        len = p->len;
        un_ipv6_fill(tx_push(p, IPV6_HEADER_LEN), &outer, len);
    }
    un->counters[USERNET_FRAG_TX]++;
    un_neigh_output(un, p, ip->dst);
}

/* 把 hdr 后面接着 data 这串字节里从 off 起的 n 个加到 p 末尾 */
static void append_part(struct tx_pkt *p, const uint8_t *hdr, size_t hdr_len, const uint8_t *data,
                        size_t off, size_t n)
{
    size_t from_hdr = off < hdr_len ? hdr_len - off : 0;

    if (from_hdr > n)
        from_hdr = n;
    if (from_hdr)
        memcpy(tx_append(p, from_hdr), hdr + off, from_hdr);
    if (n > from_hdr)
        memcpy(tx_append(p, n - from_hdr), data + off + from_hdr - hdr_len, n - from_hdr);
}

void un_ip_output_long(struct usernet *un, struct in6_addr src, struct in6_addr dst,
                       uint8_t protocol, const void *hdr, size_t hdr_len, const void *data,
                       size_t data_len)
{
    const struct ip_info ip = {
        .src = src, .dst = dst, .protocol = protocol, .ttl = UN_DEFAULT_TTL,
    };
    /* 片偏移以 8 字节为单位，除了最后一片，每片的长度都要是 8 的倍数 */
    const size_t max = (un_ip_room(dst) - (addr_is_v4(dst) ? 0 : FRAGMENT_HEADER_LEN)) & ~(size_t)7;
    size_t total = hdr_len + data_len, off, n;
    struct tx_pkt p;
    uint32_t id;

    if (total <= un_ip_room(dst)) {
        tx_init(&p);
        append_part(&p, hdr, hdr_len, data, 0, total);
        un_ip_output(un, &p, src, dst, protocol);
        return;
    }
    id = un->next_ip_id++;
    for (off = 0; off < total; off += n) {
        bool last = total - off <= max;

        n = last ? total - off : max;
        tx_init(&p);
        append_part(&p, hdr, hdr_len, data, off, n);
        output_fragment(un, &p, &ip, id, off, !last);
    }
}

/* ------------------------------------------------------------------ */
/* 上层的校验和                                                        */
/* ------------------------------------------------------------------ */

uint16_t un_sum_pseudo(struct in6_addr src, struct in6_addr dst, uint8_t protocol, size_t len)
{
    /* IPv6 的伪首部里长度和协议各占 32 位，IPv4 的各占 16 位。它们都不超过 16 位，多出来的 0 不影响
     * 和，所以两种只有地址的长短不同 */
    const uint16_t rest[2] = { htons((uint16_t)len), htons(protocol) };
    const size_t at = addr_is_v4(src) ? 12 : 0;
    uint16_t sum = un_sum(0, rest, sizeof(rest));

    sum = un_sum(sum, src.s6_addr + at, sizeof(src) - at);
    return un_sum(sum, dst.s6_addr + at, sizeof(dst) - at);
}
