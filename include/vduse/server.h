/* include/vduse/server.h — VDUSE：用一个用户态进程实现 host 内核 vDPA 总线上的 virtio 设备
 *
 * 对 virtio 层来说这是又一个 transport。驱动的寄存器访问由内核的 vduse 模块接住，大部分它自
 * 己记下（feature、环的地址和大小），需要设备做事时才经 /dev/vduse/NAME 发一条消息：
 *
 *   SET_STATUS      驱动写 status。FEATURES_OK 时读出协商结果，DRIVER_OK 时读出各个环的参数
 *                   并启动，0 是复位
 *   GET_VQ_STATE    停下一个环之后问处理到了哪里
 *   UPDATE_IOTLB    一段 IOVA 换了，旧的映射不能再用
 *
 * 反过来的方向是 ioctl：每个环登记一个 eventfd，驱动 kick 时内核写它（这里直接登记 virtio 层
 * 自己的 kick eventfd）；VDUSE_VQ_INJECT_IRQ 调用驱动的中断回调。
 *
 * 设备的寿命和进程的寿命是分开的。设备在内核里，进程只是打开它的人，同一时刻只能有一个：
 *   - 进程正常退出，设备没有接到总线上：连设备一起删除。
 *   - 其他情况（崩溃，或者设备还在用）：设备留着，驱动的请求停在环里。用同一个名字再启动一
 *     个进程就接管它。
 * 接管要补上中间错过的：前一个进程取走而没有完成的请求再做一遍，所以设备要按取的次序完成请
 * 求，并且重做没有害处（磁盘的读写满足）；死后才来的 kick 没有人收到，所以每个环都看一遍；
 * 可能有完成已经写进环而中断没有发出，所以每个环补一次中断。只提供 split 环，因为只有它把设
 * 备的位置（used.idx）写在共享内存里，packed 环的位置只存在于前一个进程中。
 *
 * 限制：
 *   - 设备没有办法告诉驱动自己坏了：vDPA 上的 status 只由驱动写。驱动违反 spec 使设备停下
 *     之后，它的请求不再有回答，直到它复位设备。
 *   - 进程不回答消息的时间超过 /sys/class/vduse/NAME/msg_timeout，内核就放弃这个设备，之后
 *     对它的操作都失败。启动时遇到这样的设备就删除重建，前提是它已经从总线上取下。
 *
 * 参考：Documentation/userspace-api/vduse.rst，linux/vduse.h。
 */
#ifndef VMM_VDUSE_SERVER_H
#define VMM_VDUSE_SERVER_H

#include <semaphore.h>

#include "vmm.h"
#include "vduse/iova.h"
#include "virtio/virtio.h"

struct event_loop;

struct vduse_server {
    struct virtio_dev *vd;
    struct event_loop *loop;
    const char        *name;
    int                fd;          /* /dev/vduse/NAME */
    bool               given_up;    /* 内核不再接受对它的操作 */
    struct vduse_iova  iova;
    sem_t              done;
    int                result;
    /* virtio 层要的 VM 上下文，只用到里面的 io_lock */
    struct vmm_vm      vm;
};

/* 用设备 vd（设备自己的字段已填好）创建名为 name 的 VDUSE 设备，已经有一个就接管它。s 已清
 * 零。消息和请求都在 loop 上处理，它还没有启动。失败时已打印原因，自己创建的设备已删除 */
int  vduse_server_init(struct vduse_server *s, struct virtio_dev *vd, const char *name,
                       struct event_loop *loop);

/* 等到 vduse_server_stop（返回 VMM_OK），或者设备不能再用（返回错误码，已打印原因） */
int  vduse_server_wait(struct vduse_server *s);

/* 任意线程，也可以在 loop 的回调里 */
void vduse_server_stop(struct vduse_server *s);

/* 初始化成功后、事件循环停下之后调用。设备没有接到总线上时把它删除 */
void vduse_server_close(struct vduse_server *s);

#endif /* VMM_VDUSE_SERVER_H */
