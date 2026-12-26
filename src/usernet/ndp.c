/* src/usernet/ndp.c — IPv6 的邻居发现：找 MAC 地址，给 guest 地址和默认路由（RFC 4861、RFC 4862）
 *
 * 同一族 ICMPv6 消息做了 IPv4 里几个协议分头做的事：
 *
 *   邻居请求和通告（NS、NA）   代替 ARP。发送者没有地址的邻居请求是在做重复地址检测：它想用这个地址，
 *                              先问有没有人在用，没有人回答才用
 *   路由请求和通告（RS、RA）   代替 DHCP。通告里有这个网络的前缀，guest 自己把后一半补上，还有默认
 *                              路由和 DNS 服务器。没有谁记着哪个地址给了谁，所以也没有租约
 *
 * 消息都带着 hop limit 255：转发一次就会减一，所以收到的还是 255 就证明发送者在同一根网线上，不需要
 * 别的手段来挡住外面的人冒充。
 */
#include <string.h>
#include <netinet/icmp6.h>

#include "usernet/stack.h"

#define NDP_HOP_LIMIT  255

/* 路由通告多久发一次，和里面各样东西的有效期。收到通告 guest 就重新计时，有效期是间隔的几倍，丢掉一两
 * 个也没有关系（RFC 4861 6.2.1 建议 3 倍）。那里还要求间隔随机，免得一条链路上的几台路由器碰巧总在
 * 同一时刻发送；这里只有一台 */
#define RA_INTERVAL_MS       600000
#define RA_LIFETIME_S        1800
#define PREFIX_LIFETIME_S    86400

/* <netinet/icmp6.h> 里没有它（RFC 8106 5.1） */
#define ND_OPT_RDNSS  25
struct nd_opt_rdnss {
    uint8_t         type, len;
    uint16_t        reserved;
    uint32_t        lifetime;
    struct in6_addr server;
};

/* 带着一个 MAC 地址的选项，正好 8 字节 */
struct nd_opt_mac {
    uint8_t type, len;
    uint8_t mac[ETH_ALEN];
};

/* ------------------------------------------------------------------ */
/* 发送                                                                */
/* ------------------------------------------------------------------ */

static void put_mac_option(struct tx_pkt *p, uint8_t type)
{
    struct nd_opt_mac *o = tx_append(p, sizeof(*o));

    o->type = type;
    o->len = 1;                 /* 单位 8 字节，下面几个选项也是 */
    memcpy(o->mac, un_gateway_mac, ETH_ALEN);
}

/* p 里是一条校验和为 0 的消息。mac 是 NULL 时按 dst 去找 */
static void ndp_send(struct usernet *un, struct tx_pkt *p, struct in6_addr src,
                     struct in6_addr dst, const uint8_t *mac)
{
    /* 组播地址的 MAC 由它的最后 4 个字节决定（RFC 2464 第 7 节） */
    const uint8_t group_mac[ETH_ALEN] = {
        0x33, 0x33, dst.s6_addr[12], dst.s6_addr[13], dst.s6_addr[14], dst.s6_addr[15],
    };
    const struct ip_info ip = {
        .src = src, .dst = dst, .protocol = IPPROTO_ICMPV6, .ttl = NDP_HOP_LIMIT,
    };
    struct icmp6_hdr *icmp = (struct icmp6_hdr *)p->data;
    size_t len = p->len;

    icmp->icmp6_cksum = un_icmp_checksum(src, dst, icmp, len);
    un_ipv6_fill(tx_push(p, IPV6_HEADER_LEN), &ip, len);
    if (un_is_group(dst))
        mac = group_mac;
    if (mac)
        un_eth_output(un, p, mac, ETH_P_IPV6);
    else
        un_neigh_output(un, p, dst);
}

void un_ndp_ask(struct usernet *un, struct in6_addr ip, const uint8_t *mac)
{
    struct tx_pkt p;

    tx_init(&p);
    *(struct nd_neighbor_solicit *)tx_append(&p, sizeof(struct nd_neighbor_solicit)) =
        (struct nd_neighbor_solicit){
            .nd_ns_hdr.icmp6_type = ND_NEIGHBOR_SOLICIT, .nd_ns_target = ip,
        };
    put_mac_option(&p, ND_OPT_SOURCE_LINKADDR);
    ndp_send(un, &p, un_gateway_for(ip), mac ? ip : un_solicited_node(ip), mac);
}

