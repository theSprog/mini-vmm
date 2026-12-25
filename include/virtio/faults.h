/* include/virtio/faults.h — 让一个 virtio 设备在规范允许的范围内尽量难伺候
 *
 * 平时的设备完成得又快又整齐，驱动里对付慢、乱、突然的代码很少运行。这里改变的只有时机和次
 * 序：请求照常执行，数据照常正确，任何一个规范的驱动都不应该出错。每一种都有依据：
 *
 *   改变什么           规范（VirtIO 1.4）                        真实设备上的来源
 *   完成推迟           没有规定完成的期限                        磁盘忙、存储走网络
 *   完成的次序         2.7.9 之外没有次序要求；5.2 说块设备      多个盘片、多条网络路径
 *                      “很可能不按次序”
 *   攒一批再完成       2.7.7 驱动只能要求晚一点通知，不能要      网卡和 NVMe 的中断合并
 *                      求一个一个完成
 *   通知推迟、合并     2.3 通知只说明“可能”有 buffer 用完        中断合并，宿主机繁忙
 *   多余的通知         2.7.7.1 驱动必须能处理多余的通知          共用中断线，合并的时间窗口
 *   任意时刻配置变更   2.5、3.3 设备随时可以改配置并通知         链路抖动、在线扩容
 *   寄存器访问很慢     没有规定访问的期限                        配置空间由固件响应的网卡
 *
 * 只有互不依赖的请求才能打乱次序（struct virtio_dev 的 unordered_queues）。其余队列按原来的
 * 次序完成，而且设备一次 vq_flush 交出的几个完成总是一起可见：网卡把一个包拆进几个 buffer
 * 时，规范要求驱动能同时看到它们。
 *
 * 两种用法：
 *   随机：每个完成按种子决定推迟多久、次序、要不要多发通知。决定只取决于种子、队列号和它是
 *         这个队列的第几个完成，不取决于时间，所以同一个种子对同一串请求给出同样的决定。
 *   定点：驱动从现在起的第 at 次寄存器访问一完成就做一件事，at 从 1 逐个往上加，就走遍了
 *         probe 或拆除过程里的每一步。
 *
 * 另有一项 wrong 违反规范，用来看驱动对设备写的 used 条目查得有多严，不和上面的混用：驱动在
 * 它之后不工作不算驱动的错。
 *
 * 只能用于本进程处理的队列。队列由别处处理的设备（vhost-user、vDPA）看不到单个的完成，只能
 * 用通知、配置变更和定点的那几项。
 *
 * 线程：开始、停止和定时器都在主循环上；完成和通知在处理队列的线程上，持那个队列的锁。
 */
#ifndef VMM_VIRTIO_FAULTS_H
#define VMM_VIRTIO_FAULTS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct virtio_dev;
struct monitor;
struct vmm_vm;

#define VIRTIO_FAULT_MAX_DELAY_US 60000000u

/* 定点时做的事 */
enum virtio_fault_action {
    VIRTIO_FAULT_NOTHING,   /* 只停一会儿（stall_us） */
    VIRTIO_FAULT_IRQ,       /* 每个队列发一次 used buffer 通知 */
    VIRTIO_FAULT_CONFIG,    /* 配置变更通知 */
    VIRTIO_FAULT_RELEASE,   /* 推迟着的完成此刻全部交给驱动 */
};

/* 开始注入后的第一个完成在 used ring 里错在哪里 */
enum virtio_fault_wrong {
    VIRTIO_FAULT_RIGHT,
    VIRTIO_FAULT_WRONG_LEN,     /* 写入的长度比 buffer 大 */
    VIRTIO_FAULT_WRONG_ID,      /* 编号超出队列大小 */
    VIRTIO_FAULT_WRONG_REPEAT,  /* 同一个 buffer 完成两次 */
};

struct virtio_fault_config {
    uint64_t seed;
    unsigned delay_us;      /* 每个完成推迟 0..delay_us；有 batch 时是凑不齐一批的最长等待 */
    unsigned batch;         /* 凑够这么多个完成才一起交出，0 表示不凑 */
    bool     reorder;       /* 推迟着的完成按种子决定的次序交出 */
    unsigned irq_delay_us;  /* 通知推迟 0..irq_delay_us，期间的通知合并成一次 */
    unsigned irq_extra;     /* 每次 vq_flush 有百分之几多发一次通知，发在完成可见之前 */
    unsigned config;        /* 每次 vq_flush 有百分之几带来一次配置变更通知 */
    unsigned at;            /* 定点：第几次寄存器访问，0 表示不用 */
    enum virtio_fault_action action;
    unsigned stall_us;      /* 定点的那次访问多花这么久 */
    enum virtio_fault_wrong wrong;
    const char *log;        /* 每一步写一行到这个文件，NULL 表示不写 */
};

/* 对 vd 开始注入。已经在注入时先停下，计数从头开始。持 io_lock，在主循环上调用。失败时返回
 * VMM_ERR_*，原因已经记进日志 */
int  virtio_faults_start(struct virtio_dev *vd, const struct virtio_fault_config *c);

/* 停止注入：推迟着的完成和通知立刻交出，之后设备和没有注入过一样 */
void virtio_faults_stop(struct virtio_dev *vd);

/* info virtio-fault：每个正在注入的设备做过什么 */
void virtio_faults_report(FILE *f);

int  virtio_faults_monitor_register(struct monitor *m, struct vmm_vm *vm);

#endif /* VMM_VIRTIO_FAULTS_H */
