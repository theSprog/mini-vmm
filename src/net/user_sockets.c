/* src/net/user_sockets.c — 用户态协议栈的流在 host 上的 socket，约定见 include/net/user_sockets.h
 *
 * 要让 guest 分不出中间隔着 socket，除了内容还得传三样平常程序不关心的东西：
 *
 *   TTL       随每个数据报用控制消息（IP_TTL）指定，guest 的 traceroute 靠它
 *   DF 标志   IP_MTU_DISCOVER 选项。guest 不许分片时用 IP_PMTUDISC_DO，太大的由内核拒绝
 *             （EMSGSIZE），而不是悄悄分片
 *   差错消息  IP_RECVERR 让内核把收到的 ICMP 差错连同报告者的地址放进 socket 的错误队列。不开它，
 *             没有 connect 的 UDP socket 根本不会得知
 *
 * IPv6 的 socket 也有这三样，选项的编号不同，见 struct ip_options。
 *
 * 转发的端口还多一样：对方发往 host 的哪个地址（IP_PKTINFO），回答就要从哪个地址发，否则监听
 * 0.0.0.0 时内核会按路由另选一个，对方的程序认不出这是回答。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/errqueue.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/user_forward.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"

/* 一次回调最多处理多少个，让同一个线程上别的 fd 也有机会；剩下的下一轮还会报上来 */
#define BATCH  32

/* 同一件事在两种 IP 的 socket 上各叫什么，见 ip(7) 和 ipv6(7) */
struct ip_options {
    int     family;
    int     level;                      /* 选项和控制消息的 */
    int     ttl;                        /* 随数据报给出 TTL 的控制消息 */
    int     recverr;
    uint8_t icmp_origin;                /* 差错来自这种 ICMP 消息，而不是本机 */
    int     mtu;                        /* 查询路径 MTU */
    int     mtu_discover, never_fragment, fragment;
};

static const struct ip_options ipv4_options = {
    .family = AF_INET, .level = IPPROTO_IP, .ttl = IP_TTL, .recverr = IP_RECVERR,
    .icmp_origin = SO_EE_ORIGIN_ICMP, .mtu = IP_MTU, .mtu_discover = IP_MTU_DISCOVER,
    .never_fragment = IP_PMTUDISC_DO, .fragment = IP_PMTUDISC_DONT,
};

static const struct ip_options ipv6_options = {
    .family = AF_INET6, .level = IPPROTO_IPV6, .ttl = IPV6_HOPLIMIT, .recverr = IPV6_RECVERR,
    .icmp_origin = SO_EE_ORIGIN_ICMP6, .mtu = IPV6_MTU, .mtu_discover = IPV6_MTU_DISCOVER,
    .never_fragment = IPV6_PMTUDISC_DO, .fragment = IPV6_PMTUDISC_DONT,
};

struct usernet_socket {
    struct user_sockets *us;
    struct usernet_flow *flow;          /* 转发的端口没有 */
    bool                 forward;       /* 转发的端口，收到的转给下面这个 */
    struct in6_addr      guest;
    uint16_t             guest_port;
    int                  fd;
    const struct ip_options *ip;
    int                  pmtudisc;      /* ip->mtu_discover 现在的值 */
};

uint64_t user_now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

socklen_t user_sockaddr(struct sockaddr_storage *sa, struct in6_addr addr, uint16_t port)
{
    if (addr_is_v4(addr)) {
        *(struct sockaddr_in *)sa = (struct sockaddr_in){
            .sin_family = AF_INET, .sin_addr.s_addr = htonl(addr_to_v4(addr)),
            .sin_port = htons(port),
        };
        return sizeof(struct sockaddr_in);
    }
    *(struct sockaddr_in6 *)sa = (struct sockaddr_in6){
        .sin6_family = AF_INET6, .sin6_addr = addr, .sin6_port = htons(port),
    };
    return sizeof(struct sockaddr_in6);
}

/* 反过来。不认识的写法（没有报告者的差错）得到的不是地址 */
static struct in6_addr from_sockaddr(const void *sa, uint16_t *port)
{
    const struct sockaddr_in *v4 = sa;
    const struct sockaddr_in6 *v6 = sa;

    if (v4->sin_family == AF_INET) {
        *port = ntohs(v4->sin_port);
        return addr_v4(ntohl(v4->sin_addr.s_addr));
    }
    *port = ntohs(v6->sin6_port);
    return v4->sin_family == AF_INET6 ? v6->sin6_addr : in6addr_any;
}

/* ------------------------------------------------------------------ */
/* 接收                                                                */
/* ------------------------------------------------------------------ */

