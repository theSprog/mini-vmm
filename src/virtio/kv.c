/* src/virtio/kv.c — virtio-kv 设备的队列和配置空间，见 include/virtio/kv.h */
#include <endian.h>
#include <stddef.h>
#include <string.h>

#include "vmm.h"
#include "iov.h"
#include "virtio/kv.h"

_Static_assert(offsetof(struct virtio_kv, vd) == 0, "vd is cast back to the device");
_Static_assert(sizeof(struct virtio_kv_req) == 24 && sizeof(struct virtio_kv_resp) == 16 &&
               sizeof(struct virtio_kv_config) == 16, "layouts of kv_abi.h");

#define BIT(n) (1ull << (n))

/* 一次回调最多处理的请求数，之后把锁让给别人 */
#define BATCH  32

/* 一个请求。一条 chain 不会长于 Queue Size，合法的请求不会因为段数被拒绝 */
struct request {
    uint16_t     type, flags;
    uint32_t     key_len, value_len;
    uint64_t     version, tag;
    struct iovec in[VIRTIO_KV_QUEUE_SIZE];
    int          n_in;
};

struct reply {
    uint32_t    status;
    uint64_t    version;
    const void *data;
    uint32_t    len;
};

/* ------------------------------------------------------------------ */
/* 请求和响应的格式                                                    */
/* ------------------------------------------------------------------ */

/* 写响应，返回写了多少字节。可写的部分至少放得下响应头，取请求时检查过 */
static uint32_t write_reply(const struct iovec *in, int n_in, const struct reply *r)
{
    bool fits = r->len <= iov_len(in, n_in) - sizeof(struct virtio_kv_resp);
    const struct virtio_kv_resp h = {
        .status    = htole32(fits ? r->status : VIRTIO_KV_S_TOOSMALL),
        .value_len = htole32(r->len),
        .version   = htole64(r->version),
    };

    iov_write(in, n_in, 0, &h, sizeof(h));
    if (!fits || !r->len)
        return sizeof(h);
    return sizeof(h) + (uint32_t)iov_write(in, n_in, sizeof(h), r->data, r->len);
}

static void finish(struct vq *q, const struct vq_ref *ref, const struct iovec *in, int n_in,
                   const struct reply *r)
{
    const struct vq_elem e = { .ref = *ref };

    vq_push(q, &e, write_reply(in, n_in, r));
}

/* 键和值的长度、flags 是否符合 type 的规定 */
static bool well_formed(const struct virtio_kv *kv, const struct request *r)
{
    bool cas     = kv->vd.driver_features & BIT(VIRTIO_KV_F_CAS);
    bool changes = r->type == VIRTIO_KV_T_SET || r->type == VIRTIO_KV_T_DEL;

    if (r->flags & ~(changes && cas ? VIRTIO_KV_REQ_F_IF_VERSION : 0))
        return false;
    if (r->key_len > VIRTIO_KV_MAX_KEY || r->value_len > le32toh(kv->cfg.max_value_len))
        return false;
    if (r->value_len && r->type != VIRTIO_KV_T_SET)
        return false;
    if (r->type == VIRTIO_KV_T_CANCEL)
        return !r->key_len;
    return r->key_len || r->type == VIRTIO_KV_T_NEXT;
}

/* 取出请求头，算出值的长度，键和值还没有拷。返回 false 表示连请求头和键都不完整，队列已经坏了 */
static bool parse(struct virtio_kv *kv, struct vq *q, const struct vq_elem *e, struct request *r)
{
    struct iovec out[VIRTIO_KV_QUEUE_SIZE];
    int n_out = vq_seg_slice(out, e->seg, e->n_out, 0, UINT64_MAX);
    uint64_t len = vq_seg_len(e->seg, e->n_out);
    struct virtio_kv_req h;

    r->n_in = vq_seg_slice(r->in, e->seg + e->n_out, e->n_in, 0, UINT64_MAX);
    if (iov_read(out, n_out, 0, &h, sizeof(h)) != sizeof(h) ||
        le32toh(h.key_len) > len - sizeof(h) ||
        vq_seg_len(e->seg + e->n_out, e->n_in) < sizeof(struct virtio_kv_resp)) {
        vq_fail_elem(q, e, "too short for the request header and key, or for the response header");
        return false;
    }
    len -= sizeof(h) + le32toh(h.key_len);
    r->type      = le16toh(h.type);
    r->flags     = le16toh(h.flags);
    r->key_len   = le32toh(h.key_len);
    r->value_len = len > UINT32_MAX ? UINT32_MAX : (uint32_t)len;
    r->version   = le64toh(h.version);
    r->tag       = le64toh(h.tag);
    return true;
}

