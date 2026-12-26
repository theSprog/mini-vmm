/* include/usernet/tcp.h — 一条 TCP 连接的状态，只给 src/usernet/tcp*.c 用
 *
 * guest 以为它在和外面的主机说 TCP，其实另一端就是这里：连接在协议栈里终结，外面的那一段是 host
 * 内核的另一条连接，两段之间只传字节。
 *
 *             这里的 TCP                                   host 内核的 TCP
 *   guest ═══════════════════ [rx 缓冲] → write(stream) ═══════════════════ 外面的主机
 *         ═══════════════════ [tx 缓冲] ← read(stream)  ═══════════════════
 *
 * 流量控制靠两个缓冲的大小固定来传递：外面不收，write 写不进去，rx 满了，通告给 guest 的窗口变成
 * 0；guest 不收，tx 里的数据得不到确认，满了就不再 read，host 内核的接收缓冲随后也满，由它的窗口
 * 让外面停下。
 *
 * guest 和这里之间的网线可能丢段、打乱次序，也可能延迟很大，所以两边都要会补救。
 *
 *   tcp.c            连接的产生和消失，和 host 的 socket 之间的读写，时限
 *   tcp_input.c      收到一个段：RFC 9293 3.10.7 的 SEGMENT ARRIVES，先到的段留着等前面的
 *   tcp_recovery.c   发出去的段丢了没有，该重传哪一段：RTT、重传定时器、SACK
 *   tcp_cc.c 等      一次放多少在路上（usernet/tcp_cc.h）
 *   tcp_output.c     按上面这些决定现在能发什么，生成段
 */
#ifndef USERNET_TCP_H
#define USERNET_TCP_H

#include <string.h>
#include <sys/uio.h>
#include <linux/tcp.h>

#include "usernet/stack.h"
#include "usernet/tcp_cc.h"
#include "usernet/tcp_ranges.h"

/* ------------------------------------------------------------------ */
/* 环形缓冲                                                            */
/* ------------------------------------------------------------------ */

/* 每个方向一个，2 的幂。窗口最大就是它，要装得下一个往返时间里能到的数据；guest 和这里只隔一根
 * 虚拟网线，外面那一段的往返时间由 host 内核的缓冲负责 */
#define TCP_BUF_SIZE   USERNET_WINDOW
/* 首部里的窗口只有 16 位，右移这么多位才放得下 TCP_BUF_SIZE */
#define TCP_WND_SHIFT  3

_Static_assert(TCP_BUF_SIZE >> TCP_WND_SHIFT <= UINT16_MAX, "window field");

struct tcp_ring {
    uint8_t *mem;               /* TCP_BUF_SIZE 字节 */
    uint32_t start, len;
};

/* 从第 off 个字节起、长 n 的一段内存，绕过末尾时分成两块。返回块数 */
static inline int ring_iov(const struct tcp_ring *r, uint32_t off, uint32_t n, struct iovec iov[2])
{
    uint32_t at = (r->start + off) % TCP_BUF_SIZE, first = TCP_BUF_SIZE - at;

    if (first > n)
        first = n;
    iov[0] = (struct iovec){ r->mem + at, first };
    iov[1] = (struct iovec){ r->mem, n - first };
    return n > first ? 2 : 1;
}

static inline uint32_t ring_space(const struct tcp_ring *r)
{
    return TCP_BUF_SIZE - r->len;
}

/* 写在末尾之后再隔 gap 个字节的地方，len 不变：前面缺的补上之后，由调用者一起加进去。gap + n 不
 * 大于 ring_space */
static inline void ring_write(struct tcp_ring *r, uint32_t gap, const uint8_t *data, uint32_t n)
{
    struct iovec iov[2];

    ring_iov(r, r->len + gap, n, iov);
    memcpy(iov[0].iov_base, data, iov[0].iov_len);
    memcpy(iov[1].iov_base, data + iov[0].iov_len, iov[1].iov_len);
}

