/* src/chardev/socket.c — unix socket 后端：--chardev socket,id=ID,path=PATH,server=on,wait=off
 *
 * VMM 在 PATH 上监听，同一时间只服务一个客户端：连上之后监听 fd 从事件循环
 * 摘掉，后来的连接留在内核的 backlog 里，前一个断开、它发来的字节全部交给
 * 前端之后才接受下一个。两个客户端的字节如果交错着交给同一个端口，guest
 * 分不清哪个字节是谁的。
 *
 * 只接受 server=on,wait=off，并且两个都要写：QEMU 的 server=off（主动去
 * 连）和 wait=on（启动 guest 前等客户端）是不同的行为，写在命令行上意思
 * 要和 QEMU 一样，所以没实现的写法报错，而不是悄悄换成这一种。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "chardev/chardev_impl.h"

struct chr_socket {
    char    *path;
    int      listen_fd;
    int      fd;            /* 当前客户端，没有时为 -1 */
    bool     input_on;      /* 读客户端的输入 */
    bool     want_out;      /* 写不下了，等 EPOLLOUT */
    /* 暂停读的时候对端断开了：EPOLLHUP 不受 evl_mod 的事件掩码约束，
     * 一直报会让 I/O 线程空转，所以先把 fd 从事件循环摘掉，恢复读时
     * 再加回来，那时读到剩下的字节和 EOF */
    bool     detached;
    bool     created;       /* path 是自己建的，关闭时删除 */
};

static struct chr_socket *sk(const struct chardev *c)
{
    return c->priv;
}

static int socket_parse(struct chardev *c, const struct opts *o)
{
    const char *path = opts_require(o, "path");
    struct sockaddr_un sa;
    struct chr_socket *s;
    bool server, wait;

    if (!path)
        return VMM_ERR_INVAL;
    if (!path[0] || strlen(path) >= sizeof(sa.sun_path)) {
        vmm_err("%s %s: path must be 1 to %zu bytes", o->what, o->arg, sizeof(sa.sun_path) - 1);
        return VMM_ERR_INVAL;
    }
    if (!opts_get(o, "server") || !opts_get(o, "wait")) {
        vmm_err("%s %s: server=on,wait=off must be given (the VMM listens on the path "
                "and starts the guest without waiting for a client)", o->what, o->arg);
        return VMM_ERR_INVAL;
    }
    if (opts_get_bool(o, "server", false, &server) != VMM_OK ||
        opts_get_bool(o, "wait", true, &wait) != VMM_OK)
        return VMM_ERR_INVAL;
    if (!server || wait) {
        vmm_err("%s %s: only server=on,wait=off is supported", o->what, o->arg);
        return VMM_ERR_INVAL;
    }
    s = calloc(1, sizeof(*s));
    if (!s)
        return VMM_ERR_NOMEM;
    s->path = strdup(path);
    if (!s->path) {
        free(s);
        return VMM_ERR_NOMEM;
    }
    s->listen_fd = -1;
    s->fd = -1;
    c->priv = s;
    return VMM_OK;
}

static uint32_t client_events(const struct chr_socket *s)
{
    return (s->input_on ? EPOLLIN : 0) | (s->want_out ? EPOLLOUT : 0);
}

static void update_events(struct chardev *c)
{
    struct chr_socket *s = sk(c);

    if (s->fd >= 0 && !s->detached)
        evl_mod(c->loop, s->fd, client_events(s));
}

static void on_listen(void *opaque, int fd, uint32_t events);

static int listen_on(struct chardev *c)
{
    struct chr_socket *s = sk(c);

    return evl_add(c->loop, s->listen_fd, EPOLLIN, on_listen, c);
}

static void drop_client(struct chardev *c)
{
    struct chr_socket *s = sk(c);

    if (!s->detached)
        evl_del(c->loop, s->fd);
    close(s->fd);
    s->fd = -1;
    s->detached = false;
    s->want_out = false;
}

static void on_client(void *opaque, int fd, uint32_t events)
{
    struct chardev *c = opaque;
    struct chr_socket *s = sk(c);
    ssize_t n;

    if (events & EPOLLOUT) {
        s->want_out = false;
        update_events(c);
        chardev_writable(c);
    }
    if (!s->input_on) {
        /* 同一批结果里暂停之前的 EPOLLIN 也会走到这里，只有挂断要摘 */
        if (events & (EPOLLHUP | EPOLLERR)) {
            evl_del(c->loop, fd);
            s->detached = true;
        }
        return;
    }
    if (!(events & (EPOLLIN | EPOLLHUP | EPOLLERR)))
        return;
    /* 读输入只在暂存为空时发生（不空就是前端放不下，读已经停了） */
    n = read(fd, c->buf, sizeof(c->buf));
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {
        if (n < 0)
            vmm_dbg("chardev %s: read: %s", c->id, strerror(errno));
        vmm_dbg("chardev %s: client disconnected", c->id);
        drop_client(c);
        chardev_peer_closed(c);
        return;
    }
    c->off = 0;
    c->len = (size_t)n;
    chardev_input(c);
}

