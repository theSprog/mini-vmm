/* src/net/user.c — --netdev user：用户态协议栈做网线的另一端
 *
 * 协议栈（include/usernet/usernet.h）和 netdev 的公共部分之间是一对 SOCK_SEQPACKET 的 unix
 * socket，公共部分把其中一端当成 TAP 一样读写：
 *
 *   guest → netdev_send → [socket] → user_on_frames → usernet_input
 *   guest ← rx_read_batch ← [socket] ← user_output ← usernet_input
 *
 * 直接调用函数可以省掉两次系统调用，但是公共部分要的几件事得自己再做一遍，这对 socket 都已经
 * 有了：每次读写正好一帧；guest 没有空闲缓冲时帧停在 socket 里，满了之后 EAGAIN 告诉协议栈
 * 慢下来；发送的线程（可能是 vCPU 线程，还拿着设备的锁）只管写，协议栈总是在 I/O 线程上跑，
 * 所以协议栈不需要锁，也不会在发送的调用栈里回过头来调用网卡。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <linux/virtio_net.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "net/netdev_impl.h"
#include "usernet/usernet.h"

struct netdev_user {
    const char     *id;
    struct usernet *stack;
    int             fd;         /* 协议栈这一端 */
    size_t          hdr_len;    /* 每帧前面 virtio 网络头的长度，没有时是 0 */
    /* 比最长的帧多一个字节：读满了就说明帧太长，协议栈会按长度丢掉它。网络头的长度是 4 的
     * 倍数，所以有没有它都不影响帧的对齐 */
    _Alignas(4) uint8_t buf[USERNET_FRAME_ALIGN + NETDEV_VNET_HDR_LEN + USERNET_FRAME_MAX + 1];
};

_Static_assert(NETDEV_VNET_HDR_LEN % 4 == 0, "frame alignment with a virtio net header");

static const char *const user_props[] = { NETDEV_COMMON_PROPS, NULL };

static int user_parse(struct netdev *nd, const struct opts *o)
{
    (void)nd;
    (void)o;
    return VMM_OK;
}

/* 协议栈生成了一帧。校验和总是已经算好、长度不超过 MTU，所以网络头全 0 就对 */
static bool user_output(void *opaque, const uint8_t *frame, size_t len)
{
    static const struct virtio_net_hdr_v1 no_offload;
    struct netdev_user *u = opaque;
    struct iovec iov[2] = {
        { (void *)&no_offload, u->hdr_len },
        { (void *)frame, len },
    };

    if (writev(u->fd, iov, 2) >= 0)
        return true;
    if (errno != EAGAIN)
        vmm_warn("netdev %s: write to the NIC: %s", u->id, strerror(errno));
    return false;
}

static uint64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* guest 发来了帧。每次最多处理一批，让同一个线程上别的 fd 也有机会；剩下的下一轮还会报上来 */
static void user_on_frames(void *opaque, int fd, uint32_t events)
{
    struct netdev_user *u = opaque;
    uint8_t *start = u->buf + USERNET_FRAME_ALIGN;
    ssize_t n;
    int i;

    (void)events;
    usernet_set_time(u->stack, now_ms());
    for (i = 0; i < NETDEV_RX_BATCH; i++) {
        n = recv(fd, start, sizeof(u->buf) - USERNET_FRAME_ALIGN, 0);
        if (n < 0) {
            if (errno != EAGAIN && errno != EINTR)
                vmm_warn("netdev %s: read from the NIC: %s", u->id, strerror(errno));
            return;
        }
        /* 前端登记了要网络头，每帧就一定带着它。没有给 guest 任何 offload，里面没有要做的事 */
        if ((size_t)n < u->hdr_len)
            continue;
        usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len);
    }
}

static int user_open(struct netdev *nd, int *fds)
{
    struct netdev_user *u;
    int sv[2], r;

    u = calloc(1, sizeof(*u));
    if (!u)
        return VMM_ERR_NOMEM;
    u->id = nd->id;
    u->hdr_len = nd->fe.vnet_hdr ? NETDEV_VNET_HDR_LEN : 0;
    u->stack = usernet_create(nd->id, user_output, u);
    if (!u->stack) {
        free(u);
        return VMM_ERR_NOMEM;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        vmm_err("netdev %s: socketpair: %s", nd->id, strerror(errno));
        r = VMM_ERR_SYS;
        goto fail;
    }
    u->fd = sv[1];
    r = evl_add(nd->q[0].loop, u->fd, EPOLLIN, user_on_frames, u);
    if (r != VMM_OK) {
        close(sv[0]);
        close(sv[1]);
        goto fail;
    }
    nd->user_stack = u;
    fds[0] = sv[0];
    vmm_info("netdev %s: user network 10.0.2.0/24, gateway 10.0.2.2, DHCP from 10.0.2.15", nd->id);
    return VMM_OK;
fail:
    usernet_destroy(u->stack);
    free(u);
    return r;
}

/* 只列出不为 0 的计数：丢了帧又没有别的迹象时，从这里看出是哪一层、因为什么 */
static void report_counters(const struct netdev_user *u)
{
    char line[1024];
    size_t len = 0;
    int c;

    line[0] = '\0';
    for (c = 0; c < USERNET_NR_COUNTERS && len < sizeof(line); c++) {
        uint64_t v = usernet_counter(u->stack, c);

        if (v)
            len += (size_t)snprintf(line + len, sizeof(line) - len, " %s %llu",
                                    usernet_counter_name(c), (unsigned long long)v);
    }
    vmm_info("netdev %s: user network:%s", u->id, line[0] ? line : " no frames");
}

static void user_close(struct netdev *nd)
{
    struct netdev_user *u = nd->user_stack;

    if (!u)
        return;
    nd->user_stack = NULL;
    report_counters(u);
    close(u->fd);
    usernet_destroy(u->stack);
    free(u);
}

const struct netdev_ops netdev_user_ops = {
    .type  = "user",
    .help  = "a gateway and DHCP server inside this process at 10.0.2.2, no privileges and "
             "no host interface needed; properties: id",
    .props = user_props,
    .parse = user_parse,
    .open  = user_open,
    .close = user_close,
};