static void copy_payload(struct virtio_kv *kv, const struct vq_elem *e, const struct request *r)
{
    struct iovec out[VIRTIO_KV_QUEUE_SIZE];
    int n = vq_seg_slice(out, e->seg, e->n_out, 0, UINT64_MAX);
    size_t off = sizeof(struct virtio_kv_req);

    iov_read(out, n, off, kv->key, r->key_len);
    iov_read(out, n, off + r->key_len, kv->value, r->value_len);
}

/* 键此刻的内容，GET 和 WAIT 的结果 */
static struct reply contents(const struct virtio_kv *kv, const void *key, uint32_t len)
{
    const struct kv_entry *e = kv_store_get(&kv->store, key, len);

    if (!e)
        return (struct reply){ .status = VIRTIO_KV_S_NOENT };
    return (struct reply){ VIRTIO_KV_S_OK, e->version, kv_value(e), e->value_len };
}

/* ------------------------------------------------------------------ */
/* 等待                                                                */
/* ------------------------------------------------------------------ */

static bool waits_live(struct virtio_kv *kv)
{
    return (kv->vd.driver_features & BIT(VIRTIO_KV_F_WAIT)) &&
           virtio_queue_live(&kv->vd, VIRTIO_KV_VQ_WAITS);
}

/* tag 非 NULL 时取消这些，否则完成版本号已经不同的。返回归还了几个 */
static unsigned finish_parked(struct virtio_kv *kv, const uint64_t *tag)
{
    static const struct reply canceled = { .status = VIRTIO_KV_S_CANCELED };
    struct vq *q = &kv->vd.queues[VIRTIO_KV_VQ_WAITS].vq;
    unsigned i, kept = 0, done;

    if (!kv->nr_parked || !waits_live(kv))
        return 0;
    for (i = 0; i < kv->nr_parked; i++) {
        struct virtio_kv_wait *w = &kv->parked[i];
        struct reply r;

        if (tag ? w->tag != *tag
                : w->version == kv_store_version(&kv->store, w->key, w->key_len)) {
            if (kept != i)
                kv->parked[kept] = *w;
            kept++;
            continue;
        }
        r = tag ? canceled : contents(kv, w->key, w->key_len);
        finish(q, &w->ref, w->in, w->n_in, &r);
    }
    done = kv->nr_parked - kept;
    kv->nr_parked = kept;
    if (done) {
        vq_flush(q);
        virtio_queue_notify(&kv->vd, VIRTIO_KV_VQ_WAITS);
    }
    return done;
}

static void park(struct virtio_kv *kv, const struct vq_elem *e, const struct request *r)
{
    struct virtio_kv_wait *w = &kv->parked[kv->nr_parked++];

    w->ref     = e->ref;
    w->version = r->version;
    w->tag     = r->tag;
    w->key_len = r->key_len;
    w->n_in    = r->n_in;
    memcpy(w->key, kv->key, r->key_len);
    memcpy(w->in, r->in, (size_t)r->n_in * sizeof(r->in[0]));
}

/* 把 waits 队列里此刻已有的请求都取出来，再完成该完成的。合法的驱动不会让设备同时拿着超过
 * Queue Size 个请求，所以取这么多就够了，parked 也放得下 */
