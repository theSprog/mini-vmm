/* src/net/af_xdp.c — --netdev af-xdp：直接在一个网卡队列上收发，绕过 host 的协议栈
 *
 * 环和 UMEM 在 net/xsk.h。这里是命令行、和网卡前端的接口，以及接口被停用、删除时怎么办。
 *
 * VMM 自己不要权限：挂 XDP 程序和建 socket 由 build/xdp-load 代办，fds=SOCKET:MAP 接过来。
 *
 * 这个 socket 只在有帧可收、可发时叫醒等待者，接口停用或者删除之后 poll 什么也不报（net/xdp/xsk.c 的
 * xsk_poll 在 xsk_check_common 失败时返回 0），epoll 也就永远没有事件。所以另开一个 netlink socket 听
 * 接口的变化，听到之后问 AF_XDP socket 自己现在是什么状态：接口搬到别的 namespace 再搬回来时名字和
 * 编号都没有变，socket 却已经不能用了，只有它自己知道。
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev_impl.h"
#include "net/xdp_prog.h"
#include "net/xsk.h"

struct netdev_af_xdp {
    char     ifname[IFNAMSIZ];
    unsigned queue;
    int      fds[2];                /* fds= 给的 socket 和 map，交出去之后是 -1 */

    struct xsk xsk;
    int      link_fd;               /* netlink */
    int      down;                  /* 原子访问：0，或者发不出去的原因 ENETDOWN、ENXIO */
    char     who[80];
};

static const char *const af_xdp_props[] = { NETDEV_COMMON_PROPS, "ifname", "ifqueue", "fds", NULL };

static int af_xdp_parse(struct netdev *nd, const struct opts *o)
{
    struct netdev_af_xdp *a = nd->priv;
    const char *ifname = opts_require(o, "ifname"), *fds = opts_require(o, "fds");
    char end;

    a->link_fd = a->xsk.fd = -1;
    if (!ifname || !fds)
        return VMM_ERR_INVAL;
    if (!ifname[0] || strlen(ifname) >= sizeof(a->ifname)) {
        vmm_err("--netdev %s: ifname must be 1 to %d characters", nd->arg, IFNAMSIZ - 1);
        return VMM_ERR_INVAL;
    }
    memcpy(a->ifname, ifname, strlen(ifname) + 1);
    if (sscanf(fds, "%d:%d%c", &a->fds[0], &a->fds[1], &end) != 2 || a->fds[0] < 0 ||
        a->fds[1] < 0) {
        vmm_err("--netdev %s: fds= needs two file numbers, SOCKET:MAP, from build/xdp-load",
                nd->arg);
        return VMM_ERR_INVAL;
    }
    return opts_get_uint(o, "ifqueue", 0, XDP_MAX_QUEUES - 1, 0, &a->queue);
}

/* ------------------------------------------------------------------ */
/* 收发                                                                */
/* ------------------------------------------------------------------ */

static size_t hdr_len(const struct netdev *nd)
{
    return nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
}

_Static_assert(NETDEV_VNET_HDR_LEN <= XSK_HEADROOM, "the header goes in front of the frame");

static ssize_t af_xdp_recv(struct netdev *nd, unsigned qi, const uint8_t **frame)
{
    struct netdev_af_xdp *a = nd->priv;
    const size_t hdr = hdr_len(nd);
    uint8_t *p;
    ssize_t n = xsk_recv(&a->xsk, &p);

    if (n < 0)
        return n;
    /* 全零的网络头：没有留着没做完的校验和与分段 */
    memset(p - hdr, 0, hdr);
    *frame = p - hdr;
    return n + (ssize_t)hdr;
}

