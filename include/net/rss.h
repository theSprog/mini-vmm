/* include/net/rss.h — VMM 一侧的 RSS 哈希，规则和数据结构见 net/rss_classify.h */
#ifndef NET_RSS_H
#define NET_RSS_H

#include <stddef.h>
#include <stdint.h>

#include "net/rss_config.h"

/* 展开 key。len 不足 RSS_KEY_LEN 时缺的部分当作 0，超出的不用 */
void rss_set_key(struct rss_config *c, const uint8_t *key, size_t len);

/* 算一帧（从以太网头开始）的哈希，返回 VIRTIO_NET_HASH_REPORT_*。是 NONE 时 *hash 为 0 */
uint16_t rss_hash_frame(const struct rss_config *c, const uint8_t *frame, size_t len,
                        uint32_t *hash);

#endif /* NET_RSS_H */
