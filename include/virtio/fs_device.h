/* include/virtio/fs_device.h — --device virtio-fs-pci / virtio-fs-mmio
 *
 * tag=NAME 是 guest 挂载时用的名字。请求由谁执行二选一：
 *   shared-dir=PATH      VMM 自己，见 virtio/fs.h
 *   vhost-user=SOCKET    监听这个 unix socket 的进程（例如 virtiofsd），见
 *                        vhost/user_fs.h
 * 和 shared-dir 一起用：
 *   owner=UID            运行 VMM 的用户在 guest 里显示成哪个用户，默认 0，见
 *                        fs/hostdir.h。guest 里的普通用户要在共享目录里写文件时设成
 *                        它的编号
 */
#ifndef VMM_VIRTIO_FS_DEVICE_H
#define VMM_VIRTIO_FS_DEVICE_H

#include "devices/device.h"

extern const struct vmm_device_type virtio_fs_pci_device_type;
extern const struct vmm_device_type virtio_fs_mmio_device_type;

#endif /* VMM_VIRTIO_FS_DEVICE_H */
