/* include/devices/hotplug.h — 运行中的设备表，monitor 的 device_add / device_del
 *
 * 表里是启动时 --device 给出的设备，加上运行时 device_add 的设备，id 在表里
 * 唯一。只有类型提供了 unplug 的设备可以增删（devices/device.h）：别的设备
 * 要么占着 PCI slot、guest 不会重新枚举，要么登记了撤不掉的复位回调。
 *
 * 表只在单线程阶段和 I/O 线程（monitor 命令）上修改。
 */
#ifndef DEVICES_HOTPLUG_H
#define DEVICES_HOTPLUG_H

struct monitor;
struct vmm_attach_ctx;
struct vmm_device;

/* 启动时的设备全部 attach 之后调用一次。ctx 被复制，devs 要一直有效 */
int  hotplug_init(const struct vmm_attach_ctx *ctx, struct vmm_device *devs, int nr);

/* 登记 device_add、device_del 两个命令 */
int  hotplug_monitor_register(struct monitor *m);

/* 启动时的设备之间 id 不重复，失败时已打印原因 */
int  vmm_device_check_ids(const struct vmm_device *devs, int nr);

#endif /* DEVICES_HOTPLUG_H */
