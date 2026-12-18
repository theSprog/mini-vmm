/* include/virtio/rng.h — virtio 熵设备（--device virtio-rng-pci / virtio-rng-mmio）
 *
 * 一个队列（requestq），驱动放设备可写的 buffer，设备填随机字节后还回来。
 * 没有自己的 feature，也没有 device-specific configuration。随机数来自 host
 * 内核的 getrandom(2)。
 *
 * spec 允许设备只写 buffer 的一部分（至少 1 字节），这里每个请求最多写
 * VIRTIO_RNG_MAX_FILL 字节、每次回调最多处理 VIRTIO_RNG_BATCH 个请求：
 * buffer 长度和个数都由 guest 决定，不设上限的话 guest 放几个 4 GiB 的
 * buffer 就能让 I/O 线程持着 io_lock 生成几分钟随机数。
 *
 * 参考：OASIS VirtIO 1.3 第 5.4 节（Entropy Device）。
 */
#ifndef VMM_VIRTIO_RNG_H
#define VMM_VIRTIO_RNG_H

#include "devices/device.h"
#include "virtio/virtio.h"

#define VIRTIO_RNG_QUEUE_SIZE  64
#define VIRTIO_RNG_MAX_FILL    4096
#define VIRTIO_RNG_BATCH       16

struct virtio_rng {
    struct virtio_dev vd;
    /* spec 没有给这个设备规定段数上限，而一条 chain 不会长于 Queue Size，
     * 所以取 Queue Size，合法的请求不会因为段数被拒绝 */
    struct vq_seg     seg[VIRTIO_RNG_QUEUE_SIZE];
};

/* 填好 rng->vd，之后交给某个 transport 挂载。rng 已清零 */
void virtio_rng_init(struct virtio_rng *rng, const char *name);

extern const struct vmm_device_type virtio_rng_pci_device_type;
extern const struct vmm_device_type virtio_rng_mmio_device_type;

#endif /* VMM_VIRTIO_RNG_H */
