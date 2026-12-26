/* include/net/sock_addr.h — 命令行里的 socket 地址
 *
 * 写法和 QEMU 的 SocketAddress 相同，几个属性有同一个前缀（"addr."、"local."……）：
 *
 *   PREFIXtype=unix,PREFIXpath=PATH
 *   PREFIXtype=inet,PREFIXhost=ADDRESS,PREFIXport=PORT
 *
 * ADDRESS 只能是数字写的 IPv4 或 IPv6 地址：解析名字会阻塞，而重新连接在 I/O 线程上进行。
 */
#ifndef NET_SOCK_ADDR_H
#define NET_SOCK_ADDR_H

#include <sys/socket.h>
#include <sys/un.h>

struct opts;

/* 放进类型的 props 里 */
#define SOCK_ADDR_PROPS(prefix)  prefix "type", prefix "path", prefix "host", prefix "port"

struct sock_addr {
    union {
        struct sockaddr         sa;
        struct sockaddr_un      un;
        struct sockaddr_storage storage;
    };
    socklen_t len;
    char text[sizeof(((struct sockaddr_un *)0)->sun_path) + 8]; /* 给人看的 */
};

/* 失败时已打印原因 */
int sock_addr_parse(const struct opts *o, const char *prefix, struct sock_addr *a);

#endif /* NET_SOCK_ADDR_H */
