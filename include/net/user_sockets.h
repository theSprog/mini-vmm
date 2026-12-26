/* include/net/user_sockets.h — 用户态协议栈的流和连接在 host 上的 socket
 *
 * 实现 struct usernet_ops 里和 socket 有关的函数（usernet/usernet.h）。每条流一个 UDP socket 或一个
 * ping socket，每条 TCP 连接一个流 socket，都不需要特权，内核负责路由、分片和 ARP。收到的东西在
 * 事件循环的线程上交给协议栈。转发进来的（net/user_forward.h）也用它们。
 */
#ifndef NET_USER_SOCKETS_H
#define NET_USER_SOCKETS_H

#include <stdbool.h>
#include <stdint.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "usernet/usernet.h"

struct event_loop;
struct sockaddr_in;
struct user_forward;
struct user_forward_rule;

struct user_sockets {
    const char        *id;      /* 出现在日志里 */
    struct event_loop *loop;    /* NULL 表示事件循环已经没有了，关闭时不必从它那里去掉 */
    struct usernet    *stack;
    /* 交给协议栈连接的通知、或者转发进来的东西之后调用，让它做接下来的事，并且重新设定时器 */
    void             (*flush)(void *opaque);
    void              *opaque;
    struct user_forward *forwards;      /* 生效的转发规则，链表 */
    bool               ping_warned;     /* 已经提醒过不能用 ping socket */
    /* 收一个数据报用。比最长的多一个字节也没有意义：内核不会给出更长的 */
    _Alignas(4) uint8_t buf[UINT16_MAX];
};

/* addr:port 换成 socket 接口要的样子，写进 sa，返回长度。IPv4 的地址用 AF_INET 的 socket，不用双栈的：
 * 后者的 TTL、差错队列这些选项按 IPv6 的走，拿不到 IPv4 的 */
socklen_t user_sockaddr(struct sockaddr_storage *sa, struct in6_addr addr, uint16_t port);

/* 单位毫秒的单调时间，协议栈用它计时 */
uint64_t user_now_ms(void);

/* 这几个函数的约定见 struct usernet_ops 里对应的回调 */
struct usernet_socket *user_socket_open(struct user_sockets *us, struct in6_addr to, int protocol,
                                        struct usernet_flow *flow);
int  user_socket_send(struct usernet_socket *s, const struct usernet_dgram *d, uint32_t *mtu);
/* 在 r 的 host 端口上收数据报，转给 guest。所有的对方共用这一个。失败时 *err 是负的 errno */
struct usernet_socket *user_socket_listen(struct user_sockets *us,
                                          const struct user_forward_rule *r, int *err);
void user_socket_close(struct usernet_socket *s);

struct usernet_stream *user_stream_connect(struct user_sockets *us, struct in6_addr addr,
                                           uint16_t port, struct usernet_conn *c, int *err);
/* 外面的主机 from 连上了 fd，替它去连 guest:port。fd 从此归协议栈，连不成时已经关闭 */
void    user_stream_accepted(struct user_sockets *us, int fd, const struct sockaddr_in *from,
                             struct in6_addr guest, uint16_t port);
ssize_t user_stream_read(struct usernet_stream *s, const struct iovec *iov, int n);
ssize_t user_stream_write(struct usernet_stream *s, const struct iovec *iov, int n);
void    user_stream_shutdown(struct usernet_stream *s);
void    user_stream_hangup(struct usernet_stream *s, bool reset);

#endif /* NET_USER_SOCKETS_H */