static void take_waits(struct virtio_kv *kv)
{
    struct vq *q = &kv->vd.queues[VIRTIO_KV_VQ_WAITS].vq;
    struct vq_seg seg[VIRTIO_KV_QUEUE_SIZE];
    struct vq_elem e = { .seg = seg, .cap = VIRTIO_KV_QUEUE_SIZE };
    unsigned left = VIRTIO_KV_QUEUE_SIZE;
    struct request r;

    while (left-- && vq_pop(q, &e) == VQ_GOT) {
        struct reply bad = { .status = VIRTIO_KV_S_INVAL };

        if (kv->nr_parked == VIRTIO_KV_QUEUE_SIZE) {
            vq_fail_elem(q, &e, "more waits in flight than the queue holds");
            return;
        }
        if (!parse(kv, q, &e, &r))
            return;
        if (r.type != VIRTIO_KV_T_WAIT)
            bad.status = VIRTIO_KV_S_UNSUPP;
        if (r.type != VIRTIO_KV_T_WAIT || !well_formed(kv, &r)) {
            finish(q, &e.ref, r.in, r.n_in, &bad);
            continue;
        }
        copy_payload(kv, &e, &r);
        park(kv, &e, &r);
    }
    vq_flush(q);
    virtio_queue_notify(&kv->vd, VIRTIO_KV_VQ_WAITS);
    finish_parked(kv, NULL);
}

/* 两个队列之间没有次序：先取出已有的 WAIT，要取消的那个可能还在里面 */
static struct reply cancel(struct virtio_kv *kv, uint64_t tag)
{
    if (waits_live(kv)) {
        take_waits(kv);
        if (vq_broken(&kv->vd.queues[VIRTIO_KV_VQ_WAITS].vq))
            virtio_data_error(&kv->vd, "a virtqueue is broken");
    }
    return (struct reply){ .status = finish_parked(kv, &tag) ? VIRTIO_KV_S_OK
                                                             : VIRTIO_KV_S_NOENT };
}

/* ------------------------------------------------------------------ */
/* 请求                                                                */
/* ------------------------------------------------------------------ */

static uint32_t status_of(enum kv_result r)
{
    switch (r) {
    case KV_OK:       return VIRTIO_KV_S_OK;
    case KV_NOENT:    return VIRTIO_KV_S_NOENT;
    case KV_MISMATCH: return VIRTIO_KV_S_MISMATCH;
    /* host 没有内存了，对驱动来说和表满了一样：这次写不进去 */
    default:          return VIRTIO_KV_S_NOSPC;
    }
}

/* SET 和 DEL。成功之后 version 是新的（删掉就是 0），不符时是此刻的，都是键现在的版本号 */
static struct reply change(struct virtio_kv *kv, const struct request *r)
{
    const uint64_t *expected = r->flags & VIRTIO_KV_REQ_F_IF_VERSION ? &r->version : NULL;
    struct reply rep = { 0 };
    enum kv_result res;

    if (r->type == VIRTIO_KV_T_SET)
        res = kv_store_set(&kv->store, kv->key, r->key_len, kv->value, r->value_len, expected);
    else
        res = kv_store_del(&kv->store, kv->key, r->key_len, expected);
    rep.status = status_of(res);
    if (res == KV_OK || res == KV_MISMATCH)
        rep.version = kv_store_version(&kv->store, kv->key, r->key_len);
    if (res == KV_OK)
        finish_parked(kv, NULL);
    return rep;
}

static struct reply execute(struct virtio_kv *kv, const struct vq_elem *e, const struct request *r)
{
    const struct kv_entry *next;

    if (r->type < VIRTIO_KV_T_GET || r->type > VIRTIO_KV_T_CANCEL)
        return (struct reply){ .status = VIRTIO_KV_S_UNSUPP };
    if (!well_formed(kv, r))
        return (struct reply){ .status = VIRTIO_KV_S_INVAL };
    copy_payload(kv, e, r);
    switch (r->type) {
    case VIRTIO_KV_T_GET:
        return contents(kv, kv->key, r->key_len);
    case VIRTIO_KV_T_NEXT:
        next = kv_store_next(&kv->store, kv->key, r->key_len);
        if (!next)
            return (struct reply){ .status = VIRTIO_KV_S_NOENT };
        return (struct reply){ VIRTIO_KV_S_OK, next->version, next->data, next->key_len };
    case VIRTIO_KV_T_CANCEL:
        return cancel(kv, r->tag);
    default:
        return change(kv, r);
    }
}

