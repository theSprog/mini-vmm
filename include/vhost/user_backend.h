/* include/vhost/user_backend.h — vhost-user 的 back end：把一个 virtio 设备放在
 * 独立的进程里，供别的进程里的 VMM 使用
 *
 * 对 virtio 层来说这是又一个 transport：PCI 和 MMIO transport 把驱动的寄存器访问
 * 翻译成 virtio_* 调用，这里把 front end 的消息翻译成同样的调用。于是设备语义、
 * virtqueue 和块后端的代码原样搬进另一个进程，一行不改：
 *
 *   SET_FEATURES                 协商，直到 DRIVER_OK
 *   SET_VRING_NUM / ADDR         virtio_queue_set_size / set_addr
 *   SET_VRING_KICK 加 ENABLE     virtio_queue_enable，之后每次 kick 调 virtio_kick
 *   GET_VRING_BASE               virtio_queue_disable
 *   used buffer 通知             写 SET_VRING_CALL 给的 eventfd
 *   设备要求复位                 写每个环的 SET_VRING_ERR eventfd
 *
 * 和寄存器接口有一处不对应：协议没有 DRIVER_OK，环是一个一个启动的。所以设备在
 * SET_FEATURES 时就进入 DRIVER_OK，一个环要等自己被启动才会处理。设备出错之后，
 * 下一次 SET_FEATURES 复位它。
 *
 * 地址有两套：环里的地址是 GPA；SET_VRING_ADDR 用的是 front end 进程的虚拟地址，
 * 按内存表换算成 GPA 再交给 virtio 层，由它统一检查边界并映射。
 *
 * 内存表在环运行时可以换（VMM 的内存布局变了）。运行中的环已经映射到旧表上，旧
 * 表的映射留到所有环都停下才撤销；两份映射指向同一个文件，内容始终一致。
 *
 * 在途请求：GET_VRING_BASE 和请求处理在同一个线程上，处理是同步的，所以回答它时
 * 没有取了一半的请求，满足协议“回答之前做完在途请求”的要求。被设为 disabled 的
 * 环不再接收 kick，已经开始的那一批会做完。
 *
 * 出错的消息：带 NEED_REPLY 的回一个非 0 值，由 front end 决定怎么办；不带的断开
 * 连接，因为 front end 会以为它成功了而继续。
 *
 * 限制：一个对象服务一条连接，断开就结束。SET_VRING_BASE 只接受 0，即刚复位的
 * 环；VMM 暂停后从中间继续、迁移都需要非 0 的起点，会得到明确的报错。
 *
 * 参考：QEMU docs/interop/vhost-user.rst。
 */
#ifndef VMM_VHOST_USER_BACKEND_H
#define VMM_VHOST_USER_BACKEND_H

#include <semaphore.h>
#include <stdbool.h>
#include <stdint.h>

#include "vmm.h"
#include "virtio/virtio.h"

struct event_loop;
struct vub_memory;

struct vub_ring {
    struct vhost_user_backend *b;
    int  kick_fd;       /* 不是 -1 就是已启动 */
    int  call_fd;       /* front end 不要通知时为 -1 */
    int  err_fd;
    bool enabled;
};

struct vhost_user_backend {
    struct virtio_dev  *vd;
    struct event_loop  *loop;
    int                 sock;
    uint64_t            features;       /* 最近一次 SET_FEATURES */
    uint64_t            protocol;       /* SET_PROTOCOL_FEATURES */
    struct vub_memory  *mem;            /* 当前的内存表，后面挂着还在用的旧表 */
    struct vub_ring     ring[VIRTIO_MAX_QUEUES];
    sem_t               done;
    int                 result;
    /* virtio 层要的 VM 上下文，只用到里面的 io_lock */
    struct vmm_vm       vm;
};

/* 用设备 vd（设备自己的字段已填好）服务 sock 上的 front end。b 已清零；eventfd 和
 * sock 登记到还没启动的事件循环，消息和请求都在它的线程上处理 */
int  vhost_user_backend_init(struct vhost_user_backend *b, struct virtio_dev *vd, int sock,
                             struct event_loop *loop);

/* 等连接结束：front end 正常断开返回 VMM_OK，协议错误返回错误码（已记日志） */
int  vhost_user_backend_wait(struct vhost_user_backend *b);

/* 事件循环停下之后调用，关闭 front end 给的 fd、撤销内存映射。不关 sock */
void vhost_user_backend_close(struct vhost_user_backend *b);

#endif /* VMM_VHOST_USER_BACKEND_H */
