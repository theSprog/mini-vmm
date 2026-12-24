/* src/vsock/uds.c — vsock 的 unix socket 后端，见 include/vsock/uds.h
 *
 * 流的 fd 用边沿触发登记一次，之后不再改关心的事件：协议层暂时不想读（guest 没有给额
 * 度）时不必告诉内核，水平触发则会让同一个 EPOLLIN 或 EPOLLHUP 不停地报。代价是协议层
 * 要记住“可能可读、可写”，直到读写得到 -EAGAIN。
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "vmm.h"
#include "unix_listen.h"
#include "io/event_loop.h"
#include "vsock/uds.h"

/* "CONNECT 4294967295\n" 是最长的合法握手 */
#define HANDSHAKE_MAX  sizeof("CONNECT 4294967295")
#define PORT_SUFFIX    "_4294967295"

struct vsock_stream {
    struct vsock_uds          *u;
    int                        fd;
    struct vsock_conn         *conn;    /* NULL：还在握手，或者已经 closing */
    bool                       closing;
    LIST_ENTRY(vsock_stream)   link;    /* 在 handshakes 或 closing 里时有效 */
};

/* 从这里起不再碰 s->conn，s 本身由 I/O 线程在 on_wake 里释放 */
static void stream_close(struct vsock_stream *s)
{
    uint64_t one = 1;

    if (!s->conn) {
        LIST_REMOVE(s, link);
        s->u->nr_handshakes--;
    }
    s->conn = NULL;
    s->closing = true;
    LIST_INSERT_HEAD(&s->u->closing, s, link);
    if (write(s->u->wake_fd, &one, sizeof(one)) != sizeof(one))
        vmm_warn("%s: write(eventfd): %s", s->u->name, strerror(errno));
}

static void reap(struct vsock_uds *u)
{
    struct vsock_stream *s;

    while ((s = LIST_FIRST(&u->closing))) {
        LIST_REMOVE(s, link);
        evl_del(u->loop, s->fd);
        close(s->fd);
        free(s);
    }
}

static void on_wake(void *opaque, int fd, uint32_t events)
{
    struct vsock_uds *u = opaque;
    uint64_t n;

    (void)events;
    if (read(fd, &n, sizeof(n)) != sizeof(n))
        return;
    pthread_mutex_lock(&u->vm->io_lock);
    reap(u);
    pthread_mutex_unlock(&u->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* host 发起的连接                                                     */
/* ------------------------------------------------------------------ */

/* line 是 '\n' 之前的 len 个字符。只接受 "CONNECT <十进制端口号>" */
static bool parse_connect(const char *line, size_t len, uint32_t *port)
{
    static const char verb[] = "CONNECT ";
    const size_t skip = sizeof(verb) - 1;
    uint64_t v = 0;
    size_t i;

    if (len <= skip || memcmp(line, verb, skip) != 0)
        return false;
    for (i = skip; i < len; i++) {
        if (!isdigit((unsigned char)line[i]))
            return false;
        v = v * 10 + (uint64_t)(line[i] - '0');
    }
    *port = (uint32_t)v;
    return v <= UINT32_MAX;     /* 长度有 HANDSHAKE_MAX 限制，v 不会溢出 */
}

/* 先看再取：这一行后面可能紧跟着数据，它们要留在 socket 里由协议层读。
 * eof 表示对端不会再发，不完整的一行永远不会完整了 */
static void handshake(struct vsock_stream *s, bool eof)
{
    char line[HANDSHAKE_MAX];
    ssize_t n = recv(s->fd, line, sizeof(line), MSG_PEEK | MSG_DONTWAIT);
    struct vsock_conn *c;
    uint32_t port;
    char *end;

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    end = n > 0 ? memchr(line, '\n', (size_t)n) : NULL;
    if (!end && n > 0 && (size_t)n < sizeof(line) && !eof)
        return;                 /* 还没有收全 */
    if (!end || !parse_connect(line, (size_t)(end - line), &port)) {
        if (n > 0)
            vmm_warn("%s: a client must send \"CONNECT <port>\" first, connection closed",
                     s->u->name);
        stream_close(s);
        return;
    }
    if (recv(s->fd, line, (size_t)(end - line) + 1, MSG_DONTWAIT) != end - line + 1) {
        stream_close(s);
        return;
    }
    c = vsock_host_connect(s->u->vsock, s, port);
    if (!c) {
        stream_close(s);
        return;
    }
    LIST_REMOVE(s, link);
    s->u->nr_handshakes--;
    s->conn = c;
}

static void on_stream(void *opaque, int fd, uint32_t events)
{
    struct vsock_stream *s = opaque;
    struct vsock_uds *u = s->u;

    (void)fd;
    pthread_mutex_lock(&u->vm->io_lock);
    if (s->conn)
        vsock_host_ready(s->conn, events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR),
                         events & EPOLLOUT, events & EPOLLHUP);
    else if (!s->closing)
        handshake(s, events & (EPOLLRDHUP | EPOLLHUP));
    pthread_mutex_unlock(&u->vm->io_lock);
}

/* fd 归返回的流；失败时返回 NULL，fd 已关闭 */
static struct vsock_stream *new_stream(struct vsock_uds *u, int fd, struct vsock_conn *c)
{
    struct vsock_stream *s = calloc(1, sizeof(*s));

    if (s) {
        s->u = u;
        s->fd = fd;
        s->conn = c;
        if (evl_add(u->loop, fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, on_stream,
                    s) == VMM_OK)
            return s;
    }
    free(s);
    close(fd);
    return NULL;
}

static void on_listen(void *opaque, int fd, uint32_t events)
{
    struct vsock_uds *u = opaque;
    struct vsock_stream *s;
    int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

    (void)events;
    if (cfd < 0) {
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
            vmm_warn("%s: accept: %s", u->name, strerror(errno));
        return;
    }
    pthread_mutex_lock(&u->vm->io_lock);
    if (u->nr_handshakes >= VSOCK_UDS_MAX_HANDSHAKES) {
        vmm_warn("%s: %d clients have not sent CONNECT yet, closing a new one", u->name,
                 VSOCK_UDS_MAX_HANDSHAKES);
        close(cfd);
    } else if ((s = new_stream(u, cfd, NULL))) {
        LIST_INSERT_HEAD(&u->handshakes, s, link);
        u->nr_handshakes++;
    }
    pthread_mutex_unlock(&u->vm->io_lock);
}

/* ------------------------------------------------------------------ */
/* 协议层调用                                                          */
/* ------------------------------------------------------------------ */

/* unix socket 的 connect 不用等：对方的 backlog 里有位置就立即成功，没有时非阻塞的
 * connect 返回 EAGAIN，和没有人听一样当作拒绝 */
static struct vsock_stream *uds_connect(void *host, uint32_t port, struct vsock_conn *c)
{
    struct vsock_uds *u = host;
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd;

    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s_%u", u->path, port);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        vmm_warn("%s: socket: %s", u->name, strerror(errno));
        return NULL;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vmm_dbg("%s: connect %s: %s", u->name, sa.sun_path, strerror(errno));
        close(fd);
        return NULL;
    }
    return new_stream(u, fd, c);
}