/* 去掉最前面的 n 个字节，n 不大于 len */
static inline void ring_drop(struct tcp_ring *r, uint32_t n)
{
    r->start = (r->start + n) % TCP_BUF_SIZE;
    r->len -= n;
}

/* ------------------------------------------------------------------ */
/* 连接                                                                */
/* ------------------------------------------------------------------ */

/* 名字和含义同 RFC 9293 3.3.2，只有 LISTEN 不同：它是已经收到 guest 的 SYN、正在等 host 连上外面的
 * 主机。连上之前不回 SYN,ACK，否则 guest 会以为外面答应了。外面来连 guest 的，从 SYN-SENT 开始 */
enum tcp_state {
    TCPS_CLOSED,                /* guest 那一段已经结束，可能还在把剩下的数据写给 host */
    TCPS_LISTEN,
    TCPS_SYN_SENT,
    TCPS_SYN_RECEIVED,
    TCPS_ESTABLISHED,
    TCPS_FIN_WAIT_1,
    TCPS_FIN_WAIT_2,
    TCPS_CLOSE_WAIT,
    TCPS_CLOSING,
    TCPS_LAST_ACK,
    TCPS_TIME_WAIT,
};

/* 发送的一方认为网络怎么样 */
enum tcp_phase {
    TCPP_OPEN,                  /* 没有迹象表明丢了什么 */
    TCPP_RECOVERY,              /* 从 SACK 或者重复的 ACK 得知丢了，正在补：快速恢复 */
    TCPP_LOSS,                  /* 等确认等到超时，当作路上的全丢了 */
};

/* RFC 里的变量名把点换成下划线就是这里的字段：SND.UNA 是 snd_una。始终成立的关系：
 *   - tx 里是从 snd_una 开始还没有被确认的数据，前 snd_nxt - snd_una 个字节已经发过（SYN 和 FIN
 *     各占一个序号，但是不在 tx 里）；
 *   - rx 里是 rcv_nxt 之前、还没有写给 host 的数据，rx.len + rcv_wnd <= TCP_BUF_SIZE，所以窗口
 *     之内的数据一定放得下。先到的那些已经写在它们该在的位置上，early 记着是哪几段，都在 rcv_nxt
 *     之后；
 *   - sacked 里的都在 snd_una 和 snd_nxt 之间。它只是提示，对方可以反悔（RFC 2018 第 8 节），所以
 *     tx 里的数据要等确认号越过了才能丢；
 *   - stream 不是 NULL 时，这个连接不会被释放，host 一侧的事件总能找到它 */
struct usernet_conn {
    enum tcp_state state;
    bool inbound;               /* 由外面开始的 */

    /* 两端的地址，都是 guest 看到的 */
    struct in6_addr guest, peer;
    uint16_t guest_port, peer_port;

    /* 发给 guest */
    uint32_t iss, snd_una, snd_nxt;
    uint32_t snd_wnd, snd_wl1;
    uint32_t snd_wnd_max;       /* 见过的最大的窗口，用来猜 guest 的缓冲有多大 */
    uint8_t  snd_shift;
    uint16_t snd_mss;
    bool     fin_sent;
    struct tcp_ring tx;

    /* 丢了什么，要重传什么，见 tcp_recovery.c */
    enum tcp_phase    phase;
    struct tcp_ranges sacked;
    unsigned          dup_acks;     /* RFC 6675 和 5681 的 DupAcks */
    uint32_t          recovery_point;   /* 确认到这里，这一轮恢复就结束 */
    uint32_t          lost_below;   /* 在它之前、没有被 SACK 的，都当作丢了 */
    uint32_t          high_rxt;     /* 在它之前的，这一轮已经重传过 */
    uint32_t          rescue_rxt;   /* 确认越过它之后，才可以重传末尾的那一段碰运气 */
    bool              rxt_now;      /* 重传第一段，不管 cwnd */