/* 告诉问的人（没有地址时告诉所有人），target 在这里 */
static void advertise_neighbor(struct usernet *un, struct in6_addr target, struct in6_addr to)
{
    bool probe = addr_is_none(to);
    struct tx_pkt p;

    tx_init(&p);
    *(struct nd_neighbor_advert *)tx_append(&p, sizeof(struct nd_neighbor_advert)) =
        (struct nd_neighbor_advert){
            .nd_na_hdr.icmp6_type = ND_NEIGHBOR_ADVERT,
            .nd_na_flags_reserved = ND_NA_FLAG_ROUTER | ND_NA_FLAG_OVERRIDE |
                                    (probe ? 0 : ND_NA_FLAG_SOLICITED),
            .nd_na_target = target,
        };
    put_mac_option(&p, ND_OPT_TARGET_LINKADDR);
    ndp_send(un, &p, target, probe ? un_all_nodes6 : to, NULL);
}

static void advertise_router(struct usernet *un, struct in6_addr to)
{
    struct nd_router_advert *ra;
    struct tx_pkt p;

    tx_init(&p);
    ra = tx_append(&p, sizeof(*ra));
    /* 不置 M 和 O 标志：没有 DHCPv6，地址和 DNS 服务器都在这条消息里。首部后面的 4 个字节是一个联合体，
     * 这两个字段是它的不同成员，写在同一个初始化式里的话，后一个会把前一个清零 */
    *ra = (struct nd_router_advert){ .nd_ra_type = ND_ROUTER_ADVERT };
    ra->nd_ra_curhoplimit = UN_DEFAULT_TTL;
    ra->nd_ra_router_lifetime = htons(RA_LIFETIME_S);
    put_mac_option(&p, ND_OPT_SOURCE_LINKADDR);
    *(struct nd_opt_mtu *)tx_append(&p, sizeof(struct nd_opt_mtu)) = (struct nd_opt_mtu){
        .nd_opt_mtu_type = ND_OPT_MTU, .nd_opt_mtu_len = 1, .nd_opt_mtu_mtu = htonl(UN_MTU),
    };
    *(struct nd_opt_prefix_info *)tx_append(&p, sizeof(struct nd_opt_prefix_info)) =
        (struct nd_opt_prefix_info){
            .nd_opt_pi_type = ND_OPT_PREFIX_INFORMATION, .nd_opt_pi_len = 4,
            .nd_opt_pi_prefix_len = UN_PREFIX6_BITS,
            /* 这一段里的主机就在网线上，而且可以从里面取地址 */
            .nd_opt_pi_flags_reserved = ND_OPT_PI_FLAG_ONLINK | ND_OPT_PI_FLAG_AUTO,
            .nd_opt_pi_valid_time = htonl(PREFIX_LIFETIME_S),
            .nd_opt_pi_preferred_time = htonl(PREFIX_LIFETIME_S),
            .nd_opt_pi_prefix = un_prefix6,
        };
    *(struct nd_opt_rdnss *)tx_append(&p, sizeof(struct nd_opt_rdnss)) = (struct nd_opt_rdnss){
        .type = ND_OPT_RDNSS, .len = 3, .lifetime = htonl(RA_LIFETIME_S), .server = un_dns6,
    };
    un->counters[USERNET_NDP_ADVERTISED]++;
    ndp_send(un, &p, un_link_local6, to, NULL);
}

/* ------------------------------------------------------------------ */
/* 接收                                                                */
/* ------------------------------------------------------------------ */

/* 在选项里找 type 这一种，把里面的 MAC 地址给 *mac，没有就是 NULL。返回 false 表示选项的格式不对，
 * 整条消息都不能要：长度为 0 的选项会让这个循环走不下去 */
static bool find_mac(struct rx_pkt options, uint8_t type, const uint8_t **mac)
{
    *mac = NULL;
    while (options.len) {
        const uint8_t *o = options.data;
        size_t len = options.len >= 2 ? o[1] * 8u : 0;

        if (!len || !rx_pull(&options, len))
            return false;
        if (o[0] == type)
            *mac = o + 2;
    }
    /* 组播地址不是一台主机的 */
    return !*mac || !(**mac & 1);
}

/* 三种消息共同的检查（RFC 4861 6.1.1、7.1.1、7.1.2），然后把固定的部分取走 len 个字节 */
static const void *ndp_pull(struct rx_pkt *p, size_t len, const struct ip_info *ip,
                            uint8_t mac_option, const uint8_t **mac)
{
    const struct icmp6_hdr *icmp = rx_pull(p, len);

    if (!icmp || icmp->icmp6_code || ip->ttl != NDP_HOP_LIMIT || !find_mac(*p, mac_option, mac))
        return NULL;
    /* 没有地址的发送者不能说“我的地址在这个 MAC” */
    if (addr_is_none(ip->src) && *mac)
        return NULL;
    return icmp;
}

