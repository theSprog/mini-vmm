/* src/net/dgram.c — --netdev dgram：每一帧是一个数据报，交给另一个进程
 *
 * 命令行与 QEMU 的 -netdev dgram 相同。没有连接，也就没有谁先启动、谁重新启动的问题：对方不在时帧就
 * 丢了，在的时候帧就到了。
 *
 * 数据报本来就可以丢，所以对方收不下时这里也丢，不等它：没有连接的 unix 数据报 socket 说不出对方
 * 什么时候又收得下，等的话只能反复试。反方向上，guest 来不及收时帧留在 socket 里，它满了
 * 之后由内核丢掉（UDP）或者让对方知道（unix）。
 *
 * 全部状态只在一个 I/O 线程上访问。
 */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <linux/if_ether.h>

#include "vmm.h"
#include "opts.h"
#include "unix_listen.h"
#include "io/event_loop.h"
#include "net/frame_reader.h"
#include "net/netdev_impl.h"
#include "net/sock_addr.h"
#include "net/wire.h"

struct netdev_dgram {
    struct sock_addr local, remote;

    const char *id;
    struct event_loop *loop;
    size_t   hdr_len;               /* 每帧前面 virtio 网络头的长度，没有时是 0 */
    int      wire_fd;               /* 网线后端这一端 */
    int      fd;                    /* 绑定在 local 上 */
    bool     created;               /* unix 的 path 是自己建的，关闭时删除 */
    size_t   held;                  /* rx 里有一帧网线装不下，长度是这么多 */
    uint64_t lost;                  /* 没有发给对方的帧 */
    uint8_t  rx[FRAME_LEN_MAX + 1]; /* 读满了就说明帧太长 */
    uint8_t  tx[FRAME_LEN_MAX];
};

static const char *const dgram_props[] = { NETDEV_COMMON_PROPS, SOCK_ADDR_PROPS("local."),
                                           SOCK_ADDR_PROPS("remote."), NULL };

static int dgram_parse(struct netdev *nd, const struct opts *o)
{
    struct netdev_dgram *d = nd->priv;

    d->wire_fd = d->fd = -1;
    if (sock_addr_parse(o, "local.", &d->local) != VMM_OK ||
        sock_addr_parse(o, "remote.", &d->remote) != VMM_OK)
        return VMM_ERR_INVAL;
    if (d->local.sa.sa_family != d->remote.sa.sa_family) {
        vmm_err("--netdev %s: local and remote must be addresses of the same kind", nd->arg);
        return VMM_ERR_INVAL;
    }
    return VMM_OK;
}

/* guest 发来的帧。第一次失败说出原因，之后只计数 */
static void send_frames(struct netdev_dgram *d)
{
    ssize_t n;
    int i;

    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        n = wire_recv(d->wire_fd, d->hdr_len, d->tx, sizeof(d->tx));
        if (n < 0)
            return;
        if (sendto(d->fd, d->tx, (size_t)n, MSG_NOSIGNAL, &d->remote.sa, d->remote.len) >= 0)
            continue;
        if (d->lost++ == 0)
            vmm_warn("netdev %s: a frame of %zd bytes to %s was lost: %s (further ones are only "
                     "counted)", d->id, n, d->remote.text, strerror(errno));
    }
}

static void hold(struct netdev_dgram *d, size_t len)
{
    d->held = len;
    evl_mod(d->loop, d->fd, len ? 0 : EPOLLIN);
    evl_mod(d->loop, d->wire_fd, len ? EPOLLIN | EPOLLOUT : EPOLLIN);
}

static void on_dgrams(void *opaque, int fd, uint32_t events)
{
    struct netdev_dgram *d = opaque;
    ssize_t n;
    int i;

    (void)events;
    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        n = recv(fd, d->rx, sizeof(d->rx), 0);
        /* 之前发出的一个数据报到达时对方还没有启动。报告一次就清除了，和收没有关系 */
        if (n < 0 && errno == ECONNREFUSED)
            continue;
        if (n < 0)
            return;
        if (n < ETH_HLEN || (size_t)n == sizeof(d->rx))
            continue;
        if (!wire_send(d->wire_fd, d->hdr_len, d->rx, (size_t)n)) {
            hold(d, (size_t)n);
            return;
        }
    }
}

static void on_wire(void *opaque, int fd, uint32_t events)
{
    struct netdev_dgram *d = opaque;

    if ((events & EPOLLOUT) && d->held && wire_send(fd, d->hdr_len, d->rx, d->held))
        hold(d, 0);
    if (events & EPOLLIN)
        send_frames(d);
}

static int open_socket(struct netdev_dgram *d)
{
    char what[64];

    snprintf(what, sizeof(what), "netdev %s", d->id);
    if (d->local.sa.sa_family == AF_UNIX) {
        d->fd = unix_bind(what, d->local.un.sun_path, SOCK_DGRAM);
        d->created = d->fd >= 0;
        return d->created ? VMM_OK : VMM_ERR_SYS;
    }
    d->fd = socket(d->local.sa.sa_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    /* connect 之后内核只收对方发来的，别人送来的不会进 guest */
    if (d->fd < 0 || bind(d->fd, &d->local.sa, d->local.len) < 0 ||
        connect(d->fd, &d->remote.sa, d->remote.len) < 0) {
        vmm_err("%s: from %s to %s: %s", what, d->local.text, d->remote.text, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* 事件循环已经停止，可能也已经释放了 */
static void dgram_close(struct netdev *nd)
{
    struct netdev_dgram *d = nd->priv;

    if (d->lost)
        vmm_info("netdev %s: %llu frames to %s were lost", nd->id, (unsigned long long)d->lost,
                 d->remote.text);
    d->lost = 0;
    if (d->wire_fd >= 0)
        close(d->wire_fd);
    if (d->fd >= 0)
        close(d->fd);
    d->wire_fd = d->fd = -1;
    if (d->created)
        unlink(d->local.un.sun_path);
    d->created = false;
}

/* 失败时已经登记的不用去掉：打开失败时整个 VMM 不会启动，事件循环不会运行 */
static int dgram_open(struct netdev *nd, int *fds)
{
    struct netdev_dgram *d = nd->priv;
    int pair[2], r;

    d->id = nd->id;
    d->loop = nd->q[0].loop;
    d->hdr_len = nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    r = wire_pair(nd->id, pair);
    if (r != VMM_OK)
        return r;
    d->wire_fd = pair[1];
    r = open_socket(d);
    if (r == VMM_OK)
        r = evl_add(d->loop, d->fd, EPOLLIN, on_dgrams, d);
    if (r == VMM_OK)
        r = evl_add(d->loop, d->wire_fd, EPOLLIN, on_wire, d);
    if (r != VMM_OK) {
        close(pair[0]);
        dgram_close(nd);
        return r;
    }
    fds[0] = pair[0];
    vmm_info("netdev %s: frames go from %s to %s", nd->id, d->local.text, d->remote.text);
    return VMM_OK;
}

const struct netdev_ops netdev_dgram_ops = {
    .type  = "dgram",
    .help  = "every frame is a datagram to another process (QEMU, this VMM), no offloads; "
             "properties: id, and for both local and remote: local.type=unix,local.path=PATH or "
             "local.type=inet,local.host=ADDRESS,local.port=PORT",
    .props = dgram_props,
    .priv_size = sizeof(struct netdev_dgram),
    .parse = dgram_parse,
    .open  = dgram_open,
    .close = dgram_close,
};