    /* 往返时间和重传定时器，RFC 6298 */
    bool     syn_lost;              /* SYN 或者 SYN,ACK 重传过 */
    bool     rtt_valid;             /* srtt 和 rttvar 有效 */
    double   srtt, rttvar;          /* 毫秒 */
    unsigned backoff;               /* 连续超时了几次，每次 RTO 加倍 */
    uint64_t rto_at_ms;             /* 到这时重传，0 表示没有在等 */
    uint32_t timeout_una;           /* 上次超时的时候的 snd_una */
    uint64_t silent_since_ms;       /* 从第一次超时起 guest 没有任何回应，0 表示不是这样 */
    /* 正在量一次往返时间：rtt_seq 被确认的时候就得到结果。一个往返只量一次，这是 RFC 6298 的系数
     * 所假定的 */
    bool     rtt_timing;
    uint32_t rtt_seq;
    uint64_t rtt_start_ms;

    struct tcp_cc cc;
    uint32_t limited_seq;           /* 在它之前的数据发出时，cwnd 用满了 */
    uint64_t sent_ms;               /* 上次发出新数据的时间 */

    /* 从 guest 收 */
    uint32_t irs, rcv_nxt, rcv_wnd;
    uint8_t  rcv_shift;
    bool     fin_received;
    struct tcp_ring rx;
    struct tcp_ranges early;        /* 前面缺了东西、已经先到的 */
    bool     fin_early;             /* 收到过 FIN，在 fin_seq，之前的不一定到齐了 */
    uint32_t fin_seq;

    /* 握手时商定的选项。SYN-SENT 时是这里提出来的，和 rcv_shift 一样，guest 没有答应的再去掉 */
    bool     sack_ok;
    bool     ts_ok;                 /* 时间戳，RFC 7323。每个段多占 TCP_TS_LEN 个字节 */
    uint32_t ts_recent, last_ack_sent;

    /* host 的 socket。readable 和 writable 表示“试一下可能有收获”：试过不行才清掉，等 host 再通知，
     * 所以这里从不需要告诉 host 现在关心什么 */
    struct usernet_stream *stream;
    bool     readable, writable;
    bool     eof;               /* 读到了头，之后要发 FIN */
    bool     shut;              /* 已经告诉外面 guest 不再发送 */

    /* 留给 un_tcp_flush 做的事 */
    bool     dirty;             /* 有变化，要看看能做什么 */
    bool     ack_now;           /* 欠 guest 一个 ACK */
    bool     rst_now;           /* 欠 guest 一个 RST，发出去之后就释放 */

    uint64_t used_ms;           /* 上次有动静，或者进入 TIME-WAIT 的时间 */
    /* 有数据要发，但是窗口太小，路上又没有别的段会引来新的消息：到这时主动问一下。0 表示没有在等 */
    uint64_t probe_at_ms;
    /* 有段要发，但是不知道 guest 的 MAC：到这时再问一次。0 表示没有在等 */
    uint64_t mac_at_ms;
};

/* 没有选项时一个段最多装多少数据，也是在 MSS 选项里告诉 guest 的值（RFC 9293 3.7.1） */
static inline uint16_t tcp_max_mss(const struct usernet_conn *c)
{
    return (uint16_t)(un_ip_room(c->guest) - sizeof(struct tcphdr));
}

/* 首部里的选项（RFC 9293 3.2、RFC 7323、RFC 2018） */
enum {
    TCP_OPT_END, TCP_OPT_NOP, TCP_OPT_MSS, TCP_OPT_WSCALE, TCP_OPT_SACK_OK, TCP_OPT_SACK,
    TCP_OPT_TIMESTAMP = 8,
};
/* 时间戳选项连同补齐到 4 的倍数的两个字节 */
#define TCP_TS_LEN      12
/* 选项最多 40 个字节，没有时间戳时最多放得下这么多段 SACK */
#define TCP_MAX_SACKS   4

/* 握手还没有完成 */
static inline bool tcp_opening(const struct usernet_conn *c)
{
    return c->state == TCPS_LISTEN || c->state == TCPS_SYN_SENT || c->state == TCPS_SYN_RECEIVED;
}

