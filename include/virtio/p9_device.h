/* include/virtio/p9_device.h — --device virtio-9p-pci / virtio-9p-mmio
 *
 *   shared-dir=PATH      共享的 host 目录
 *   tag=NAME             guest 挂载时用的名字
 *   owner=UID            运行 VMM 的用户在 guest 里显示成哪个用户，默认 0，见
 *                        fs/hostdir.h。guest 里的普通用户要在共享目录里写文件时设成
 *                        它的编号
 */
#ifndef VMM_VIRTIO_P9_DEVICE_H
#define VMM_VIRTIO_P9_DEVICE_H

#include "devices/device.h"

extern const struct vmm_device_type virtio_9p_pci_device_type;
extern const struct vmm_device_type virtio_9p_mmio_device_type;

#endif /* VMM_VIRTIO_P9_DEVICE_H */
