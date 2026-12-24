/* include/virtio/blk_device.h — --device virtio-blk-pci / virtio-blk-mmio
 *
 * 磁盘从三个来源里选一个：
 *   drive=ID           本进程的块后端，设备语义见 virtio/blk.h
 *   vdpa=PATH          整个设备由 vDPA 设备提供，见 vhost/vdpa.h
 *   vhost-user=PATH    整个设备由另一个进程提供，PATH 是它监听的 unix socket，
 *                      见 vhost/user.h
 * 和 virtio/blk.h 分开，是因为设备语义不依赖 --device、总线和 vhost，别的程序
 * 可以单独链接它。
 */
#ifndef VMM_VIRTIO_BLK_DEVICE_H
#define VMM_VIRTIO_BLK_DEVICE_H

#include "devices/device.h"

extern const struct vmm_device_type virtio_blk_pci_device_type;
extern const struct vmm_device_type virtio_blk_mmio_device_type;

#endif /* VMM_VIRTIO_BLK_DEVICE_H */