/* 从错误队列里取一条，交给协议栈。返回 false 表示队列空了 */
static bool receive_error(struct usernet_socket *s)
{
    _Alignas(struct cmsghdr) char control[512];
    struct sockaddr_storage to = { 0 };     /* 出错的数据报发往哪里 */
    struct iovec iov = { s->us->buf, sizeof(s->us->buf) };
    struct msghdr msg = {
        .msg_name = &to, .msg_namelen = sizeof(to),
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control),
    };
    ssize_t n = recvmsg(s->fd, &msg, MSG_ERRQUEUE);
    struct cmsghdr *c;

    if (n < 0)
        return false;
    for (c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        const struct sock_extended_err *ee = (const void *)CMSG_DATA(c);
        struct usernet_error e;
        uint16_t none;

        if (c->cmsg_level != s->ip->level || c->cmsg_type != s->ip->recverr)
            continue;
        /* 来自本机的（SO_EE_ORIGIN_LOCAL）是某次发送的返回值，那时已经处理过了 */
        if (ee->ee_origin != s->ip->icmp_origin)
            continue;
        e = (struct usernet_error){
            .type = ee->ee_type,
            .code = ee->ee_code,
            .info = ee->ee_info,
            .reporter = from_sockaddr(SO_EE_OFFENDER(ee), &none),
            .about = { .data = s->us->buf, .len = (size_t)n },
        };
        e.about.addr = from_sockaddr(&to, &e.about.port);
        if (s->forward)
            usernet_forward_error(s->us->stack, s, &e);
        else
            usernet_flow_error(s->us->stack, s->flow, &e);
    }
    return true;
}

/* 收到的数据报发往 host 的哪个地址。没有要求过这个信息的 socket 得到的不是地址 */
static struct in6_addr local_address(struct msghdr *msg)
{
    struct cmsghdr *c;

    for (c = CMSG_FIRSTHDR(msg); c; c = CMSG_NXTHDR(msg, c)) {
        struct in_pktinfo info;

        if (c->cmsg_level != IPPROTO_IP || c->cmsg_type != IP_PKTINFO)
            continue;
        memcpy(&info, CMSG_DATA(c), sizeof(info));
        return addr_v4(ntohl(info.ipi_spec_dst.s_addr));
    }
    return in6addr_any;
}

/* 收一个数据报。返回 false 表示没有了，或者先读到了一次差错：差错除了进队列，还让下一次系统调用失败
 * 一次。它后面还有数据的话，epoll 会再报上来 */
static bool receive_one(struct usernet_socket *s)
{
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(struct in_pktinfo))];
    struct sockaddr_storage from = { 0 };
    struct iovec iov = { s->us->buf, sizeof(s->us->buf) };
    struct msghdr msg = {
        .msg_name = &from, .msg_namelen = sizeof(from),
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control),
    };
    struct usernet_dgram d = { .data = s->us->buf };
    ssize_t n = recvmsg(s->fd, &msg, 0);

    if (n < 0)
        return false;
    d.len = (size_t)n;
    d.addr = from_sockaddr(&from, &d.port);
    d.local = local_address(&msg);
    if (s->forward)
        usernet_forward_input(s->us->stack, s, s->guest, s->guest_port, &d);
    else
        usernet_flow_input(s->us->stack, s->flow, &d);
    return true;
}

static void on_socket(void *opaque, int fd, uint32_t events)
{
    struct usernet_socket *s = opaque;
    int i;

    (void)fd;
    usernet_set_time(s->us->stack, user_now_ms());
    if (events & EPOLLERR)
        for (i = 0; i < BATCH && receive_error(s); i++)
            ;
    for (i = 0; i < BATCH && receive_one(s); i++)
        ;
    /* 转发进来的可能是一条新的流，有新的时限 */
    if (s->forward)
        s->us->flush(s->us->opaque);
}

/* ------------------------------------------------------------------ */
/* 发送                                                                */
/* ------------------------------------------------------------------ */

/* 到 to 的路径上最大的 IP 包。没有 connect 的 socket 查不到，所以另开一个；只在发送因为太大失败
 * 之后才需要，那时内核已经知道这个值 */
static uint32_t path_mtu(const struct ip_options *ip, const struct sockaddr_storage *to,
                         socklen_t to_len)
{
    int fd = socket(ip->family, SOCK_DGRAM | SOCK_CLOEXEC, 0), mtu = 0;
    socklen_t len = sizeof(mtu);

    if (fd < 0)
        return 0;
    if (connect(fd, (const struct sockaddr *)to, to_len) < 0 ||
        getsockopt(fd, ip->level, ip->mtu, &mtu, &len) < 0)
        mtu = 0;
    close(fd);
    return (uint32_t)mtu;
}

static int send_once(struct usernet_socket *s, const struct msghdr *msg)
{
    return sendmsg(s->fd, msg, 0) < 0 ? -errno : 0;
}