static void uds_accepted(struct vsock_stream *s, uint32_t host_port)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "OK %u\n", host_port);

    /* 这条连接上还什么都没有写过，一定放得下。对端已经关闭时，之后的读写会发现 */
    if (send(s->fd, line, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) != n)
        vmm_dbg("%s: send: %s", s->u->name, strerror(errno));
}

static ssize_t result(ssize_t n)
{
    if (n >= 0)
        return n;
    return errno == EINTR ? -EAGAIN : -errno;
}

static ssize_t uds_read(struct vsock_stream *s, const struct iovec *iov, int n)
{
    return result(readv(s->fd, iov, n));
}

/* 用 sendmsg 而不是 writev，因为只有它能不要 SIGPIPE */
static ssize_t uds_write(struct vsock_stream *s, const struct iovec *iov, int n)
{
    struct msghdr m = { .msg_iov = (struct iovec *)iov, .msg_iovlen = (size_t)n };

    return result(sendmsg(s->fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT));
}

static void uds_shutdown(struct vsock_stream *s, int how)
{
    /* 对端已经关闭时是 ENOTCONN，目的已经达到 */
    if (shutdown(s->fd, how) != 0 && errno != ENOTCONN)
        vmm_warn("%s: shutdown: %s", s->u->name, strerror(errno));
}

static void uds_listen(void *host, bool on)
{
    struct vsock_uds *u = host;

    evl_mod(u->loop, u->listen_fd, on ? EPOLLIN : 0);
}

const struct vsock_host_ops vsock_uds_ops = {
    .connect  = uds_connect,
    .accepted = uds_accepted,
    .read     = uds_read,
    .write    = uds_write,
    .shutdown = uds_shutdown,
    .close    = stream_close,
    .listen   = uds_listen,
};

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

int vsock_uds_check_path(const char *what, const char *path)
{
    const size_t max = sizeof(((struct sockaddr_un *)0)->sun_path) - sizeof(PORT_SUFFIX);

    if (path[0] && strlen(path) <= max)
        return VMM_OK;
    vmm_err("%s: uds-path must be 1 to %zu bytes, connections from the guest append _<port>",
            what, max);
    return VMM_ERR_INVAL;
}

int vsock_uds_open(struct vsock_uds *u)
{
    LIST_INIT(&u->handshakes);
    LIST_INIT(&u->closing);
    u->listen_fd = -1;
    u->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (u->wake_fd < 0) {
        vmm_err("%s: eventfd: %s", u->name, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (evl_add(u->loop, u->wake_fd, EPOLLIN, on_wake, u) != VMM_OK)
        return VMM_ERR_SYS;
    u->listen_fd = unix_listen(u->name, u->path, VSOCK_UDS_MAX_HANDSHAKES);
    if (u->listen_fd < 0)
        return VMM_ERR_SYS;
    return evl_add(u->loop, u->listen_fd, 0, on_listen, u);
}

void vsock_uds_close(struct vsock_uds *u)
{
    struct vsock_stream *s;

    while ((s = LIST_FIRST(&u->handshakes)))
        stream_close(s);
    reap(u);
    if (u->listen_fd >= 0) {
        evl_del(u->loop, u->listen_fd);
        close(u->listen_fd);
        unlink(u->path);
    }
    if (u->wake_fd >= 0) {
        evl_del(u->loop, u->wake_fd);
        close(u->wake_fd);
    }
    u->listen_fd = u->wake_fd = -1;
}
