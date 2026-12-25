/* include/virtio/kv_store.h — virtio-kv 设备背后的表，由 host 保管
 *
 * 键和值都是任意字节串。版本号、容量的规则见 virtio/kv_abi.h。这里不认识队列和请求，也没有
 * 锁：设备和 monitor 都在持 io_lock 时调用。
 */
#ifndef VMM_VIRTIO_KV_STORE_H
#define VMM_VIRTIO_KV_STORE_H

#include <stddef.h>
#include <stdint.h>

struct kv_entry {
    uint64_t version;
    uint32_t key_len, value_len;
    uint8_t  data[];            /* 键，紧接着是值 */
};

static inline const uint8_t *kv_value(const struct kv_entry *e)
{
    return e->data + e->key_len;
}

struct kv_store {
    struct kv_entry **ents;     /* 按键的字节序 */
    size_t            nr, room;
    uint64_t          used, capacity;
    uint64_t          last_version;
};

enum kv_result { KV_OK, KV_NOENT, KV_MISMATCH, KV_NOSPC, KV_NOMEM };

void kv_store_init(struct kv_store *s, uint64_t capacity);
void kv_store_destroy(struct kv_store *s);

/* 返回的指针到下一次 set 或 del 为止有效，没有时为 NULL。next 找按字节序比 key 大的第一个
 * 键，key 可以是空的 */
const struct kv_entry *kv_store_get(const struct kv_store *s, const void *key, uint32_t len);
const struct kv_entry *kv_store_next(const struct kv_store *s, const void *key, uint32_t len);

/* 键此刻的版本号，不存在时是 0 */
uint64_t kv_store_version(const struct kv_store *s, const void *key, uint32_t len);

/* expected 非 NULL 时，只有键此刻的版本号等于它才执行 */
enum kv_result kv_store_set(struct kv_store *s, const void *key, uint32_t key_len,
                            const void *value, uint32_t value_len, const uint64_t *expected);
enum kv_result kv_store_del(struct kv_store *s, const void *key, uint32_t len,
                            const uint64_t *expected);

#endif /* VMM_VIRTIO_KV_STORE_H */