static void put_cmsg(struct cmsghdr *c, int level, int type, const void *data, size_t len)
{
    c->cmsg_level = level;
    c->cmsg_type = type;
    c->cmsg_len = CMSG_LEN(len);
    memcpy(CMSG_DATA(c), data, len);
}

int user_socket_send(struct usernet_socket *s, const struct usernet_dgram *d, uint32_t *mtu)
{
    struct sockaddr_storage to;
    socklen_t to_len = user_sockaddr(&to, d->addr, d->port);
    int pmtudisc = d->dont_fragment ? s->ip->never_fragment : s->ip->fragment, ttl = d->ttl, r;
    struct in_pktinfo from = { .ipi_spec_dst.s_addr = htonl(addr_to_v4(d->local)) };
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(ttl)) + CMSG_SPACE(sizeof(from))] = { 0 };
    struct iovec iov = { (void *)d->data, d->len };
    struct msghdr msg = {
        .msg_name = &to, .msg_namelen = to_len,
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control),
    };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);

    put_cmsg(c, s->ip->level, s->ip->ttl, &ttl, sizeof(ttl));
    if (!addr_is_none(d->local))
        put_cmsg(CMSG_NXTHDR(&msg, c), IPPROTO_IP, IP_PKTINFO, &from, sizeof(from));
    else
        msg.msg_controllen = CMSG_SPACE(sizeof(ttl));
    if (pmtudisc != s->pmtudisc) {
        if (setsockopt(s->fd, s->ip->level, s->ip->mtu_discover, &pmtudisc, sizeof(pmtudisc)) < 0)
            return -errno;
        s->pmtudisc = pmtudisc;
    }
    /* 之前的数据报引来的差错会让这一次发送失败，这个数据报并没有发出去。失败的同时那个差错就清掉
     * 了（错误队列不受影响），所以再试一次，这次还失败才是它自己的 */
    r = send_once(s, &msg);
    if (r < 0 && r != -EAGAIN)
        r = send_once(s, &msg);
    if (r == -EMSGSIZE)
        *mtu = path_mtu(s->ip, &to, to_len);
    return r;
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

struct usernet_socket *user_socket_open(struct user_sockets *us, struct in6_addr to, int protocol,
                                        struct usernet_flow *flow)
{
    struct usernet_socket *s = malloc(sizeof(*s));
    int on = 1;

    if (!s)
        return NULL;
    *s = (struct usernet_socket){
        .us = us, .flow = flow, .pmtudisc = -1,
        .ip = addr_is_v4(to) ? &ipv4_options : &ipv6_options,
    };
    s->fd = socket(s->ip->family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
    if (s->fd < 0) {
        if (protocol != IPPROTO_UDP && errno == EACCES && !us->ping_warned) {
            us->ping_warned = true;
            vmm_warn("netdev %s: the guest cannot ping other hosts: this user's groups are not "
                     "within net.ipv4.ping_group_range", us->id);
        } else {
            vmm_dbg("netdev %s: socket: %s", us->id, strerror(errno));
        }
        free(s);
        return NULL;
    }
    if (setsockopt(s->fd, s->ip->level, s->ip->recverr, &on, sizeof(on)) < 0 ||
        evl_add(us->loop, s->fd, EPOLLIN, on_socket, s) != VMM_OK) {
        close(s->fd);
        free(s);
        return NULL;
    }
    return s;
}

struct usernet_socket *user_socket_listen(struct user_sockets *us,
                                          const struct user_forward_rule *r, int *err)
{
    struct sockaddr_storage at;
    socklen_t at_len = user_sockaddr(&at, addr_v4(r->addr), r->port);
    struct usernet_socket *s = malloc(sizeof(*s));
    int on = 1;

    *err = -ENOMEM;
    if (!s)
        return NULL;
    *s = (struct usernet_socket){
        .us = us, .pmtudisc = -1, .forward = true, .ip = &ipv4_options,
        .guest = addr_v4(r->guest), .guest_port = r->guest_port,
    };
    s->fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->fd >= 0 && setsockopt(s->fd, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) == 0 &&
        setsockopt(s->fd, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)) == 0 &&
        bind(s->fd, (const struct sockaddr *)&at, at_len) == 0) {
        if (evl_add(us->loop, s->fd, EPOLLIN, on_socket, s) == VMM_OK) {
            *err = 0;
            return s;
        }
    } else {
        *err = -errno;
    }
    if (s->fd >= 0)
        close(s->fd);
    free(s);
    return NULL;
}

void user_socket_close(struct usernet_socket *s)
{
    if (s->forward)
        usernet_forward_closed(s->us->stack, s);
    if (s->us->loop)
        evl_del(s->us->loop, s->fd);
    close(s->fd);
    user_forward_resume(s->us);
    free(s);
}
