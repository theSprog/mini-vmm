/* src/virtio/kv_store.c — virtio-kv 设备背后的表，见 include/virtio/kv_store.h
 *
 * 一个按键排序的指针数组，查找用二分。插入和删除要挪动后面的指针，表的大小有 capacity 限制，
 * 这点代价可以忽略，换来的是遍历、比较都不需要别的结构。
 */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "virtio/kv_abi.h"
#include "virtio/kv_store.h"

/* 字节序：先比相同长度的前缀，前缀相同时短的在前 */
static int key_cmp(const struct kv_entry *e, const void *key, uint32_t len)
{
    uint32_t n = e->key_len < len ? e->key_len : len;
    int c = n ? memcmp(e->data, key, n) : 0;

    return c ? c : (e->key_len > len) - (e->key_len < len);
}

/* 第一个不小于 key 的位置，*found 表示它正好是 key */
static size_t lookup(const struct kv_store *s, const void *key, uint32_t len, bool *found)
{
    size_t lo = 0, hi = s->nr;

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;

        if (key_cmp(s->ents[mid], key, len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    *found = lo < s->nr && !key_cmp(s->ents[lo], key, len);
    return lo;
}

static uint64_t cost(uint32_t key_len, uint32_t value_len)
{
    return (uint64_t)VIRTIO_KV_ENTRY_COST + key_len + value_len;
}

void kv_store_init(struct kv_store *s, uint64_t capacity)
{
    memset(s, 0, sizeof(*s));
    s->capacity = capacity;
}

void kv_store_destroy(struct kv_store *s)
{
    while (s->nr)
        free(s->ents[--s->nr]);
    free(s->ents);
    s->ents = NULL;
    s->room = 0;
}

const struct kv_entry *kv_store_get(const struct kv_store *s, const void *key, uint32_t len)
{
    bool found;
    size_t i = lookup(s, key, len, &found);

    return found ? s->ents[i] : NULL;
}

const struct kv_entry *kv_store_next(const struct kv_store *s, const void *key, uint32_t len)
{
    bool found;
    size_t i = lookup(s, key, len, &found) + found;

    return i < s->nr ? s->ents[i] : NULL;
}

uint64_t kv_store_version(const struct kv_store *s, const void *key, uint32_t len)
{
    const struct kv_entry *e = kv_store_get(s, key, len);

    return e ? e->version : 0;
}

static struct kv_entry *new_entry(const void *key, uint32_t key_len, const void *value,
                                  uint32_t value_len)
{
    struct kv_entry *e = malloc(sizeof(*e) + key_len + value_len);

    if (!e)
        return NULL;
    e->key_len   = key_len;
    e->value_len = value_len;
    memcpy(e->data, key, key_len);
    if (value_len)
        memcpy(e->data + key_len, value, value_len);
    return e;
}

/* 在 i 处空出一格 */
static bool make_room(struct kv_store *s, size_t i)
{
    if (s->nr == s->room) {
        size_t room = s->room ? 2 * s->room : 16;
        struct kv_entry **p = realloc(s->ents, room * sizeof(*p));

        if (!p)
            return false;
        s->ents = p;
        s->room = room;
    }
    memmove(s->ents + i + 1, s->ents + i, (s->nr - i) * sizeof(*s->ents));
    s->nr++;
    return true;
}

enum kv_result kv_store_set(struct kv_store *s, const void *key, uint32_t key_len,
                            const void *value, uint32_t value_len, const uint64_t *expected)
{
    bool found;
    size_t i = lookup(s, key, key_len, &found);
    uint64_t old = found ? cost(key_len, s->ents[i]->value_len) : 0;
    uint64_t new = cost(key_len, value_len);
    struct kv_entry *e;

    if (expected && *expected != (found ? s->ents[i]->version : 0))
        return KV_MISMATCH;
    if (new > old && s->used - old + new > s->capacity)
        return KV_NOSPC;
    e = new_entry(key, key_len, value, value_len);
    if (!e)
        return KV_NOMEM;
    if (found) {
        free(s->ents[i]);
    } else if (!make_room(s, i)) {
        free(e);
        return KV_NOMEM;
    }
    e->version = ++s->last_version;
    s->ents[i] = e;
    s->used += new - old;
    return KV_OK;
}

enum kv_result kv_store_del(struct kv_store *s, const void *key, uint32_t len,
                            const uint64_t *expected)
{
    bool found;
    size_t i = lookup(s, key, len, &found);

    if (expected && *expected != (found ? s->ents[i]->version : 0))
        return KV_MISMATCH;
    if (!found)
        return KV_NOENT;
    s->used -= cost(len, s->ents[i]->value_len);
    free(s->ents[i]);
    s->nr--;
    memmove(s->ents + i, s->ents + i + 1, (s->nr - i) * sizeof(*s->ents));
    return KV_OK;
}
