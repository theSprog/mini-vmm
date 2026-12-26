/* include/net/resolver.h — host 用的 DNS 服务器 */
#ifndef NET_RESOLVER_H
#define NET_RESOLVER_H

#include <netinet/in.h>

#define RESOLVER_CONF  "/etc/resolv.conf"

/* path 里第一个写成地址的 nameserver，IPv4 的写成 ::ffff:a.b.c.d。文件不存在、或者一个 nameserver 也没有
 * 时是 127.0.0.1，这是 resolv.conf(5) 规定的默认值；写了但都不能用时返回全 0。
 *
 * fe80::1%eth0 这样的跳过：% 后面说的是从哪个网卡出去，struct in6_addr 里没有地方放它 */
struct in6_addr resolver_address(const char *path);

#endif /* NET_RESOLVER_H */
