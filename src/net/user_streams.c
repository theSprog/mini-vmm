/* src/net/user_streams.c — 用户态协议栈的 TCP 连接在 host 上的 socket，约定见
 * include/net/user_sockets.h
 *
 * 每条连接一个非阻塞的流 socket。epoll 用边沿触发：协议栈在自己的缓冲满了的时候就不再读，水平触发
 * 会让没有读走的数据不停地报上来，除非每次都用一个系统调用去改关注的事件；边沿触发只在情况变化时
 * 报一次，之后由协议栈记着“还可以读”，读到 EAGAIN 为止。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/user_forward.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"

#define STREAM_EVENTS  (EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET)

struct usernet_stream {
    struct user_sockets *us;
    struct usernet_conn *conn;
    int                  fd;
    bool                 connected;
};

static void on_stream(void *opaque, int fd, uint32_t events)
{
    struct usernet_stream *s = opaque;
    struct user_sockets *us = s->us;
    int err = 0;
    socklen_t len = sizeof(err);

    (void)events;
    usernet_set_time(us->stack, user_now_ms());
    if (s->connected) {
        /* 出错和对方关闭也这样通知：下一次读写会得到原因 */
        usernet_conn_ready(us->stack, s->conn);
    } else {
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
            err = errno;
        s->connected = !err;
        usernet_conn_connected(us->stack, s->conn, -err);
    }
    /* 从这里起 s 可能已经关闭了 */
    us->flush(us->opaque);
}

struct usernet_stream *user_stream_connect(struct user_sockets *us, struct in6_addr addr,
                                           uint16_t port, struct usernet_conn *c, int *err)
{
    struct sockaddr_storage to;
    socklen_t to_len = user_sockaddr(&to, addr, port);
    struct usernet_stream *s = malloc(sizeof(*s));
    int on = 1;

    *err = -ENOMEM;
    if (!s)
        return NULL;
    *s = (struct usernet_stream){ .us = us, .conn = c };
    s->fd = socket(to.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->fd < 0)
        goto fail;
    /* 要不要攒成大段再发，guest 的 TCP 已经决定过了，这里再攒一次只会增加延迟 */
    if (setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0)
        goto fail;
    /* 先 connect 再登记：没有开始连接的 socket 会马上报 EPOLLHUP */
    if (connect(s->fd, (const struct sockaddr *)&to, to_len) < 0 && errno != EINPROGRESS)
        goto fail;
    if (evl_add(us->loop, s->fd, STREAM_EVENTS, on_stream, s) != VMM_OK) {
        errno = ENOMEM;
        goto fail;
    }
    return s;

fail:
    *err = -errno;
    if (s->fd >= 0)
        close(s->fd);
    free(s);
    return NULL;
}

void user_stream_accepted(struct user_sockets *us, int fd, const struct sockaddr_in *from,
                          struct in6_addr guest, uint16_t port)
{
    struct usernet_stream *s = malloc(sizeof(*s));
    int on = 1;

    if (!s) {
        close(fd);
        return;
    }
    *s = (struct usernet_stream){ .us = us, .fd = fd, .connected = true };
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0 &&
        evl_add(us->loop, fd, STREAM_EVENTS, on_stream, s) == VMM_OK) {
        s->conn = usernet_conn_accept(us->stack, s, addr_v4(ntohl(from->sin_addr.s_addr)),
                                      ntohs(from->sin_port), guest, port);
        if (!s->conn)
            user_stream_hangup(s, true);
        return;
    }
    close(fd);
    free(s);
}

/* EINTR 不会出现：socket 是非阻塞的 */
static ssize_t result(ssize_t n)
{
    return n < 0 ? -errno : n;
}

ssize_t user_stream_read(struct usernet_stream *s, const struct iovec *iov, int n)
{
    return result(readv(s->fd, iov, n));
}

ssize_t user_stream_write(struct usernet_stream *s, const struct iovec *iov, int n)
{
    struct msghdr msg = { .msg_iov = (struct iovec *)iov, .msg_iovlen = (size_t)n };

    /* 对方已经断开时要的是 EPIPE，不是让整个 VMM 退出的 SIGPIPE */
    return result(sendmsg(s->fd, &msg, MSG_NOSIGNAL));
}

void user_stream_shutdown(struct usernet_stream *s)
{
    /* 失败只能是因为连接已经断了，下一次读会知道 */
    shutdown(s->fd, SHUT_WR);
}

void user_stream_hangup(struct usernet_stream *s, bool reset)
{
    const struct linger discard = { .l_onoff = 1, .l_linger = 0 };

    /* 这样关闭发出的是 RST，不是 FIN */
    if (reset && setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &discard, sizeof(discard)) < 0)
        vmm_warn("netdev %s: SO_LINGER: %s", s->us->id, strerror(errno));
    if (s->us->loop)
        evl_del(s->us->loop, s->fd);
    close(s->fd);
    user_forward_resume(s->us);
    free(s);
}
