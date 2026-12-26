/* src/net/rss.c — RSS 哈希，说明见 include/net/rss.h */
#include <string.h>

#include "net/rss.h"

struct rss_frame {
    const uint8_t *data;
    size_t         len;
};

static int frame_load(const struct rss_frame *f, uint32_t off, void *dst, uint32_t len)
{
    if (off > f->len || len > f->len - off)
        return -1;
    memcpy(dst, f->data + off, len);
    return 0;
}

#define RSS_LOAD(pkt, off, dst, len) frame_load(pkt, off, dst, len)
#include "net/rss_classify.h"

void rss_set_key(struct rss_config *c, const uint8_t *key, size_t len)
{
    uint8_t k[RSS_KEY_LEN + 1] = { 0 };
    unsigned i, bit, v;

    memcpy(k, key, len < RSS_KEY_LEN ? len : RSS_KEY_LEN);
    for (i = 0; i < RSS_INPUT_MAX; i++) {
        uint32_t *t = c->toeplitz[i];
        uint32_t window = (uint32_t)k[i] << 24 | k[i + 1] << 16 | k[i + 2] << 8 | k[i + 3];

        /* 最高位最先参加哈希，对应 key 里从第 8i 位开始的 32 位，下一位的窗口右移一位 */
        t[0] = 0;
        for (bit = 0; bit < 8; bit++) {
            t[0x80 >> bit] = window;
            window = window << 1 | ((k[i + 4] >> (7 - bit)) & 1);
        }
        for (v = 1; v < 256; v++)
            t[v] = t[v & (v - 1)] ^ t[v & -v];
    }
}

uint16_t rss_hash_frame(const struct rss_config *c, const uint8_t *frame, size_t len,
                        uint32_t *hash)
{
    struct rss_frame f = { frame, len };
    struct rss_input in;

    rss_classify(&f, c->hash_types, &in);
    *hash = in.report == VIRTIO_NET_HASH_REPORT_NONE ? 0 : rss_toeplitz(c, &in);
    return (uint16_t)in.report;
}
