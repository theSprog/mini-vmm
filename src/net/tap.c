/* src/net/tap.c — 打开 TAP 设备
 *
 * 只负责拿到 fd 和给出可操作的错误提示，收发在 netdev.c。TUNSETIFF 的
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
#include <string.h>
#include <unistd.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/if_tun.h>

#include "vmm.h"
#include "net/netdev.h"
#include "net/tap.h"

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

int tap_open(const char *id, const char *ifname, bool vnet_hdr, unsigned nr_queues,
             int *fds)
{
    bool multi = nr_queues > 1;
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

int tap_set_queue(const char *id, const char *ifname, int fd, bool attach)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = attach ? IFF_ATTACH_QUEUE : IFF_DETACH_QUEUE;
    if (ioctl(fd, TUNSETQUEUE, &ifr) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETQUEUE %s: %s", id, ifname,
                attach ? "attach" : "detach", strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

int tap_set_steering(const char *id, const char *ifname, int fd, int prog_fd)
{
    if (ioctl(fd, TUNSETSTEERINGEBPF, &prog_fd) < 0) {
        vmm_err("netdev %s: TAP %s: TUNSETSTEERINGEBPF: %s", id, ifname, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

int tap_queue_len(const char *id, const char *ifname)
{
    struct ifreq ifr;
    int s, r;

    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, ifname, strlen(ifname) + 1);
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    r = s < 0 ? -1 : ioctl(s, SIOCGIFTXQLEN, &ifr);
    if (r < 0)
        vmm_err("netdev %s: TAP %s: SIOCGIFTXQLEN: %s", id, ifname, strerror(errno));
    if (s >= 0)
        close(s);
    return r < 0 ? -1 : ifr.ifr_qlen;
}
