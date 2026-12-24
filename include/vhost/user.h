/* include/vhost/user.h — 以 vhost-user 后端进程为处理方的 virtio 设备（front end）
 *
 * vhost 把队列交给内核，vhost-user 把队列交给另一个进程：同样的几步（内存表、
 * 环的大小和地址、kick 和 call eventfd）由 ioctl 换成 unix socket 上的消息
 * （vhost/user_msg.h）。后端进程映射同一块 guest 内存，自己取请求、写完成；kick
 * 是 KVM 直接写的 ioeventfd，call 是直接注入中断的 irqfd，数据路径不经过本进程。
 *
 * 本模块是一个 offloaded 的 virtio_dev（virtio/virtio.h 文件头），不知道设备
 * 类型：调用方用 struct vhost_user_class 说明是什么设备、哪些 feature 可以提供、
 * 配置空间从哪来。于是块设备、文件系统等共用这一份协议实现。
 *
 * 控制路径的对应关系：
 *   - 打开：连上 socket，协商 protocol feature，读 feature、队列数和配置空间，
 *     交出内存表。guest 运行期间 RAM 布局不变，内存表只交一次。
 *   - FEATURES_OK：协商结果交给后端（SET_FEATURES）。
 *   - DRIVER_OK：启用的每个队列依次交出去，最后一条是 SET_VRING_KICK，后端从收到
 *     它起处理这个环。
 *   - 复位：每个环先等在途的请求做完，再 GET_VRING_BASE 停下它。
 *
 * 每条消息都等对方处理完再往下走：要求后端支持 REPLY_ACK，SET_* 消息一律带
 * NEED_REPLY。这样一条消息的语义和 ioctl 一样，出错时知道是哪一条；后端悄悄忽略
 * 一条消息、之后读写错地址这类问题也不会出现。
 *
 * 为什么停环之前自己先等：协议要求后端回答 GET_VRING_BASE 之前做完在途请求，但
 * 有的后端（QEMU 的 qemu-storage-daemon）不等就回答，之后才完成的请求会写进
 * guest 已经收回、另作他用的内存。这里先记下 avail.idx，kick 一次（队列里可能有
 * 驱动没 kick 的请求），等 used.idx 追上它。等的办法是定期查看 used.idx，因为没
 * 有可以等的信号：完成时发不发中断由驱动写的抑制字段决定。这要求每个请求都会自
 * 己完成，网卡的接收队列那种一直挂着 buffer 的队列不能这样停。
 *
 * 等待没有超时，只在等得久时提示一次：后端还可能在写 guest 内存时放弃等待，
 * guest 的内存会被悄悄写坏。后端进程退出时 socket 断开，等待随之结束。代价是后端
 * 卡住（没有退出）期间本进程持着 io_lock 等，别的 vCPU 的设备访问和 monitor 也停
 * 住。
 *
 * 后端断开（崩溃、被杀、违反协议）：报错并注明 socket、后端 pid 和未完成的请求
 * 数，设备置 NEEDS_RESET，VM 和别的设备继续运行。之后驱动复位设备重新协商时
 * FEATURES_OK 被拒绝，因为没有重连。不重连的理由：环的进度只在后端手里，断开时
 * 哪些请求已经写了一半无从知道，要做对得让后端把在途请求记在双方共享的内存里
 * （协议的 inflight 机制）。
 *
 * 处理方报告环坏了（写 VRING_ERR eventfd）时只置 NEEDS_RESET，连接还在，驱动复位
 * 之后可以继续用。
 *
 * 参考：QEMU docs/interop/vhost-user.rst；OASIS VirtIO 1.3 第 2、3 章。
 */
#ifndef VMM_VHOST_USER_H
#define VMM_VHOST_USER_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "vhost/vhost.h"
#include "virtio/virtio.h"

struct event_loop;
struct vmm_vm;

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

/* 一个队列交给后端之后的状态。环的地址另存一份，因为驱动复位时本层先清掉队列，
 * 之后才轮到设备停下后端 */
struct vhost_user_ring {
    struct vhost_call call;         /* 必须是第一个成员，set_call 里由它转回 */
    int               err_fd;       /* VRING_ERR eventfd */
    bool              started;      /* 后端在处理它 */
    bool              failed;       /* 后端报告环坏了，不会再有请求完成 */
    uint16_t          size;
    const uint16_t   *avail_idx;
    const uint16_t   *used_idx;
};

struct vhost_user {
    struct virtio_dev vd;           /* 必须是第一个成员，回调里由 vd 转回 */
    int               sock;
    pid_t             pid;          /* 后端进程，日志用；0 表示不知道 */
    char             *path;
    bool              dead;         /* 连接已经不能用 */
    uint32_t          waiting;      /* 正在等哪个请求的回复，日志用 */
    bool              slow_warned;
    uint64_t          features;     /* 后端提供的全部 feature */
    uint64_t          protocol;     /* 协商好的 protocol feature */
    struct vhost_user_ring ring[VIRTIO_MAX_QUEUES];
};

/* 连接 path，按 cls 和后端填好 vu->vd，把 guest RAM 交给后端，eventfd 登记到还没
 * 启动的事件循环 loop。之后由调用方把 &vu->vd 交给 transport。
 *
 * nr_queues 不含 cls->fixed_queues，它们总是有的。为 0 时取 vCPU 数和后端在专用
 * 队列之外还支持的队列数里较小的，否则必须不超过后者。config 有 cls->config_len
 * 字节，归调用方，成为 vd->config。失败时已记日志 */
int vhost_user_open(struct vhost_user *vu, const char *path, const struct vhost_user_class *cls,
                    unsigned nr_queues, void *config, const char *name, struct vmm_vm *vm,
                    struct event_loop *loop);

/* 同上，socket 已经连好，guest RAM 已确认是共享的文件映射；vhost_user_open 就是
 * 这项检查、连接加它。失败时 sock 由调用方关闭 */
int vhost_user_init(struct vhost_user *vu, int sock, const char *path,
                    const struct vhost_user_class *cls, unsigned nr_queues, void *config,
                    const char *name, struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_USER_H */
