/* include/virtio/virtqueue_impl.h — virtqueue 两种格式的实现之间共用的部分
 *
 * 只给 src/virtio/virtqueue.c 和 src/virtio/virtqueue_packed.c 用，设备代码
 * 用 virtio/virtqueue.h。公共接口在 virtqueue.c 里按 cfg.packed 转到
 * vqp_*。
 */
#ifndef VMM_VIRTIO_VIRTQUEUE_IMPL_H
#define VMM_VIRTIO_VIRTQUEUE_IMPL_H

#include <endian.h>

#include "virtio/virtqueue.h"

#define vq_barrier() __asm__ __volatile__("" ::: "memory")

static inline uint16_t vq_ld16(const uint16_t *p)
{
    return le16toh(__atomic_load_n(p, __ATOMIC_RELAXED));
}

static inline uint16_t vq_ld16_acquire(const uint16_t *p)
{
    return le16toh(__atomic_load_n(p, __ATOMIC_ACQUIRE));
}

static inline void vq_st16(uint16_t *p, uint16_t v)
{
    __atomic_store_n(p, htole16(v), __ATOMIC_RELAXED);
}

static inline void vq_st32(uint32_t *p, uint32_t v)
{
    __atomic_store_n(p, htole32(v), __ATOMIC_RELAXED);
}

/* 一条描述符里和数据段有关的部分，两种格式的字段位置不同，读出来之后一样 */
struct vq_buf {
    uint64_t addr;
    uint32_t len;
    bool     write;     /* 设备可写 */
};

/* 把一个数据 buffer 追加成 e 的一段，*total 累计 chain 的总长度。合法时返回
 * NULL；不合法时返回英文原因，调用方带上自己格式的位置信息打诊断。检查的
 * 顺序有讲究：方向、长度溢出和段数先于映射，这几类错误才不会被“映射不了”
 * 掩盖，诊断说的是真正的原因。长度为 0 的 buffer 不占段 */
const char *vq_add_buf(struct vq *q, struct vq_elem *e, uint64_t *total, const struct vq_buf *b);

/* 检查对齐后映射环的一块，失败时打诊断（name 是英文的块名）并返回非 0 */
int vq_map_ring(struct vq *q, const char *name, uint64_t gpa, uint64_t len, uint64_t align,
                void **hva);

/* packed 格式的实现，语义同 virtqueue.h 里对应的 vq_* */
int  vqp_enable(struct vq *q);
enum vq_pop_result vqp_pop(struct vq *q, struct vq_elem *e);
void vqp_push(struct vq *q, const struct vq_ref *ref, uint32_t written);
void vqp_flush(struct vq *q);
bool vqp_should_interrupt(struct vq *q);
void vqp_rewind(struct vq *q, const struct vq_ref *first);
void vqp_kick_disable(struct vq *q);
bool vqp_kick_enable(struct vq *q);

#endif /* VMM_VIRTIO_VIRTQUEUE_IMPL_H */
