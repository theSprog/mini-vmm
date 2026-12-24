/* include/virtio/fs_device.h — --device virtio-fs-pci / virtio-fs-mmio
 *
 * vhost-user=SOCKET 是文件系统后端进程（例如 virtiofsd）监听的 unix socket，
 * tag=NAME 是 guest 挂载时用的名字。设备本身见 vhost/user_fs.h。
 */
#ifndef VMM_VIRTIO_FS_DEVICE_H
#define VMM_VIRTIO_FS_DEVICE_H

#include "devices/device.h"

extern const struct vmm_device_type virtio_fs_pci_device_type;
extern const struct vmm_device_type virtio_fs_mmio_device_type;

#endif /* VMM_VIRTIO_FS_DEVICE_H */
