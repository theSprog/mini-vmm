/* src/net/user_forward.c — hostfwd 的规则和监听的 socket，见 include/net/user_forward.h */
#define _GNU_SOURCE                     /* accept4 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include "vmm.h"
#include "io/event_loop.h"
#include "net/user_forward.h"
#include "net/user_sockets.h"
#include "usernet/addr.h"

/* 一次回调最多接受多少个，剩下的下一轮还会报上来 */
#define ACCEPT_BATCH  16

struct user_forward {
    struct user_forward     *next;
    struct user_forward_rule rule;
    struct user_sockets     *us;
    int                      listen_fd; /* TCP，UDP 时是 -1 */
    bool                     paused;    /* fd 用完了，暂时不接受 */
    struct usernet_socket   *udp;       /* UDP */
};

/* ------------------------------------------------------------------ */
/* 规则                                                                */
/* ------------------------------------------------------------------ */

/* 从 *s 取出 "[ADDR]:PORT"，到 end 或者末尾为止。地址不写时 *addr 不变 */
static bool take_endpoint(const char **s, char end, uint32_t *addr, uint16_t *port)
{
    const char *colon = strchr(*s, ':');
    char host[INET_ADDRSTRLEN];
    struct in_addr in;
    unsigned long v;
    char *stop;

    if (!colon || (size_t)(colon - *s) >= sizeof(host))
        return false;
    memcpy(host, *s, (size_t)(colon - *s));
    host[colon - *s] = '\0';
    if (host[0]) {
        if (inet_pton(AF_INET, host, &in) != 1)
            return false;
        *addr = ntohl(in.s_addr);
    }
    if (colon[1] < '0' || colon[1] > '9')
        return false;
    v = strtoul(colon + 1, &stop, 10);
    if (v < 1 || v > UINT16_MAX || *stop != end)
        return false;
    *port = (uint16_t)v;
    *s = *stop ? stop + 1 : stop;
    return true;
}

static bool take_protocol(const char **s, int *protocol)
{
    if (!strncmp(*s, "tcp:", 4))
        *protocol = IPPROTO_TCP;
    else if (!strncmp(*s, "udp:", 4))
        *protocol = IPPROTO_UDP;
    else
        return false;
    *s += 4;
    return true;
}

int user_forward_parse(const char *what, const char *s, struct user_forward_rule *r)
{
    const char *p = s;

    *r = (struct user_forward_rule){ .addr = INADDR_LOOPBACK, .guest = USERNET_FIRST_GUEST };
    if (take_protocol(&p, &r->protocol) && take_endpoint(&p, '-', &r->addr, &r->port) &&
        take_endpoint(&p, '\0', &r->guest, &r->guest_port)) {
        if (usernet_is_guest(addr_v4(r->guest)))
            return VMM_OK;
        vmm_err("%s: '%s': the guest address is outside of the user network", what, s);
        return VMM_ERR_INVAL;
    }
    vmm_err("%s: '%s' is not (tcp|udp):[HOSTADDR]:HOSTPORT-[GUESTADDR]:GUESTPORT", what, s);
    return VMM_ERR_INVAL;
}

int user_forward_parse_host(const char *what, const char *s, struct user_forward_rule *r)
{
    const char *p = s;

    *r = (struct user_forward_rule){ .addr = INADDR_LOOPBACK };
    if (take_protocol(&p, &r->protocol) && take_endpoint(&p, '\0', &r->addr, &r->port))
        return VMM_OK;
    vmm_err("%s: '%s' is not (tcp|udp):[HOSTADDR]:HOSTPORT", what, s);
    return VMM_ERR_INVAL;
}

struct rule_text {
    char s[80];
};

static const char *ip_text(uint32_t addr, char buf[INET_ADDRSTRLEN])
{
    const struct in_addr in = { htonl(addr) };

    return inet_ntop(AF_INET, &in, buf, INET_ADDRSTRLEN);
}

static struct rule_text rule_text(const struct user_forward_rule *r)
{
    char host[INET_ADDRSTRLEN], guest[INET_ADDRSTRLEN];
    struct rule_text t;

    snprintf(t.s, sizeof(t.s), "%s:%s:%u-%s:%u", r->protocol == IPPROTO_TCP ? "tcp" : "udp",
             ip_text(r->addr, host), r->port, ip_text(r->guest, guest), r->guest_port);
    return t;
}

/* ------------------------------------------------------------------ */
/* 接受 TCP 连接                                                       */
/* ------------------------------------------------------------------ */