static void on_listen(void *opaque, int fd, uint32_t events)
{
    struct chardev *c = opaque;
    struct chr_socket *s = sk(c);
    int cfd;

    (void)events;
    cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED)
            vmm_warn("chardev %s: accept: %s", c->id, strerror(errno));
        return;
    }
    s->input_on = true;
    s->want_out = false;
    s->detached = false;
    if (evl_add(c->loop, cfd, EPOLLIN, on_client, c) != VMM_OK) {
        vmm_warn("chardev %s: cannot watch the client, connection closed", c->id);
        close(cfd);
        return;
    }
    s->fd = cfd;
    evl_del(c->loop, fd);
    c->stats.connects++;
    vmm_dbg("chardev %s: client connected", c->id);
    chardev_event(c, CHARDEV_OPENED);
}

/* 已存在的 path 是 socket 时删掉重建（上次运行留下的），别的文件不碰 */
static int unlink_stale(const char *id, const char *path)
{
    struct stat st;

    if (lstat(path, &st) != 0)
        return errno == ENOENT ? VMM_OK : VMM_ERR_SYS;
    if (!S_ISSOCK(st.st_mode)) {
        vmm_err("chardev %s: %s exists and is not a socket", id, path);
        return VMM_ERR_INVAL;
    }
    unlink(path);
    return VMM_OK;
}

static int socket_open(struct chardev *c)
{
    struct chr_socket *s = sk(c);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int r;

    r = unlink_stale(c->id, s->path);
    if (r != VMM_OK)
        return r;
    s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->listen_fd < 0) {
        vmm_err("chardev %s: socket: %s", c->id, strerror(errno));
        return VMM_ERR_SYS;
    }
    memcpy(sa.sun_path, s->path, strlen(s->path) + 1);
    if (bind(s->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        vmm_err("chardev %s: bind %s: %s", c->id, s->path, strerror(errno));
        goto fail;
    }
    s->created = true;
    if (listen(s->listen_fd, 1) != 0) {
        vmm_err("chardev %s: listen %s: %s", c->id, s->path, strerror(errno));
        goto fail;
    }
    if (listen_on(c) != VMM_OK)
        goto fail;
    return VMM_OK;
fail:
    if (s->created)
        unlink(s->path);
    s->created = false;
    close(s->listen_fd);
    s->listen_fd = -1;
    return VMM_ERR_SYS;
}

static ssize_t socket_write(struct chardev *c, const void *buf, size_t len)
{
    struct chr_socket *s = sk(c);
    ssize_t n;

    if (s->want_out)
        return 0;
    n = send(s->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
        /* 对端没了。断开留给读路径处理（EPOLLHUP / EOF），这里不能回调前端 */
        vmm_dbg("chardev %s: send: %s", c->id, strerror(errno));
        return -1;
    }
    if (n < 0)
        n = 0;
    if ((size_t)n < len) {
        s->want_out = true;
        update_events(c);
    }
    return n;
}

static void socket_set_input(struct chardev *c, bool on)
{
    struct chr_socket *s = sk(c);

    if (s->fd < 0 || s->input_on == on)
        return;
    s->input_on = on;
    if (on && s->detached) {
        s->detached = false;
        if (evl_add(c->loop, s->fd, client_events(s), on_client, c) != VMM_OK) {
            vmm_warn("chardev %s: cannot watch the client again, connection closed", c->id);
            close(s->fd);
            s->fd = -1;
            chardev_peer_closed(c);
        }
        return;
    }
    update_events(c);
}

static bool socket_connected(const struct chardev *c)
{
    return sk(c)->fd >= 0;
}

static void socket_closed(struct chardev *c)
{
    if (listen_on(c) != VMM_OK)
        vmm_warn("chardev %s: cannot listen again, no further clients", c->id);
}

static void socket_close(struct chardev *c)
{
    struct chr_socket *s = sk(c);

    if (s->fd >= 0)
        drop_client(c);
    if (s->listen_fd >= 0) {
        evl_del(c->loop, s->listen_fd);
        close(s->listen_fd);
        s->listen_fd = -1;
    }
    if (s->created)
        unlink(s->path);
    free(s->path);
    free(s);
    c->priv = NULL;
}

static const char *const socket_props[] = { "backend", "id", "path", "server", "wait", NULL };

const struct chardev_ops chardev_socket_ops = {
    .type      = "socket",
    .help      = "unix socket the VMM listens on, one client at a time; "
                 "properties: id, path, server=on, wait=off",
    .props     = socket_props,
    .parse     = socket_parse,
    .open      = socket_open,
    .write     = socket_write,
    .set_input = socket_set_input,
    .connected = socket_connected,
    .closed    = socket_closed,
    .close     = socket_close,
};
