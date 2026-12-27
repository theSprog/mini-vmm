/* include/vhost/user_dev.h — 整台都由 vhost-user 后端进程处理的 virtio 设备
 *
 * 一个 offloaded 的 virtio_dev（virtio/virtio.h 文件头）：每个队列都交给后端，提供给 guest 的
 * feature 也来自后端。它不知道设备类型：调用方用 struct vhost_user_class 说明是什么设备、哪些
 * feature 可以提供、配置空间从哪来。于是块设备、文件系统等共用这一份。协议和停环的次序见
 * vhost/user.h。
 *
 * 后端断开时设备置 NEEDS_RESET；之后驱动复位设备重新协商时 FEATURES_OK 被拒绝，因为没有人
 * 处理队列了。
 */
#ifndef VMM_VHOST_USER_DEV_H
#define VMM_VHOST_USER_DEV_H

#include "vhost/user.h"

/* 设备类型 */
struct vhost_user_class {
    uint16_t device_id;             /* linux/virtio_ids.h */
    /* 设备类型自己的 feature 里可以提供给 guest 的，实际提供的是它和后端
     * feature 的交集。不能照单全收：有的位要求本进程配合，例如允许驱动写配置
     * 空间的位 */
    uint64_t features;
    uint16_t queue_size;            /* 每个队列的最大 Queue Size，2 的幂 */
    /* 其中有多少个队列各有专门的用途，数量不随 vCPU 增加，编号在其余队列之前 */
    uint16_t fixed_queues;
    unsigned config_len;            /* 配置空间的长度，不超过 VHOST_USER_MAX_CONFIG */
    /* true：配置空间由后端提供，打开时读一次进 config。false：内容由调用方填，
     * 后端不必支持 CONFIG */
    bool     backend_config;
};

struct vhost_user_dev {
    struct virtio_dev vd;           /* 必须是第一个成员，回调里由 vd 转回 */
    struct vhost_user vu;
};

/* 连接 path，按 cls 和后端填好 d->vd，把 guest RAM 交给后端，eventfd 登记到还没
 * 启动的事件循环 loop。之后由调用方把 &d->vd 交给 transport。d 已清零。
 *
 * nr_queues 不含 cls->fixed_queues，它们总是有的。为 0 时取 vCPU 数和后端在专用
 * 队列之外还支持的队列数里较小的，否则必须不超过后者。config 有 cls->config_len
 * 字节，归调用方，成为 vd->config。失败时已记日志 */
int vhost_user_dev_open(struct vhost_user_dev *d, const char *path,
                        const struct vhost_user_class *cls, unsigned nr_queues, void *config,
                        const char *name, struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_DEV_H */
