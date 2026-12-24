/* include/virtio/scsi_device.h — --device virtio-scsi-pci / virtio-scsi-mmio 和 scsi-hd
 *
 * 控制器：
 *   num-queues=N         请求队列数，默认等于 vCPU 数，最多 30
 * 磁盘，挂在写在它前面的控制器上：
 *   drive=ID             磁盘后端
 *   bus=ID.0             控制器的 id 加 ".0"，只有一个控制器时可以省略
 *   scsi-id=N            target 编号，0..255，默认 0
 *   lun=N                0..16383，默认是这个 target 上第一个空着的
 *
 * 写法沿用 QEMU，差别是省略 lun 时：QEMU 换一个 target，这里在同一个 target 上往后排，
 * 因为一个 target 带多个 LUN 正是和 virtio-blk 不同的地方。
 */
#ifndef VMM_VIRTIO_SCSI_DEVICE_H
#define VMM_VIRTIO_SCSI_DEVICE_H

#include "devices/device.h"

extern const struct vmm_device_type virtio_scsi_pci_device_type;
extern const struct vmm_device_type virtio_scsi_mmio_device_type;
extern const struct vmm_device_type scsi_hd_device_type;

#endif /* VMM_VIRTIO_SCSI_DEVICE_H */
