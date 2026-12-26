/* src/net/tap.c — --netdev tap：打开和设置 TAP 设备
 *
 * 只负责拿到 fd、设置接口和给出可操作的错误提示，收发在 netdev.c。TUNSETIFF 的
 * 语义见 linux drivers/net/tun.c tun_set_iff：
 *   名字不存在   新建一个 TAP，要求调用者在所属 netns 有 CAP_NET_ADMIN；
 *               这样建出来的接口不是 persistent，进程退出就消失
 *   名字已存在   接到这个接口上；预先用 "ip tuntap add ... user <名字>"
 *               建好的接口，属主可以不带特权打开（tun_not_capable）
 *   EBUSY       单队列 TAP 已经被另一个 fd 接着（tun_attach）
 *   EINVAL      同名接口存在但不是 TAP（例如 lo、或者 TUN 模式），
 *               或者多队列属性和接口不一致：IFF_MULTI_QUEUE 必须和接口
 *               建立时一样，预先建好的接口要用 "ip tuntap add ... multi_queue"
 *
 * 多队列接口的每个队列是一个 fd，各自做一次 TUNSETIFF。网络头长度和
 * offload 记在接口上而不是队列上（tun->vnet_hdr_sz、tun->set_features），
 * 每个 fd 都设一遍结果一样，只是省得区分第一个。
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/if_tun.h>

#include "vmm.h"
#include "opts.h"
#include "net/netdev_impl.h"

static const char *const tap_props[] = {
    NETDEV_COMMON_PROPS, "ifname", "queues", "vhost", "rss-fds", NULL
};

/* rss-fds=PROG:MAP。fds 是 -1 表示没给 */
static int parse_rss_fds(const struct opts *o, const char *arg, int fds[2])
{
    const char *v = opts_get(o, "rss-fds");
    char end;

    fds[0] = fds[1] = -1;
    if (!v || (sscanf(v, "%d:%d%c", &fds[0], &fds[1], &end) == 2 && fds[0] >= 0 && fds[1] >= 0))
        return VMM_OK;
    vmm_err("--netdev %s: rss-fds= needs two file numbers, PROG:MAP", arg);
    return VMM_ERR_INVAL;
}

static int tap_parse(struct netdev *nd, const struct opts *o)
{
    const char *ifname = opts_require(o, "ifname");

    if (!ifname)
        return VMM_ERR_INVAL;
    /* 其余字符规则（不能含 '/'、':'、空白等）由内核在 TUNSETIFF 时检查，
     * 这里只管长度，因为它决定能不能放进 ifreq.ifr_name */
    if (!ifname[0] || strlen(ifname) >= IFNAMSIZ) {
        vmm_err("--netdev %s: ifname must be 1 to %d characters",
                nd->arg, IFNAMSIZ - 1);
        return VMM_ERR_INVAL;
    }
    memcpy(nd->tap.ifname, ifname, strlen(ifname) + 1);
    if (opts_get_bool(o, "vhost", false, &nd->vhost) != VMM_OK)
        return VMM_ERR_INVAL;
    return parse_rss_fds(o, nd->arg, nd->tap.rss_fds);
}

/* 接口没 up 时往 TAP 写会得到 EIO（tun_get_user 检查 IFF_UP），guest 发出
 * 的帧全部丢失。这不妨碍启动，接口可以在 VM 运行中再 up，所以只警告。 */
static void warn_if_down(const char *id, const char *ifname)
{
    struct ifreq ifr;
    int s;

    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return;
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, ifname, strlen(ifname) + 1);
    if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && !(ifr.ifr_flags & IFF_UP))
        vmm_warn("netdev %s: TAP %s is down, frames from the guest are "
                 "dropped until 'ip link set %s up'", id, ifname, ifname);
    close(s);
}

/* 打开之后的设置。offload、接收过滤和分流程序无条件清掉：它们都记在接口上，预先建好的持久
 * TAP 会留着上一个使用者的设置。没有网络头的前端拿到 GSO 大帧或者只有部分校验和的帧，既分辨不
 * 出来也处理不了；有网络头的前端在 guest 协商之前也不能收到这些帧。留下的过滤会让发给这个 guest
 * 的帧在内核里无声地消失，留下的分流程序会让帧进错队列 */
