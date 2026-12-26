/* include/usernet/tcp_cc.h — 拥塞控制：一次往网络里放多少数据
 *
 * 接收窗口说的是对方收得下多少，拥塞窗口 cwnd 是对“路上装得下多少”的猜测，发送的一方取两者中小的。
 * 没有人告诉它路有多宽，只能慢慢加大，直到丢包说明放多了，再退回来。加得多快、退到多少就是一个
 * 算法，其余的（什么算丢包、重传哪一段）和算法无关，不在这里。
 *
 *            慢启动：每个往返加倍      拥塞避免：由算法决定          丢包：ssthresh 由算法决定
 *   cwnd     初值 ──────────→ ssthresh ─────────────────→ 丢包 → 快速恢复：cwnd = ssthresh
 *                                                              → 超时：cwnd 回到一个段，重新慢启动
 *
 * 单位都是字节。
 */
#ifndef USERNET_TCP_CC_H
#define USERNET_TCP_CC_H

#include <stdbool.h>
#include <stdint.h>

struct tcp_cc;

/* 一个 ACK 确认了新的数据 */
struct tcp_cc_ack {
    uint32_t acked;             /* 多少字节 */
    uint64_t now_ms;
    double   srtt_ms;           /* 平滑过的往返时间 */
    /* 这些数据发出的时候，cwnd 是不是用满了。没有用满就没有试探过现在的 cwnd，不能因为它们都到了
     * 就再加大 */
    bool     limited;
};

struct tcp_cc_ops {
    const char *name;
    /* 拥塞避免阶段的一个 ACK，加大 cwnd */
    void     (*avoid)(struct tcp_cc *cc, const struct tcp_cc_ack *a);
    /* 发现丢包，cwnd 还没有变。timeout 表示是等确认超时才发现的。返回新的 ssthresh。
     *
     * 从 cwnd 减，不是从发出去还没有确认的字节数（RFC 5681 的 FlightSize）减：后者在这里说明不了路
     * 有多宽。协议栈攒一批确认才发送一次，确认和丢包的消息在同一批里时新数据还没有补上，它偏小；重传
     * 的段又丢了时确认号停在那里，新数据照发，它一直涨到整个缓冲。RFC 9438 4.6 允许用 cwnd，条件是
     * 没有用满时不加大，tcp_cc_ack 的 limited 保证了这一点 */
    uint32_t (*lost)(struct tcp_cc *cc, bool timeout);
};

struct tcp_cc {
    const struct tcp_cc_ops *ops;
    uint32_t mss;
    uint32_t cwnd, ssthresh;
    union {
        struct {
            uint32_t acked;     /* 拥塞避免阶段攒下的、还没有换成 cwnd 的 */
        } reno;
        /* 名字同 RFC 9438 4.1.2，窗口的单位是段，时间的单位是秒 */
        struct {
            bool     in_epoch;  /* 下面三项和 k 有效 */
            uint64_t epoch_ms, last_ms;
            double   w_est;
            double   k;
            double   w_max;     /* 0 表示没有上次的窗口可以参照 */
            double   cwnd_prior;
            double   cwnd;      /* 比 tcp_cc.cwnd 精确，一个 ACK 往往只加零点几段 */
        } cubic;
    };
};

/* 没有这个名字时返回 NULL */
const struct tcp_cc_ops *tcp_cc_find(const char *name);
extern const struct tcp_cc_ops tcp_cc_reno, tcp_cc_cubic;

/* 开始一条连接，mss 是一个段最多装的数据 */
void tcp_cc_init(struct tcp_cc *cc, const struct tcp_cc_ops *ops, uint32_t mss);
void tcp_cc_ack(struct tcp_cc *cc, const struct tcp_cc_ack *a);
/* 从 SACK 或者重复的 ACK 发现丢包 */
void tcp_cc_lost(struct tcp_cc *cc);
/* 等确认超时。again 表示同一段数据已经超时过，这时没有新的消息说明路变窄了，ssthresh 不再减 */
void tcp_cc_timeout(struct tcp_cc *cc, bool again);
/* 很久没有发送，之前猜的 cwnd 可能已经不对，从头试探 */
void tcp_cc_restart(struct tcp_cc *cc);

#endif /* USERNET_TCP_CC_H */