static bool router_solicit(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    const uint8_t *mac;

    if (!ndp_pull(&p, sizeof(struct nd_router_solicit), ip, ND_OPT_SOURCE_LINKADDR, &mac))
        return false;
    if (mac)
        un_neigh_learn(un, ip->src, mac, true);
    advertise_router(un, addr_is_none(ip->src) ? un_all_nodes6 : ip->src);
    un->ra_at_ms = un->now_ms + RA_INTERVAL_MS;
    return true;
}

static bool neighbor_solicit(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    const struct nd_neighbor_solicit *ns;
    const uint8_t *mac;

    ns = ndp_pull(&p, sizeof(*ns), ip, ND_OPT_SOURCE_LINKADDR, &mac);
    if (!ns || IN6_IS_ADDR_MULTICAST(&ns->nd_ns_target))
        return false;
    /* 重复地址检测只能发往要的那个地址的组播地址 */
    if (addr_is_none(ip->src) && !addr_equal(ip->dst, un_solicited_node(ns->nd_ns_target)))
        return false;
    /* 地址的最后 3 个字节碰巧相同，或者 guest 在检测自己的地址：不出声，它就知道没有人在用 */
    if (addr_is_v4(ns->nd_ns_target) || !un_is_local(ns->nd_ns_target))
        return true;
    if (mac)
        un_neigh_learn(un, ip->src, mac, true);
    advertise_neighbor(un, ns->nd_ns_target, ip->src);
    return true;
}

/* 7.2.5 的规则。那里的 STALE 状态在这里没有对应：表项到时间都会重新问一次 */
static bool neighbor_advert(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    const struct nd_neighbor_advert *na;
    struct neigh_entry *e;
    const uint8_t *mac;
    uint32_t flags;

    na = ndp_pull(&p, sizeof(*na), ip, ND_OPT_TARGET_LINKADDR, &mac);
    if (!na || IN6_IS_ADDR_MULTICAST(&na->nd_na_target))
        return false;
    flags = na->nd_na_flags_reserved;
    if (un_is_group(ip->dst) && flags & ND_NA_FLAG_SOLICITED)
        return false;
    if (un_is_local(na->nd_na_target)) {
        un_drop(un, NDP_CONFLICT, "somebody else uses %s", ADDR_TEXT(na->nd_na_target));
        return true;
    }
    e = addr_is_none(na->nd_na_target) ? NULL : un_neigh_find(un, na->nd_na_target);
    if (!e)
        return true;
    /* 回答单独问它的请求时可以不带 MAC，意思是没有变 */
    if (!mac && e->resolved && flags & ND_NA_FLAG_SOLICITED)
        mac = e->mac;
    /* 没有 Override 标志的不能改掉已经知道的 */
    if (!mac || (e->resolved && !(flags & ND_NA_FLAG_OVERRIDE) && memcmp(mac, e->mac, ETH_ALEN)))
        return true;
    un_neigh_learn(un, na->nd_na_target, mac, false);
    return true;
}

void un_ndp_input(struct usernet *un, struct rx_pkt p, const struct ip_info *ip)
{
    uint8_t type = p.data[0];
    bool good = true;

    switch (type) {
    case ND_ROUTER_SOLICIT:
        good = router_solicit(un, p, ip);
        break;
    case ND_NEIGHBOR_SOLICIT:
        good = neighbor_solicit(un, p, ip);
        break;
    case ND_NEIGHBOR_ADVERT:
        good = neighbor_advert(un, p, ip);
        break;
    }
    if (good)
        un->counters[USERNET_NDP_RX]++;
    else
        un_drop(un, NDP_BAD_MESSAGE, "type %u from %s", type, ADDR_TEXT(ip->src));
}

/* ------------------------------------------------------------------ */
/* 定时的路由通告                                                      */
/* ------------------------------------------------------------------ */

uint64_t un_ndp_deadline(const struct usernet *un)
{
    return un->ra_at_ms ? un->ra_at_ms : UINT64_MAX;
}

/* guest 只在网卡启动时问一次，之后全靠这里：不再发的话，默认路由到期就没有了 */
void un_ndp_expire(struct usernet *un)
{
    if (!un->ra_at_ms || un->ra_at_ms > un->now_ms)
        return;
    un->ra_at_ms = un->now_ms + RA_INTERVAL_MS;
    advertise_router(un, un_all_nodes6);
}
