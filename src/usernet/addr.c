/* src/usernet/addr.c — 地址的写法和分类，约定见 include/usernet/addr.h */
#include <stdio.h>

#include "usernet/addr.h"

const struct in6_addr un_prefix6 = UN_PREFIX6;
const struct in6_addr un_gateway6 = { .s6_addr = { 0xfd, 'm', 'v', 'm', 'm', [15] = 2 } };
const struct in6_addr un_dns6 = { .s6_addr = { 0xfd, 'm', 'v', 'm', 'm', [15] = 3 } };
const struct in6_addr un_link_local6 = { .s6_addr = { 0xfe, 0x80, [15] = 2 } };
const struct in6_addr un_all_nodes6 = { .s6_addr = { 0xff, 0x02, [15] = 1 } };
const struct in6_addr un_all_routers6 = { .s6_addr = { 0xff, 0x02, [15] = 2 } };

const char *addr_text(struct in6_addr a, char buf[INET6_ADDRSTRLEN])
{
    if (addr_is_v4(a))
        return inet_ntop(AF_INET, &a.s6_addr32[3], buf, INET6_ADDRSTRLEN);
    return inet_ntop(AF_INET6, &a, buf, INET6_ADDRSTRLEN);
}

const char *endpoint_text(struct in6_addr a, uint16_t port, char buf[ENDPOINT_TEXT_LEN])
{
    char addr[INET6_ADDRSTRLEN];

    snprintf(buf, ENDPOINT_TEXT_LEN, addr_is_v4(a) ? "%s:%u" : "[%s]:%u", addr_text(a, addr), port);
    return buf;
}

struct in6_addr un_solicited_node(struct in6_addr a)
{
    struct in6_addr group = { .s6_addr = { 0xff, 0x02, [11] = 1, [12] = 0xff } };

    memcpy(&group.s6_addr[13], &a.s6_addr[13], 3);
    return group;
}

/* a 在这个网络的 IPv6 前缀里 */
static bool in_prefix6(struct in6_addr a)
{
    return !memcmp(&a, &un_prefix6, UN_PREFIX6_BITS / 8);
}

static bool in_net4(uint32_t ip)
{
    return (ip & UN_NETMASK) == UN_NET;
}

bool un_is_gateway(struct in6_addr a)
{
    return addr_equal(a, addr_v4(UN_GATEWAY)) || addr_equal(a, un_gateway6);
}

bool un_is_dns(struct in6_addr a)
{
    return addr_equal(a, addr_v4(UN_DNS)) || addr_equal(a, un_dns6);
}

bool un_is_local(struct in6_addr a)
{
    return un_is_gateway(a) || un_is_dns(a) || addr_equal(a, un_link_local6);
}

struct in6_addr un_gateway_for(struct in6_addr a)
{
    if (addr_is_v4(a))
        return addr_v4(UN_GATEWAY);
    return un_is_link_local(a) ? un_link_local6 : un_gateway6;
}

bool un_is_group(struct in6_addr a)
{
    if (addr_is_v4(a))
        return addr_to_v4(a) == UN_BROADCAST || addr_to_v4(a) == INADDR_BROADCAST;
    return IN6_IS_ADDR_MULTICAST(&a);
}

bool un_in_group(struct in6_addr a)
{
    if (addr_is_v4(a))
        return un_is_group(a);
    return addr_equal(a, un_all_nodes6) || addr_equal(a, un_all_routers6) ||
           addr_equal(a, un_solicited_node(un_gateway6)) ||
           addr_equal(a, un_solicited_node(un_dns6));
}

bool un_is_link_local(struct in6_addr a)
{
    return IN6_IS_ADDR_LINKLOCAL(&a);
}

bool un_is_peer(struct in6_addr a)
{
    if (un_is_local(a))
        return false;
    if (addr_is_v4(a))
        return in_net4(addr_to_v4(a)) && addr_to_v4(a) != UN_NET && addr_to_v4(a) != UN_BROADCAST;
    /* 主机部分全 0 的是“这个网络的随便一台路由器”（RFC 4291 2.6.1），不是一台主机 */
    return un_is_link_local(a) || (in_prefix6(a) && !addr_equal(a, un_prefix6));
}

bool un_is_outside(struct in6_addr a)
{
    static const struct in6_addr low = { .s6_addr = { 0 } };

    if (addr_is_v4(a)) {
        uint32_t ip = addr_to_v4(a);

        /* 0.0.0.0/8 不是目的地址；224.0.0.0 起是组播和保留的地址 */
        return !in_net4(ip) && ip >> 24 != 0 && ip >> 24 != IN_LOOPBACKNET &&
               ip < IPV4(224, 0, 0, 0);
    }
    /* ::/96 里有“没有地址”和环回，其余的是早就废弃的写法（RFC 4291 2.5.5.1） */
    return memcmp(&a, &low, 12) && !in_prefix6(a) && !un_is_link_local(a) &&
           !IN6_IS_ADDR_MULTICAST(&a);
}