static void on_connection(void *opaque, int fd, uint32_t events)
{
    struct user_forward *f = opaque;
    struct sockaddr_in from;
    socklen_t len;
    int i, conn;

    (void)events;
    usernet_set_time(f->us->stack, user_now_ms());
    for (i = 0; i < ACCEPT_BATCH; i++) {
        len = sizeof(from);
        conn = accept4(fd, (struct sockaddr *)&from, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (conn >= 0) {
            user_stream_accepted(f->us, conn, &from, addr_v4(f->rule.guest),
                                 f->rule.guest_port);
            continue;
        }
        if (errno == EAGAIN)
            break;
        if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
            /* 连接还排在那里，epoll 会不停地报上来。等有 fd 关闭再试 */
            vmm_warn("netdev %s: accept: %s, waiting for a connection to end", f->us->id,
                     strerror(errno));
            f->paused = true;
            evl_mod(f->us->loop, fd, 0);
            break;
        }
        /* 其余的说的是这一条连接：还没有接受，对方就断开了，或者路断了 */
    }
    f->us->flush(f->us->opaque);
}

void user_forward_resume(struct user_sockets *us)
{
    struct user_forward *f;

    for (f = us->forwards; f && us->loop; f = f->next) {
        if (!f->paused)
            continue;
        f->paused = false;
        evl_mod(us->loop, f->listen_fd, EPOLLIN);
    }
}

static int listen_tcp(struct user_forward *f)
{
    struct sockaddr_in at = {
        .sin_family = AF_INET, .sin_addr.s_addr = htonl(f->rule.addr),
        .sin_port = htons(f->rule.port),
    };
    int on = 1;

    f->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    /* 上一个 VMM 刚退出时，它的连接还在 TIME-WAIT 里占着这个端口 */
    if (f->listen_fd < 0 ||
        setsockopt(f->listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0 ||
        bind(f->listen_fd, (struct sockaddr *)&at, sizeof(at)) < 0 ||
        listen(f->listen_fd, SOMAXCONN) < 0)
        return -errno;
    return evl_add(f->us->loop, f->listen_fd, EPOLLIN, on_connection, f) == VMM_OK ? 0 : -ENOMEM;
}

/* ------------------------------------------------------------------ */
/* 增删                                                                */
/* ------------------------------------------------------------------ */

int user_forward_open(struct user_sockets *us, const struct user_forward_rule *r)
{
    struct user_forward *f = malloc(sizeof(*f)), **tail;
    int err = 0;

    if (!f)
        return VMM_ERR_NOMEM;
    *f = (struct user_forward){ .rule = *r, .us = us, .listen_fd = -1 };
    if (r->protocol == IPPROTO_TCP)
        err = listen_tcp(f);
    else
        f->udp = user_socket_listen(us, r, &err);
    if (err) {
        vmm_err("netdev %s: hostfwd %s: %s", us->id, rule_text(r).s, strerror(-err));
        if (f->listen_fd >= 0)
            close(f->listen_fd);
        free(f);
        return VMM_ERR_SYS;
    }
    for (tail = &us->forwards; *tail; tail = &(*tail)->next)
        ;
    *tail = f;
    vmm_info("netdev %s: forwarding %s", us->id, rule_text(r).s);
    return VMM_OK;
}

static void forward_free(struct user_forward *f)
{
    if (f->udp)
        user_socket_close(f->udp);
    if (f->listen_fd >= 0) {
        if (f->us->loop)
            evl_del(f->us->loop, f->listen_fd);
        close(f->listen_fd);
    }
    free(f);
}

int user_forward_remove(struct user_sockets *us, const struct user_forward_rule *r)
{
    struct user_forward **p, *f;

    for (p = &us->forwards; (f = *p); p = &f->next) {
        if (f->rule.protocol != r->protocol || f->rule.addr != r->addr || f->rule.port != r->port)
            continue;
        *p = f->next;
        forward_free(f);
        user_forward_resume(us);
        return VMM_OK;
    }
    return VMM_ERR_INVAL;
}

void user_forward_close_all(struct user_sockets *us)
{
    struct user_forward *f;

    while ((f = us->forwards)) {
        us->forwards = f->next;
        forward_free(f);
    }
}

void user_forward_report(const struct user_sockets *us, FILE *out)
{
    const struct user_forward *f;

    for (f = us->forwards; f; f = f->next)
        fprintf(out, "hostfwd %s%s\n", rule_text(&f->rule).s, f->paused ? " (paused)" : "");
}
