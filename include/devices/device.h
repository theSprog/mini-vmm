/* include/devices/device.h — --device 的设备类型表
 *
 * 一个 --device 参数分两个阶段落地：
 *
 *   解析阶段（vmm_config_parse_args 里）：解析参数值、按 driver 找到类型、
 *     检查属性名、调 create 读属性并分配设备对象。拼错的属性、非法的值
 *     都在这一步报出来，VM 还没创建。
 *   挂载阶段（machine.c 装配 PC 平台时，PCI 总线建好之后）：调 attach
 *     把设备注册到总线上。
 *
 * 分两阶段是因为属性错误应当在启动前发现，而挂载要等总线存在。设备对象
 * 由 create 分配，生命周期覆盖整个进程，不释放：它注册进总线后，vCPU
 * 线程和 I/O 线程会一直引用它，直到进程退出。
 */
#ifndef DEVICES_DEVICE_H
#define DEVICES_DEVICE_H

#include <stdbool.h>
#include <stdio.h>

struct boot_devices;
struct blockdev;
struct chardev;
struct event_loop;
struct monitor;
struct netdev;
struct opts;
struct pci_bus;
struct vmm_device;
struct vmm_vm;

/* attach 能用到的板级资源，由 machine.c 填好。设备需要新的共享服务时加
 * 在这里，不必改每个设备的 attach 签名 */
struct vmm_attach_ctx {
    struct vmm_vm     *vm;
    struct pci_bus    *pci;     /* 已初始化的 PCI 总线 */
    /* 还没启动的事件循环，设备要在 I/O 线程上做事（例如异步完成命令）时
     * 在这里登记自己的 fd */
    struct event_loop *loop;
    /* 不在可枚举总线上、要由装载器告诉 guest 的设备在这里登记 */
    struct boot_devices *boot;
};

struct vmm_device_type {
    const char *name;              /* driver= 的值 */
    const char *desc;              /* --device help 里的一行说明 */
    const char *const *props;      /* 合法属性名，NULL 结尾，含 "driver" */
    /* o 在 create 返回后释放，要保留的字符串自己拷贝 */
    int  (*create)(const struct opts *o, void **dev);
    /* d->dev 是 create 分配的对象；有 netdev= / drive= 属性的设备从
     * d->net / d->blk 拿后端 */
    int  (*attach)(const struct vmm_device *d,
                   const struct vmm_attach_ctx *ctx);
    /* 整机复位（reset.h）时调用，参数是 d->dev。attach 成功后由
     * vmm_device_attach 登记；NULL 表示设备没有需要复位的状态 */
    void (*reset)(void *dev);
    /* 非 NULL 表示可以在运行时由 monitor 的 device_add / device_del 增删。
     * 在 I/O 线程上调用，撤销 attach 做的一切并释放 d->dev。可热插拔的
     * 类型没有 reset：复位回调登记了就撤不掉，它的状态由所在的总线复位 */
    void (*unplug)(const struct vmm_device *d);
    /* 登记这种设备的 monitor 命令，可选。每个类型都登记，与命令行上有没有这种设备无关，命令
     * 自己报告没有设备；这样 help 列出的命令不随命令行变。几个类型共用一个函数时只调一次 */
    int  (*monitor)(struct monitor *m);
};

/* 定义一个设备类型并登记，写在设备自己的 .c 里：
 *
 *     VMM_DEVICE_TYPE(edu_device_type) = { .name = "edu", ... };
 *
 * 每个类型在 vmm_device_types 段里放一个指针，链接器把所有对象文件的这个段拼成一个数组，就是
 * 类型表。没有一份要手工维护的清单，加一个设备只需要加它自己的文件 */
#define VMM_DEVICE_TYPE(var)                                                    \
    extern const struct vmm_device_type var;                                    \
    static const struct vmm_device_type *const var##_entry                      \
        __attribute__((used, section("vmm_device_types"))) = &var;              \
    const struct vmm_device_type var

struct vmm_device {
    const struct vmm_device_type *type;
    void *dev;
    const char *arg;               /* 原始参数，报错用；指向 argv，进程内有效 */
    /* id= 属性（拷贝），没有时为 NULL。每种设备都接受，同一台 VM 里不重复，
     * monitor 的 device_del 和其它设备（例如端口的 bus=）用它找设备 */
    char *id;
    /* netdev= 属性的值（拷贝），没有这个属性时为 NULL。解析阶段只记下名字，
     * 因为 --netdev 可以写在 --device 后面；全部解析完由 netdev_link
     * 解析成 net（见 net/netdev.h） */
    char *netdev_id;
    struct netdev *net;
    /* drive= 属性，道理同 netdev=，由 blockdev_link 解析成 blk
     * （见 block/blockdev.h） */
    char *drive_id;
    struct blockdev *blk;
    /* chardev= 属性，由 chardev_link（启动时）或 chardev_claim（device_add）
     * 解析成 chr（见 chardev/chardev.h） */
    char *chardev_id;
    struct chardev *chr;
    /* iothreads= 属性，由 iothread_link 解析成事件循环的列表，没有时为空，设备在主循环上
     * 工作（见 io/iothread.h） */
    char *iothread_ids;
    struct event_loop **iothreads;
    unsigned nr_iothreads;
};

/* 解析阶段。hotplug 表示来自 device_add，只接受可热插拔的类型，别的类型
 * 返回 VMM_ERR_UNSUPPORTED。失败时已打印原因 */
int  vmm_device_parse(const char *arg, struct vmm_device *out, bool hotplug);

/* 挂载阶段 */
int  vmm_device_attach(const struct vmm_device *d,
                       const struct vmm_attach_ctx *ctx);

/* 释放 vmm_device_parse 分配的属性拷贝（不碰 d->dev） */
void vmm_device_free_props(struct vmm_device *d);

/* 调用各类型的 monitor。失败时已打印原因 */
int  vmm_device_monitor_register(struct monitor *m);

/* --device help 的输出 */
void vmm_device_list_types(FILE *f);

#endif /* DEVICES_DEVICE_H */
