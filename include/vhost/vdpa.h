/* include/vhost/vdpa.h — 以 vhost-vdpa 设备为后端的 virtio 设备
 *
 * vDPA（virtio data path acceleration）设备的数据路径就是 virtio 本身：它
 * 直接按 virtio 的环格式取请求、写完成，可以是硬件网卡，也可以是内核里的
 * 软件实现（vdpa_sim、VDUSE）。vhost-vdpa 驱动把它做成 /dev/vhost-vdpa-N，
 * 用户态通过 vhost 的 ioctl 读它的 feature、配置空间，设置 status 和队列。
 * 于是 VMM 不必解释任何请求：guest 的驱动和 vDPA 设备直接对话，VMM 只在
 * 控制路径上转话，数据路径上 kick 经 ioeventfd、中断经 irqfd 都由内核接力，
 * 不产生用户态 exit。
 *
 * 本模块是一个 offloaded 的 virtio_dev（virtio/virtio.h 文件头），设备类型
 * 无关：设备类型只决定 device ID，feature 和配置空间都取自 vDPA 设备。
 * 控制路径的对应关系：
 *   - feature：提供给 guest 的是设备的 feature 里本进程的 transport 能承载
 *     的部分。驱动置 FEATURES_OK 时把协商结果
 *     交给设备，状态同步成 ACKNOWLEDGE|DRIVER|FEATURES_OK，读回设备的 status
 *     确认它接受了。
 *   - 配置空间：读写直接转成 VHOST_VDPA_GET/SET_CONFIG，不缓存，因为设备
 *     随时可能改它（链路状态）。设备经 config call eventfd 通知变化，本模块
 *     读到后加 config_generation、发配置变更通知；设备同时置了 NEEDS_RESET
 *     时转成本层的 virtio_device_error。
 *   - DRIVER_OK：驱动启用的每个队列依次交给设备（vhost/vhost.h），启用，再
 *     把 DRIVER_OK 交给设备。次序是 vhost-vdpa 要求的：没有
 *     VHOST_BACKEND_F_ENABLE_AFTER_DRIVER_OK 时，DRIVER_OK 之后启用的队列
 *     设备可以不理。
 *   - 复位：驱动写 0 和整机复位都转成 SET_STATUS(0)。复位不清 IOTLB，这依赖
 *     VHOST_BACKEND_F_IOTLB_PERSIST：没有它时 vhost-vdpa 复位会让一些设备
 *     （vdpa_sim）回到恒等映射，而内核里 vhost-vdpa 自己记的映射还在，重新
 *     下发会因为重叠被拒绝，guest 内存就再也映射不回去。所以打开设备时要求
 *     这一位。
 *
 * 内存：设备看到的地址（IOVA）就是 GPA。打开时把每个 RAM slot 用
 * VHOST_IOTLB_UPDATE 映射成 iova=GPA、uaddr=HVA。vhost-vdpa 有两种映射方式：
 * 设备直接用进程虚拟地址的（use_va，vdpa_sim 默认）只接受共享的文件映射，
 * 匿名私有内存会被悄悄跳过、ioctl 仍然成功，设备随后访问失败；按物理页
 * 映射的会把页 pin 住，受 RLIMIT_MEMLOCK 限制。从用户态分不出是哪一种，
 * 所以要求 guest RAM 是共享的文件映射（--mem-backend memfd），不满足就在
 * 启动时报错。guest 运行期间 RAM 布局不变，映射只在打开时建一次。
 *
 * 中断：每个队列一个中转 eventfd，I/O 线程读到后调 virtio_queue_raise，
 * 由 transport 按 INTx、MSI-X 屏蔽等状态处理。transport 的 queue_irqfd
 * 给出可以直接写的 irqfd 时（MSI-X 打开、向量没屏蔽），把它交给设备做
 * call eventfd，中断由 KVM 直接注入；路由变化时（屏蔽、改向量、复位）
 * 换回中转 eventfd。同一个 fd 不重复下发。
 *
 * 参考：linux/vhost.h、linux/vhost_types.h，内核 drivers/vhost/vdpa.c；
 * OASIS VirtIO 1.3 第 2、3 章。
 */
#ifndef VMM_VHOST_VDPA_H
#define VMM_VHOST_VDPA_H

#include <stdint.h>

#include "virtio/virtio.h"

struct event_loop;
struct vmm_vm;
struct vdpa_dev;

/* 一个中转 eventfd 和它的去处 */
struct vdpa_relay {
    struct vdpa_dev *v;
    unsigned         qi;            /* 队列号；配置变更的中转不用 */
    int              fd;
};

struct vdpa_dev {
    struct virtio_dev vd;           /* 必须是第一个成员，回调里由 vd 转回 */
    int               fd;           /* /dev/vhost-vdpa-N */
    uint64_t          features;     /* 设备提供的全部 feature */
    struct vdpa_relay call_relay[VIRTIO_MAX_QUEUES];
    struct vdpa_relay config_relay;
    /* 此刻交给设备的 call eventfd：call_relay 的 fd，或 transport 给的
     * irqfd；-1 表示还没给过 */
    int               call_given[VIRTIO_MAX_QUEUES];
};

/* 打开 path，按 vDPA 设备填好 v->vd（名字 name，device ID 必须是
 * device_id），把 guest RAM 映射给设备，中转 eventfd 登记到还没启动的事件
 * 循环 loop。之后由调用方把 &v->vd 交给 transport。失败时已记日志 */
int vdpa_dev_open(struct vdpa_dev *v, const char *path, uint32_t device_id,
                  const char *name, struct vmm_vm *vm, struct event_loop *loop);

/* 同上，设备已经打开成 fd，guest RAM 已确认是共享的文件映射；vdpa_dev_open
 * 就是这项检查、open 加它。失败时 fd 由调用方关闭 */
int vdpa_dev_init(struct vdpa_dev *v, int fd, uint32_t device_id, const char *name,
                  struct vmm_vm *vm, struct event_loop *loop);

#endif /* VMM_VHOST_VDPA_H */