static int tap_setup(const char *id, const char *ifname, int fd, bool vnet_hdr)
{
    struct tun_filter accept_all = { .count = 0 };
    int sz = NETDEV_VNET_HDR_LEN, none = -1;

    if (vnet_hdr && ioctl(fd, TUNSETVNETHDRSZ, &sz) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETVNETHDRSZ %d: %s", id, ifname, sz, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (ioctl(fd, TUNSETOFFLOAD, 0UL) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETOFFLOAD 0: %s", id, ifname, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (ioctl(fd, TUNSETTXFILTER, &accept_all) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETTXFILTER: %s", id, ifname, strerror(errno));
        return VMM_ERR_SYS;
    }
    /* EINVAL 是内核不认识这个 ioctl，那样也就不会有程序留下 */
    if (ioctl(fd, TUNSETSTEERINGEBPF, &none) < 0 && errno != EINVAL) {
        vmm_err("netdev %s: TAP %s: TUNSETSTEERINGEBPF: %s", id, ifname, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

static void report_setiff(const char *id, const char *ifname, bool multi, int e)
{
    if (e == EPERM)
        vmm_err("netdev %s: TAP %s: %s; create it beforehand with "
                "'ip tuntap add dev %s mode tap%s user $(id -un)'",
                id, ifname, strerror(e), ifname, multi ? " multi_queue" : "");
    else if (e == EBUSY)
        vmm_err("netdev %s: TAP %s: %s; another process already has it open",
                id, ifname, strerror(e));
    else if (e == EINVAL)
        vmm_err("netdev %s: TAP %s: %s; an interface with this name exists "
                "but is not a %s TAP, or the name is invalid",
                id, ifname, strerror(e), multi ? "multi-queue" : "single-queue");
    else
        vmm_err("netdev %s: TAP %s: TUNSETIFF failed: %s", id, ifname, strerror(e));
}

/* 打开一个队列。ifr 是 TUNSETIFF 的参数，内核会把实际的接口名写回 */
static int tap_open_one(const char *id, struct ifreq *ifr, bool multi, int *fd_out)
{
    struct ifreq req = *ifr;
    int fd;

    fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        vmm_err("netdev %s: open /dev/net/tun: %s (is the tun module loaded?)",
                id, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (ioctl(fd, TUNSETIFF, &req) < 0) {
        report_setiff(id, ifr->ifr_name, multi, errno);
        close(fd);
        return VMM_ERR_SYS;
    }
    if (tap_setup(id, req.ifr_name, fd, (ifr->ifr_flags & IFF_VNET_HDR) != 0) != VMM_OK) {
        close(fd);
        return VMM_ERR_SYS;
    }
    memcpy(ifr->ifr_name, req.ifr_name, IFNAMSIZ);
    *fd_out = fd;
    return VMM_OK;
}

/* 以 IFF_TAP | IFF_NO_PI 打开每个队列；多于一个时加 IFF_MULTI_QUEUE，每个 fd 各做一次
 * TUNSETIFF（第一个不存在时建接口，后面的挂到同一个接口上） */
static int tap_open(struct netdev *nd, int *fds)
{
    const char *id = nd->id, *ifname = nd->tap.ifname;
    unsigned nr_queues = nd->nr_queues;
    bool vnet_hdr = nd->fe.vnet_hdr, multi = nr_queues > 1;
    struct ifreq ifr;
    unsigned i;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI | (vnet_hdr ? IFF_VNET_HDR : 0) |
                    (multi ? IFF_MULTI_QUEUE : 0);
    /* 长度在解析阶段已经限制在 IFNAMSIZ - 1 以内 */
    memcpy(ifr.ifr_name, ifname, strlen(ifname) + 1);
    for (i = 0; i < nr_queues; i++) {
        if (tap_open_one(id, &ifr, multi, &fds[i]) != VMM_OK) {
            while (i--)
                close(fds[i]);
            return VMM_ERR_SYS;
        }
    }
    if (multi)
        vmm_info("netdev %s: TAP %s attached with %u queues%s", id, ifr.ifr_name,
                 nr_queues, vnet_hdr ? " and virtio net headers" : "");
    else
        vmm_info("netdev %s: TAP %s attached%s", id, ifr.ifr_name,
                 vnet_hdr ? " with virtio net headers" : "");
    warn_if_down(id, ifr.ifr_name);
    return VMM_OK;
}

static int tap_set_queue(struct netdev *nd, unsigned qi, bool attach)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = attach ? IFF_ATTACH_QUEUE : IFF_DETACH_QUEUE;
    if (ioctl(nd->q[qi].fd, TUNSETQUEUE, &ifr) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETQUEUE %s: %s", nd->id, nd->tap.ifname,
                attach ? "attach" : "detach", strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* 让 TAP 用 prog_fd 这个 eBPF 程序给每一帧挑队列，-1 恢复内核自己的分流。作用于整个接口 */
static int tap_set_steering(struct netdev *nd, int prog_fd)
{
    if (ioctl(nd->q[0].fd, TUNSETSTEERINGEBPF, &prog_fd) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETSTEERINGEBPF: %s", nd->id, nd->tap.ifname,
                strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* 接口的发送队列长度，也就是每个 TAP 队列最多能积压的帧数。失败时返回 -1 */
static int tap_queue_len(const struct netdev *nd)
{
    struct ifreq ifr;
    int s, r;

    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, nd->tap.ifname, sizeof(nd->tap.ifname));
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    r = s < 0 ? -1 : ioctl(s, SIOCGIFTXQLEN, &ifr);
    if (r < 0)
        vmm_err("netdev %s: TAP %s: SIOCGIFTXQLEN: %s", nd->id, nd->tap.ifname,
                strerror(errno));
    if (s >= 0)
        close(s);
    return r < 0 ? -1 : ifr.ifr_qlen;
}

static int tap_set_offload(struct netdev *nd, unsigned tun_flags)
{
    /* 设置记在接口上，用哪个队列的 fd 都一样；摘下的队列 fd 也能用
     * （它仍连着接口，tun_get 不为 NULL） */
    if (ioctl(nd->q[0].fd, TUNSETOFFLOAD, (unsigned long)tun_flags) < 0) {
        int e = errno;

        vmm_err("netdev %s: TUNSETOFFLOAD 0x%x on TAP %s: %s", nd->id, tun_flags,
                nd->tap.ifname, strerror(e));
        return e == EINVAL ? VMM_ERR_INVAL : VMM_ERR_SYS;
    }
    return VMM_OK;
}

int netdev_rss_open(struct netdev *nd)
{
    int prog = nd->tap.rss_fds[0], map = nd->tap.rss_fds[1];

    if (prog < 0 && rss_steer_load(&prog, &map, NULL, 0) != VMM_OK) {
        int e = errno;

        vmm_err("netdev %s: rss=on: cannot load the eBPF program: %s", nd->id, strerror(e));
        if (e == EPERM)
            vmm_err("netdev %s: loading it needs CAP_BPF; let 'rss-load' do it and pass "
                    "rss-fds=$RSS_FDS (see rss-load --help)", nd->id);
        return VMM_ERR_SYS;
    }
    return rss_steer_open(&nd->tap.steer, nd->id, prog, map);
}

int netdev_set_rss(struct netdev *nd, const struct rss_config *c)
{
    if (c)
        rss_steer_update(&nd->tap.steer, c);
    if (nd->tap.steering == (c != NULL))
        return VMM_OK;
    if (tap_set_steering(nd, c ? nd->tap.steer.prog_fd : -1) != VMM_OK)
        return VMM_ERR_SYS;
    nd->tap.steering = c != NULL;
    return VMM_OK;
}

int netdev_set_rx_filter(struct netdev *nd, bool allmulti, const uint8_t (*addrs)[6],
                         unsigned n)
{
    struct tun_filter *f;
    int r;

    /* 还没打开：tap_open 打开之后就是不过滤，前端的复位状态也是不过滤 */
    if (nd->q[0].fd < 0)
        return VMM_OK;
    f = calloc(1, sizeof(*f) + n * sizeof(f->addr[0]));
    if (!f)
        return VMM_ERR_NOMEM;
    f->flags = allmulti ? TUN_FLT_ALLMULTI : 0;
    f->count = (uint16_t)n;
    if (n)
        memcpy(f->addr, addrs, n * sizeof(f->addr[0]));
    r = ioctl(nd->q[0].fd, TUNSETTXFILTER, f);
    if (r < 0)
        vmm_err("netdev %s: TUNSETTXFILTER with %u addresses on TAP %s: %s", nd->id, n,
                nd->tap.ifname, strerror(errno));
    free(f);
    return r < 0 ? VMM_ERR_SYS : VMM_OK;
}

int netdev_rx_drain(struct netdev *nd)
{
    /* 队列里的帧数不超过接口的发送队列长度，读过这么多之后剩下的都是新到的。
     * 不能只等 EAGAIN：host 一直在发时读不空 */
    int left, len = tap_queue_len(nd);
    unsigned i, dropped = 0;

    if (len < 0)
        return VMM_ERR_SYS;
    for (i = 0; i < nd->nr_queues; i++) {
        struct netdev_queue *q = &nd->q[i];

        for (left = len; left > 0; left--, dropped++) {
            if (read(q->fd, q->rxbuf, sizeof(q->rxbuf)) < 0)
                break;
        }
        if (left > 0 && errno != EAGAIN) {
            vmm_err("netdev %s: read from TAP %s queue %u failed: %s", nd->id,
                    nd->tap.ifname, i, strerror(errno));
            return VMM_ERR_SYS;
        }
    }
    vmm_dbg("netdev %s: drained %u frames from the TAP", nd->id, dropped);
    return VMM_OK;
}

static void tap_close(struct netdev *nd)
{
    netdev_set_rss(nd, NULL);
    rss_steer_close(&nd->tap.steer);
}

const struct netdev_ops netdev_tap_ops = {
    .type        = "tap",
    .help        = "host TAP interface; properties: id, ifname, queues (default 1), "
                   "vhost=on|off (default off), rss-fds=PROG:MAP (files left open by rss-load, "
                   "for a NIC with rss=on when this process has no CAP_BPF)",
    .props       = tap_props,
    .parse       = tap_parse,
    .open        = tap_open,
    .set_queue   = tap_set_queue,
    .set_offload = tap_set_offload,
    .close       = tap_close,
};