static bool handle_requests(struct virtio_kv *kv)
{
    struct virtio_dev *vd = &kv->vd;
    struct vq *q = &vd->queues[VIRTIO_KV_VQ_REQUESTS].vq;
    struct vq_seg seg[VIRTIO_KV_QUEUE_SIZE];
    struct vq_elem e = { .seg = seg, .cap = VIRTIO_KV_QUEUE_SIZE };
    unsigned left = BATCH;
    struct request r;
    struct reply rep;

    do {
        vq_kick_disable(q);
        while (left && vq_pop(q, &e) == VQ_GOT) {
            if (!parse(kv, q, &e, &r))
                return false;
            rep = execute(kv, &e, &r);
            /* CANCEL 可能发现另一个队列坏了 */
            if (!virtio_queue_live(vd, VIRTIO_KV_VQ_REQUESTS))
                return false;
            finish(q, &e.ref, r.in, r.n_in, &rep);
            left--;
        }
        vq_flush(q);
        virtio_queue_notify(vd, VIRTIO_KV_VQ_REQUESTS);
        if (!left)
            return true;
    } while (vq_kick_enable(q));
    return false;
}

static bool handle_waits(struct virtio_kv *kv)
{
    struct vq *q = &kv->vd.queues[VIRTIO_KV_VQ_WAITS].vq;

    if (!waits_live(kv)) {
        virtio_guest_warn(&kv->vd, "waits queue used without its feature, ignored");
        return false;
    }
    vq_kick_disable(q);
    take_waits(kv);
    return vq_kick_enable(q);
}

/* ------------------------------------------------------------------ */
/* virtio 设备                                                         */
/* ------------------------------------------------------------------ */

static bool kv_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_kv *kv = (struct virtio_kv *)vd;

    return qi == VIRTIO_KV_VQ_WAITS ? handle_waits(kv) : handle_requests(kv);
}

static void kv_reset(struct virtio_dev *vd)
{
    ((struct virtio_kv *)vd)->nr_parked = 0;
}

static const struct virtio_dev_ops kv_ops = {
    .handle_queue = kv_handle_queue,
    .reset        = kv_reset,
};

void virtio_kv_init(struct virtio_kv *kv, const char *name, uint64_t capacity, uint32_t max_value,
                    bool wait, bool cas)
{
    kv->cfg.max_key_len   = htole32(VIRTIO_KV_MAX_KEY);
    kv->cfg.max_value_len = htole32(max_value);
    kv->cfg.capacity      = htole64(capacity);
    kv_store_init(&kv->store, capacity);

    kv->vd.name         = name;
    kv->vd.device_id    = VIRTIO_ID_KV;
    kv->vd.ops          = &kv_ops;
    kv->vd.nr_queues    = wait ? 2 : 1;
    kv->vd.queue_size   = VIRTIO_KV_QUEUE_SIZE;
    kv->vd.config       = &kv->cfg;
    kv->vd.config_len   = sizeof(kv->cfg);
    kv->vd.dev_features = (wait ? BIT(VIRTIO_KV_F_WAIT) : 0) | (cas ? BIT(VIRTIO_KV_F_CAS) : 0);
    kv->vd.unordered_queues = ~0u;      /* kv_abi.h：归还的次序没有意义 */
}

/* ------------------------------------------------------------------ */
/* host 一侧                                                           */
/* ------------------------------------------------------------------ */

enum kv_result virtio_kv_set(struct virtio_kv *kv, const void *key, uint32_t key_len,
                             const void *value, uint32_t value_len)
{
    enum kv_result r = kv_store_set(&kv->store, key, key_len, value, value_len, NULL);

    finish_parked(kv, NULL);
    return r;
}

enum kv_result virtio_kv_del(struct virtio_kv *kv, const void *key, uint32_t key_len)
{
    enum kv_result r = kv_store_del(&kv->store, key, key_len, NULL);

    finish_parked(kv, NULL);
    return r;
}

void virtio_kv_set_capacity(struct virtio_kv *kv, uint64_t capacity)
{
    kv->store.capacity = capacity;
    kv->cfg.capacity   = htole64(capacity);
    virtio_config_changed(&kv->vd);
}
