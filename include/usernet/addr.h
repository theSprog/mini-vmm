/* include/usernet/addr.h — 一个类型装下两种 IP 地址，和虚拟网络里固定的那几个地址
 *
 * TCP、UDP、流表和 host 的 socket 都不关心地址是哪一种 IP 的，它们只比较、保存、转交。所以它们只用
 * 一个类型 struct in6_addr，IPv4 地址写成 ::ffff:a.b.c.d（RFC 4291 2.5.5.2 的 IPv4-mapped 地址，
 * socket 接口里也是这个约定），网络字节序。全 0 表示没有地址。
 *
 * 这种写法只存在于程序里。真的 IPv6 包里出现 ::ffff:127.0.0.1 时，照抄进来就变成了 host 自己的
 * 127.0.0.1，所以收包时要先拦下（见 ipv6.c）。
 */
#ifndef USERNET_ADDR_H
#define USERNET_ADDR_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>

/* ------------------------------------------------------------------ */
/* 地址                                                                */
/* ------------------------------------------------------------------ */

#define IPV4(a, b, c, d)  ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

/* ip 是主机字节序 */
static inline struct in6_addr addr_v4(uint32_t ip)
{
    struct in6_addr a = { .s6_addr = { [10] = 0xff, [11] = 0xff } };

    a.s6_addr32[3] = htonl(ip);
    return a;
}

static inline bool addr_is_v4(struct in6_addr a)
{
    return IN6_IS_ADDR_V4MAPPED(&a);
}

/* a 是 IPv4 地址 */
static inline uint32_t addr_to_v4(struct in6_addr a)
{
    return ntohl(a.s6_addr32[3]);
}

static inline bool addr_equal(struct in6_addr a, struct in6_addr b)
{
    return !memcmp(&a, &b, sizeof(a));
}

static inline bool addr_is_none(struct in6_addr a)
{
    return IN6_IS_ADDR_UNSPECIFIED(&a);
}

/* 人看的写法，IPv4 的就是 a.b.c.d。返回 buf */
const char *addr_text(struct in6_addr a, char buf[INET6_ADDRSTRLEN]);
/* 只在一条语句里用的，不必自己准备缓冲 */
#define ADDR_TEXT(a)  addr_text(a, (char[INET6_ADDRSTRLEN]){ 0 })
/* 同上，再加上端口。IPv6 的地址里有冒号，所以写在方括号里（RFC 3986 3.2.2） */
#define ENDPOINT_TEXT_LEN  (INET6_ADDRSTRLEN + 8)
const char *endpoint_text(struct in6_addr a, uint16_t port, char buf[ENDPOINT_TEXT_LEN]);
#define ENDPOINT_TEXT(a, port)  endpoint_text(a, port, (char[ENDPOINT_TEXT_LEN]){ 0 })

/* ------------------------------------------------------------------ */
/* 这个网络                                                            */
/* ------------------------------------------------------------------ */

/* IPv4 的，主机字节序 */
#define UN_NET       IPV4(10, 0, 2, 0)
#define UN_NETMASK   IPV4(255, 255, 255, 0)
#define UN_GATEWAY   IPV4(10, 0, 2, 2)
#define UN_DNS       IPV4(10, 0, 2, 3)
#define UN_BROADCAST (UN_NET | ~UN_NETMASK)

/* IPv6 的。前 64 位是这个网络的前缀，也是路由通告里给 guest 的那个。
 *
 * fd00::/8 是给私有网络随便用的（RFC 4193），那里要求中间 40 位随机，防的是两个这样的网络日后合并
 * 时撞上；这个网络永远藏在地址转换后面，所以固定下来，文档和配置里才能写它。选这一段还有一个好处：
 * 一个名字同时有两种地址时，guest 按 RFC 6724 会先用 IPv4，因为私有的源地址和公网的目的地址不配。
 * host 没有 IPv6 的时候，这样 guest 根本不会先去碰壁 */
#define UN_PREFIX6   { .s6_addr = { 0xfd, 'm', 'v', 'm', 'm' } }
#define UN_PREFIX6_BITS  64
extern const struct in6_addr un_prefix6;        /* fd6d:766d:6d00::/64 */
extern const struct in6_addr un_gateway6;       /* 前缀加 ::2 */
extern const struct in6_addr un_dns6;           /* 前缀加 ::3 */
/* 网关在链路本地的地址。路由通告只能从这样的地址发出（RFC 4861 6.1.2），guest 记的默认路由是它 */
extern const struct in6_addr un_link_local6;    /* fe80::2 */
extern const struct in6_addr un_all_nodes6;     /* ff02::1，链路上所有的主机 */
extern const struct in6_addr un_all_routers6;   /* ff02::2，链路上所有的路由器 */

/* 找地址 a 的主机时，邻居请求发往的组播地址（RFC 4291 2.7.1）。主机各自只听自己的那一个，不用像
 * ARP 那样打扰所有人 */
struct in6_addr un_solicited_node(struct in6_addr a);

/* 协议栈扮演的这台主机：两种 IP 各有一个网关、一个 DNS 服务器的地址，加上链路本地的那个 */
bool un_is_gateway(struct in6_addr a);
bool un_is_dns(struct in6_addr a);
bool un_is_local(struct in6_addr a);
/* 和 a 同一种 IP、同一个范围的网关地址，联系 a 的时候用 */
struct in6_addr un_gateway_for(struct in6_addr a);

/* 不是发给一台主机的：IPv4 的广播，IPv6 的组播 */
bool un_is_group(struct in6_addr a);
/* 其中这台主机要收的 */
bool un_in_group(struct in6_addr a);

/* 是不是这个网络里的另一台主机的地址 */
bool un_is_peer(struct in6_addr a);
/* 只在一段链路上有效的 IPv6 地址。用它做源地址的包不能转发出去 */
bool un_is_link_local(struct in6_addr a);

/* 是不是这个网络之外的一台主机的地址，网关要把发给它的包转发出去。环回地址不能出现在一台主机之外
 * （RFC 1122 3.2.1.3 (g)、RFC 4291 2.5.3），转发的话 guest 就能冒充 host 自己的程序 */
bool un_is_outside(struct in6_addr a);

#endif /* USERNET_ADDR_H */
