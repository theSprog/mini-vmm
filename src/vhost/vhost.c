/* src/vhost/vhost.c — 各种 vhost 后端共用的队列设置，见 include/vhost/vhost.h */
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/vhost.h>

#include "vmm.h"
#include "vhost/vhost.h"

int vhost_ioctl(int fd, unsigned long req, void *arg, const char *dev, const char *what)
{
    if (ioctl(fd, req, arg) < 0) {
        vmm_err("%s: %s failed: %s", dev, what, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

int vhost_vring_setup(int fd, const char *dev, const struct vhost_vring_cfg *c)
{
    struct vhost_vring_state num  = { .index = c->index, .num = c->num };
    struct vhost_vring_state base = { .index = c->index, .num = 0 };
    struct vhost_vring_addr  addr = {
        .index           = c->index,
        .desc_user_addr  = c->desc,
        .avail_user_addr = c->avail,
        .used_user_addr  = c->used,
    };
    struct vhost_vring_file  kick = { .index = c->index, .fd = c->kick_fd };

    if (vhost_ioctl(fd, VHOST_SET_VRING_NUM, &num, dev, "VHOST_SET_VRING_NUM") ||
        vhost_ioctl(fd, VHOST_SET_VRING_BASE, &base, dev, "VHOST_SET_VRING_BASE") ||
        vhost_ioctl(fd, VHOST_SET_VRING_ADDR, &addr, dev, "VHOST_SET_VRING_ADDR") ||
        vhost_ioctl(fd, VHOST_SET_VRING_KICK, &kick, dev, "VHOST_SET_VRING_KICK"))
        return VMM_ERR_SYS;
    vmm_dbg("%s: vring %u: size %u, desc 0x%llx avail 0x%llx used 0x%llx, kick fd %d",
            dev, c->index, c->num, (unsigned long long)c->desc,
            (unsigned long long)c->avail, (unsigned long long)c->used, c->kick_fd);
    return VMM_OK;
}

int vhost_vring_set_call(int fd, const char *dev, unsigned index, int call_fd)
{
    struct vhost_vring_file call = { .index = index, .fd = call_fd };

    return vhost_ioctl(fd, VHOST_SET_VRING_CALL, &call, dev, "VHOST_SET_VRING_CALL");
}
