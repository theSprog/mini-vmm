/* include/virtio/kv.h — virtio-kv 设备（--device virtio-kv-pci / virtio-kv-mmio）
 *
 * 这个项目自己定义的 virtio 设备：host 和 guest 共用一张键值表。它的行为由 virtio/kv_abi.h 规
 * 定，guest 里没有现成的驱动，驱动在 tools/guest/kv/。
 *
 * 两个队列都不分组，在主循环上持 io_lock 处理，和 monitor 命令因此天然串行：表只有一份，每个
 * 请求都是几次内存拷贝，分到几个线程上也要用一把锁串起来。
 *
 * WAIT 请求取出来之后留在 parked 里，直到键的版本号变了、被取消或者设备复位。表的每次改动之
 * 后都把 parked 整个看一遍，而不是按键索引：它最多和队列一样长。
 */
#ifndef VMM_VIRTIO_KV_H
#define VMM_VIRTIO_KV_H

#include "devices/device.h"
#include "virtio/kv_abi.h"
#include "virtio/kv_store.h"
#include "virtio/virtio.h"

#define VIRTIO_KV_QUEUE_SIZE     64
#define VIRTIO_KV_MAX_KEY        256
#define VIRTIO_KV_MAX_VALUE      65536

/* 没有归还的一个 WAIT。in 指向 guest 内存，归还或复位之前有效 */
struct virtio_kv_wait {
    struct vq_ref ref;
    uint64_t      version, tag;
    uint32_t      key_len;
    uint8_t       key[VIRTIO_KV_MAX_KEY];
    struct iovec  in[VIRTIO_KV_QUEUE_SIZE];
    int           n_in;
};

struct virtio_kv {
    struct virtio_dev       vd;
    struct virtio_kv_config cfg;
    struct kv_store         store;
    struct virtio_kv_wait   parked[VIRTIO_KV_QUEUE_SIZE];
    unsigned                nr_parked;
    /* 正在处理的请求的键和值。先拷出来再用，guest 在处理途中改 buffer 不影响结果 */
    uint8_t                 key[VIRTIO_KV_MAX_KEY];
    uint8_t                 value[VIRTIO_KV_MAX_VALUE];
};

/* 填好 kv->vd 和空的表，之后交给某个 transport 挂载。kv 已清零。max_value 不超过
 * VIRTIO_KV_MAX_VALUE */
void virtio_kv_init(struct virtio_kv *kv, const char *name, uint64_t capacity, uint32_t max_value,
                    bool wait, bool cas);

/* host 一侧改表，持 io_lock。等着这个键的 WAIT 就此完成 */
enum kv_result virtio_kv_set(struct virtio_kv *kv, const void *key, uint32_t key_len,
                             const void *value, uint32_t value_len);
enum kv_result virtio_kv_del(struct virtio_kv *kv, const void *key, uint32_t key_len);
void virtio_kv_set_capacity(struct virtio_kv *kv, uint64_t capacity);

/* --device virtio-kv-pci / virtio-kv-mmio，属性：
 *   id=              必须有，monitor 的命令用它指定设备
 *   capacity=        表的容量，默认 1M，运行中用 monitor 的 kv ID capacity 改
 *   max-value=       一个值的最大长度，默认 4K，最大 64K
 *   wait=on|off      提供 VIRTIO_KV_F_WAIT，默认 on
 *   cas=on|off       提供 VIRTIO_KV_F_CAS，默认 on */
extern const struct vmm_device_type virtio_kv_pci_device_type;
extern const struct vmm_device_type virtio_kv_mmio_device_type;

#endif /* VMM_VIRTIO_KV_H */