/* 收到的一个段，已经检查过。len 只算数据，不算 SYN 和 FIN */
struct tcp_seg {
    uint32_t       seq, ack;
    uint16_t       wnd;         /* 首部里的值，没有左移 */
    bool           syn, fin, rst, has_ack;
    const uint8_t *data;
    uint32_t       len;
    bool           has_ts;
    uint32_t       ts_val, ts_ecr;
    unsigned       nr_sacks;
    struct tcp_range sacks[TCP_MAX_SACKS];
    /* 只在 SYN 里有意义的选项 */
    uint16_t       mss;         /* 没有这个选项时是默认值 */
    bool           has_wscale, sack_ok;
    uint8_t        wscale;
};

const char *tcp_state_name(enum tcp_state s);
void tcp_set_state(struct usernet *un, struct usernet_conn *c, enum tcp_state s);

/* tcp.c */

/* seg 是 guest 的 SYN 或者 SYN,ACK，记下里面的序号和选项 */
void tcp_take_syn(struct usernet_conn *c, const struct tcp_seg *seg);

/* 处理一个 SYN：建立一项，让 host 去连外面的主机。old 是同一对地址端口上刚结束的连接，或者 NULL */
void tcp_open(struct usernet *un, const struct ip_info *ip, uint16_t sport, uint16_t dport,
              const struct tcp_seg *seg, struct usernet_conn *old);
/* 立刻结束：host 那一段用 RST 关掉，没有写出去的数据作废。tell_guest 时也给 guest 一个 RST */
void tcp_abort(struct usernet *un, struct usernet_conn *c, bool tell_guest);

/* tcp_recovery.c */

/* seg 完成了握手，开始发送数据。snd_mss 和选项已经定了 */
void tcp_recovery_start(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg);
/* 发出了数据、SYN 或者 FIN，其中第一段到 end 为止，它会引来确认。fresh 表示是第一次发 */
void tcp_sent(struct usernet *un, struct usernet_conn *c, uint32_t end, bool fresh);
/* seg 确认了 acked 个字节（可以是 0），snd_una 已经更新，窗口还没有。same_window 见 RFC 5681 第 2 节
 * 对重复 ACK 的定义 */
void tcp_acked(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg,
               uint32_t acked, bool same_window);
/* 估计还有多少字节在路上 */
uint32_t tcp_pipe(const struct usernet_conn *c);
/* 该重传的下一段，没有时返回 false。guess 是 false 时只给已经断定丢了的；没有这样的，也没有新的数据
 * 可发的时候，用 true 再问一次，给出可能丢了的。*rescue 表示这是末尾的那一段，不算进 high_rxt */
bool tcp_next_retransmit(const struct usernet_conn *c, bool guess, struct tcp_range *r,
                         bool *rescue);
/* 现在的 RTO */
uint64_t tcp_rto(const struct usernet_conn *c);
/* rto_at_ms 到了 */
void tcp_timeout(struct usernet *un, struct usernet_conn *c);
/* 又一次没有等到回应。太久了就结束连接，返回 true */
bool tcp_give_up(struct usernet *un, struct usernet_conn *c);

/* tcp_output.c */

/* 发出现在能发的：SYN、SYN,ACK、窗口允许的数据、FIN、欠着的 ACK。返回 false 表示还有剩下的，因为网线
 * 满了，或者还不知道 guest 的 MAC；段没有交出去就当没有发过，所以这里不会丢 */
bool tcp_output(struct usernet *un, struct usernet_conn *c);
/* 立刻回一个 ACK，带着 SACK。返回它交出去了没有 */
bool tcp_send_ack(struct usernet *un, struct usernet_conn *c);
/* 不属于任何连接的 RST，从 src 发给 dst。ack 是 NULL 时不带确认号 */
void tcp_send_rst(struct usernet *un, struct in6_addr src, uint16_t sport, struct in6_addr dst,
                  uint16_t dport, uint32_t seq, const uint32_t *ack);

#endif /* USERNET_TCP_H */