static ssize_t af_xdp_send(struct netdev *nd, unsigned qi, const struct iovec *iov, int iovcnt)
{
    struct netdev_af_xdp *a = nd->priv;
    const size_t hdr = hdr_len(nd);
    const int down = __atomic_load_n(&a->down, __ATOMIC_SEQ_CST);
    ssize_t n;

    if (down) {
        errno = down;
        return -1;
    }
    n = xsk_send(&a->xsk, hdr, iov, iovcnt);
    /* 块用完了，可能只是这一批还没有让内核去发 */
    if (n < 0 && errno == EAGAIN) {
        xsk_kick(&a->xsk);
        n = xsk_send(&a->xsk, hdr, iov, iovcnt);
    }
    return n < 0 ? n : n + (ssize_t)hdr;
}

static bool af_xdp_send_end(struct netdev *nd, unsigned qi)
{
    struct netdev_af_xdp *a = nd->priv;

    /* 接口的问题由 on_link_change 处理，那时可写的事件反正也不会来 */
    return xsk_kick(&a->xsk) == EAGAIN;
}

/* ------------------------------------------------------------------ */
/* 接口的变化                                                          */
/* ------------------------------------------------------------------ */

/* 一次什么都不发的发送。错误分得出接口停用（ENETDOWN）和 socket 不再绑着接口（ENXIO） */
static int query_link(const struct netdev_af_xdp *a)
{
    if (sendto(a->xsk.fd, NULL, 0, MSG_DONTWAIT, NULL, 0) < 0 &&
        (errno == ENETDOWN || errno == ENXIO))
        return errno;
    return 0;
}

/* 返回状态有没有变 */
static bool update_link(struct netdev_af_xdp *a)
{
    const int down = query_link(a);

    if (down == __atomic_load_n(&a->down, __ATOMIC_SEQ_CST))
        return false;
    __atomic_store_n(&a->down, down, __ATOMIC_SEQ_CST);
    if (down == ENXIO)
        vmm_err("%s: the interface %s is gone, frames are dropped from now on; it takes a new "
                "socket, so a restart, to use it again", a->who, a->ifname);
    else if (down)
        vmm_warn("%s: the interface %s is down, frames are dropped until it is up", a->who,
                 a->ifname);
    else
        vmm_info("%s: the interface %s is up", a->who, a->ifname);
    return true;
}

static void on_link_change(void *opaque, int fd, uint32_t events)
{
    struct netdev *nd = opaque;
    char buf[8192];

    (void)events;
    /* 内容不看，只当作信号。收得太慢、丢了几条（ENOBUFS）也没有关系，后面照样会问 */
    while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) >= 0 || errno == ENOBUFS || errno == EINTR)
        ;
    /* 前端可能正等着可写的事件，而它在接口停用期间不会来：让前端再发，帧现在会被丢掉。恢复时，这次
     * 调用也让 epoll 重新看一遍 socket */
    if (update_link(nd->priv))
        netdev_retry_send(nd, 0);
}

static int watch_link(struct netdev *nd)
{
    struct netdev_af_xdp *a = nd->priv;
    const struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK };

    a->link_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    if (a->link_fd < 0 || bind(a->link_fd, (const struct sockaddr *)&sa, sizeof(sa)) < 0) {
        vmm_err("%s: cannot watch the interface: %s", a->who, strerror(errno));
        return VMM_ERR_SYS;
    }
    return evl_add(nd->q[0].loop, a->link_fd, EPOLLIN, on_link_change, nd);
}

/* ------------------------------------------------------------------ */
/* 打开与关闭                                                          */
/* ------------------------------------------------------------------ */

static void drop_fds(struct netdev_af_xdp *a)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (a->fds[i] >= 0)
            close(a->fds[i]);
        a->fds[i] = -1;
    }
}

static void report_drops(const struct netdev_af_xdp *a)
{
    const struct xdp_statistics s = xsk_statistics(&a->xsk);
    const unsigned long long no_chunk = s.rx_dropped + s.rx_ring_full;

    if (no_chunk)
        vmm_info("%s: the kernel dropped %llu received frames, too long or no free UMEM chunk",
                 a->who, no_chunk);
    if (s.rx_invalid_descs || s.tx_invalid_descs)
        vmm_warn("%s: the kernel refused %llu fill and %llu tx descriptors", a->who,
                 (unsigned long long)s.rx_invalid_descs, (unsigned long long)s.tx_invalid_descs);
}

