/* src/net/vhost_user.c — --netdev vhost-user：帧由另一个进程直接在 guest 的 virtqueue 上收发
 *
 * 这里只有命令行：连接、协商和交出队列都是网卡的事（vhost/user_net.h），帧不经过 netdev 这一层。
 */
#include <string.h>
#include <sys/un.h>

#include "vmm.h"
#include "opts.h"
#include "net/netdev_impl.h"

struct netdev_vhost_user {
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
};

static const char *const vhost_user_props[] = { NETDEV_COMMON_PROPS, "path", "queues", NULL };

static int vhost_user_parse(struct netdev *nd, const struct opts *o)
{
    struct netdev_vhost_user *u = nd->priv;
    const char *path = opts_require(o, "path");

    if (!path)
        return VMM_ERR_INVAL;
    if (!path[0] || strlen(path) >= sizeof(u->path)) {
        vmm_err("--netdev %s: path must be 1 to %zu characters", nd->arg, sizeof(u->path) - 1);
        return VMM_ERR_INVAL;
    }
    memcpy(u->path, path, strlen(path) + 1);
    return VMM_OK;
}

/* 有这个函数表示帧可以带着没做完的校验和与分段来往。对方交来哪些由 feature 协商决定 */
static int vhost_user_set_offload(struct netdev *nd, unsigned tun_flags)
{
    (void)nd; (void)tun_flags;
    return VMM_OK;
}

const char *netdev_vhost_user_path(const struct netdev *nd)
{
    return ((const struct netdev_vhost_user *)nd->priv)->path;
}

const struct netdev_ops netdev_vhost_user_ops = {
    .type        = "vhost-user",
    .help        = "another process works on the queues of a virtio NIC directly: path=SOCKET it "
                   "listens on, queues=N",
    .props       = vhost_user_props,
    .priv_size   = sizeof(struct netdev_vhost_user),
    .parse       = vhost_user_parse,
    .set_offload = vhost_user_set_offload,
};
