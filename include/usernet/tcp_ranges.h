/* include/usernet/tcp_ranges.h — 序号空间里不相连的几段
 *
 * TCP 的两个方向各用一份。收的一方记着前面缺了东西、已经先到的那几段；发的一方记着对方用 SACK 说
 * 已经收到的那几段。后一份就是前一份在另一端的副本，所以是同一个结构。
 *
 * 各段互不重叠也不相邻，按最近一次变化的先后排列，最新的在最前面。SACK 选项要先报告刚到的那一段，
 * 然后是最近报告过的（RFC 2018 第 4 节），照这个顺序从头取就行。
 */
#ifndef USERNET_TCP_RANGES_H
#define USERNET_TCP_RANGES_H

#include <stdbool.h>
#include <stdint.h>

/* 序号是 32 位的，加到头就从 0 继续，所以不能直接比大小。只要两个序号相距不到 2^31，它们的差当作
 * 有符号数看，正负就是先后（RFC 9293 3.4） */
static inline bool seq_lt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static inline bool seq_le(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

static inline uint32_t seq_max(uint32_t a, uint32_t b)
{
    return seq_lt(a, b) ? b : a;
}

static inline uint32_t seq_min(uint32_t a, uint32_t b)
{
    return seq_lt(a, b) ? a : b;
}

/* 每隔一个段丢一个时段数最多，是窗口里段数的一半。对方发很小的段时可以更多，超出的不记，代价只是
 * 多重传一些：两个方向上的 SACK 都只是提示 */
#define TCP_MAX_RANGES  64

struct tcp_range {
    uint32_t start, end;                /* [start, end) */
};

struct tcp_ranges {
    unsigned         n;
    struct tcp_range r[TCP_MAX_RANGES];
};

/* 加上 [start, end)，和它重叠或相邻的合成一段，放到最前面。放不下时返回 false，什么也不变 */
bool tcp_ranges_add(struct tcp_ranges *rs, uint32_t start, uint32_t end);
/* 去掉 seq 之前的部分 */
void tcp_ranges_drop_below(struct tcp_ranges *rs, uint32_t seq);
/* [start, end) 是不是整个都在里面 */
bool tcp_ranges_cover(const struct tcp_ranges *rs, uint32_t start, uint32_t end);
/* 从 seq 起第一个不在里面的序号 */
uint32_t tcp_ranges_skip(const struct tcp_ranges *rs, uint32_t seq);
/* 从 seq 起第一个在里面的序号，没有时是 limit */
uint32_t tcp_ranges_next(const struct tcp_ranges *rs, uint32_t seq, uint32_t limit);
/* seq 之后有几段，一共多少字节 */
unsigned tcp_ranges_above(const struct tcp_ranges *rs, uint32_t seq, uint32_t *bytes);

#endif /* USERNET_TCP_RANGES_H */
