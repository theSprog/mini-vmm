/* include/net/rss_config.h — guest 设置的 RSS 规则，已经换算成分流时直接能用的样子
 *
 * VMM 写它，内核里的 eBPF 程序读它，两边按同一份定义编译。
 */
#ifndef NET_RSS_CONFIG_H
#define NET_RSS_CONFIG_H

#include <stdint.h>

/* 参加哈希的字节最多是两个 IPv6 地址加两个端口 */
#define RSS_INPUT_MAX   36
/* Toeplitz 哈希每吃进一个 bit，用掉 key 里从这一位开始的 32 位，所以 key 比输入长 4 字节 */
#define RSS_KEY_LEN     (RSS_INPUT_MAX + 4)
/* 规范要求设备至少支持 128 项 */
#define RSS_TABLE_LEN   128

struct rss_config {
    uint32_t hash_types;        /* VIRTIO_NET_RSS_HASH_TYPE_* 的组合 */
    uint16_t table_mask;        /* 间接表项数减 1，项数是 2 的幂 */
    uint16_t unclassified;      /* 没有算哈希的帧去哪一对 */
    uint16_t table[RSS_TABLE_LEN];
    /* key 展开成的表：输入的第 i 个字节是 v 时，它对哈希的贡献是 toeplitz[i][v]，整个哈希是
     * 各字节贡献的异或。直接按定义算要对输入的每一个 bit 移位、判断一次 */
    uint32_t toeplitz[RSS_INPUT_MAX][256];
};

#endif /* NET_RSS_CONFIG_H */
