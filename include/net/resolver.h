/* include/net/resolver.h — host 用的 DNS 服务器 */
#ifndef NET_RESOLVER_H
#define NET_RESOLVER_H

#include <stdint.h>

#define RESOLVER_CONF  "/etc/resolv.conf"

/* path 里第一个 IPv4 的 nameserver，主机字节序。文件不存在、或者一个 nameserver 也没有时是
 * 127.0.0.1，这是 resolv.conf(5) 规定的默认值；写了但都不是 IPv4 时返回 0 */
uint32_t resolver_ipv4(const char *path);

#endif /* NET_RESOLVER_H */