static void af_xdp_close(struct netdev *nd)
{
    struct netdev_af_xdp *a = nd->priv;

    if (a->link_fd >= 0)
        close(a->link_fd);
    a->link_fd = -1;
    if (a->xsk.fd >= 0) {
        report_drops(a);
        xsk_close(&a->xsk);
    }
}

/* 接口的编号和 MTU。失败时已打印原因 */
static int find_interface(const struct netdev_af_xdp *a, unsigned *ifindex, uint32_t *chunk)
{
    struct ifreq ifr = { 0 };
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), r;

    memcpy(ifr.ifr_name, a->ifname, sizeof(ifr.ifr_name));
    *ifindex = if_nametoindex(a->ifname);
    r = *ifindex && s >= 0 ? ioctl(s, SIOCGIFMTU, &ifr) : -1;
    if (r < 0)
        vmm_err("%s: interface %s: %s", a->who, a->ifname, strerror(errno));
    if (s >= 0)
        close(s);
    if (r < 0)
        return VMM_ERR_SYS;
    *chunk = xsk_chunk_size((unsigned)ifr.ifr_mtu);
    if (*chunk)
        return VMM_OK;
    vmm_err("%s: %s has an MTU of %d, one UMEM chunk holds frames up to an MTU of %u", a->who,
            a->ifname, ifr.ifr_mtu, xsk_frame_max(4096) - 18);
    return VMM_ERR_INVAL;
}

static int af_xdp_open(struct netdev *nd, int *fds)
{
    struct netdev_af_xdp *a = nd->priv;
    unsigned ifindex;
    uint32_t chunk;
    int r;

    snprintf(a->who, sizeof(a->who), "netdev %s", nd->id);
    r = find_interface(a, &ifindex, &chunk);
    /* 先听再绑，绑好之后的变化一个也不会漏 */
    if (r == VMM_OK)
        r = watch_link(nd);
    if (r != VMM_OK)
        goto fail;
    r = xsk_open(&a->xsk, a->who, a->fds[0], ifindex, a->queue, chunk);
    a->fds[0] = -1;
    if (r != VMM_OK)
        goto fail;
    r = VMM_ERR_SYS;
    if (xdp_prog_set_socket(a->fds[1], a->queue, a->xsk.fd) < 0) {
        vmm_err("%s: cannot put the socket in the map for queue %u: %s", a->who, a->queue,
                strerror(errno));
        goto fail;
    }
    /* 公共部分会关掉它拿到的 fd，AF_XDP socket 本身由 xsk_close 关 */
    fds[0] = dup(a->xsk.fd);
    if (fds[0] < 0) {
        vmm_err("%s: dup: %s", a->who, strerror(errno));
        goto fail;
    }
    drop_fds(a);
    vmm_info("%s: AF_XDP on queue %u of %s, %s, %u chunks of %u bytes in each direction", a->who,
             a->queue, a->ifname, xsk_is_zerocopy(&a->xsk) ? "zero-copy" : "copy mode", XSK_RING,
             chunk);
    update_link(a);
    return VMM_OK;
fail:
    drop_fds(a);
    af_xdp_close(nd);
    return r;
}

const struct netdev_ops netdev_af_xdp_ops = {
    .type      = "af-xdp",
    .help      = "one queue of a network interface, past the network stack of the host, no "
                 "offloads: ifname=NAME, ifqueue=N (default 0), fds=SOCKET:MAP from build/xdp-load "
                 "(see its --help)",
    .props     = af_xdp_props,
    .priv_size = sizeof(struct netdev_af_xdp),
    .parse     = af_xdp_parse,
    .open      = af_xdp_open,
    .recv      = af_xdp_recv,
    .send      = af_xdp_send,
    .send_end  = af_xdp_send_end,
    .close     = af_xdp_close,
};
