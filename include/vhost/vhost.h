/* include/vhost/vhost.h — 各种 vhost 后端共用的前端：把一个 virtqueue 交给内核
 *
 * vhost 是内核里的 virtqueue 处理方，用户态通过 /dev/vhost-* 字符设备上的
 * ioctl 把队列交给它：环有多大（VRING_NUM）、三块环在哪（VRING_ADDR）、从
 * avail ring 的第几项开始取（VRING_BASE）、驱动的通知从哪个 eventfd 来
 * （VRING_KICK）、处理完要通知驱动时写哪个 eventfd（VRING_CALL）。这几步对
 * vhost-net、vhost-vdpa 等都一样，差别在地址的含义：vhost-net 填本进程的
 * 虚拟地址，vhost-vdpa 填设备看到的 IOVA。调用方算好地址再交进来。
 *
 * kick 填 ioeventfd 用的那个 eventfd 时，guest 写通知寄存器由 KVM 直接唤醒
 * vhost；call 填挂在 KVM 上的 irqfd 时，vhost 写它就由 KVM 注入中断。两头都
 * 不经过本进程，这是数据路径上没有用户态 exit 的原因。
 *
 * 所有函数失败时已带设备名和 errno 记了日志，返回 VMM_ERR_SYS。
 *
 * 参考：linux/vhost.h、linux/vhost_types.h，内核 drivers/vhost/vhost.c。
 */
#ifndef VMM_VHOST_VHOST_H
#define VMM_VHOST_VHOST_H

#include <stdint.h>

/* 一个队列交给 vhost 时的参数，地址按后端的约定填 */
struct vhost_vring_cfg {
    unsigned index;
    unsigned num;
    uint64_t desc;
    uint64_t avail;
    uint64_t used;
    int      kick_fd;
};

/* ioctl 并在失败时记日志。dev 是设备名，what 是 ioctl 的名字 */
int vhost_ioctl(int fd, unsigned long req, void *arg, const char *dev, const char *what);

/* 依次设置大小、起点（0，即刚复位的环）、地址和 kick eventfd */
int vhost_vring_setup(int fd, const char *dev, const struct vhost_vring_cfg *c);

/* 设置队列 index 的 call eventfd */
int vhost_vring_set_call(int fd, const char *dev, unsigned index, int call_fd);

#endif /* VMM_VHOST_VHOST_H */
