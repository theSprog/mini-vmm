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
 * 代码分三个文件：tcp_input.c 是 RFC 9293 3.10.7 的 SEGMENT ARRIVES，tcp_output.c 决定现在能发
 * 什么并且生成段，tcp.c 管连接的产生和消失、和 host 的 socket 之间的读写。
 */
#ifndef USERNET_TCP_H
#define USERNET_TCP_H

#include <string.h>
#include <sys/uio.h>
#include <linux/tcp.h>

#include "usernet/stack.h"

/* ------------------------------------------------------------------ */
/* 序号                                                                */
/* ------------------------------------------------------------------ */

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

/* ------------------------------------------------------------------ */
/* 环形缓冲                                                            */
/* ------------------------------------------------------------------ */

/* 每个方向一个，2 的幂。窗口最大就是它，要装得下一个往返时间里能到的数据；guest 和这里只隔一根
 * 虚拟网线，外面那一段的往返时间由 host 内核的缓冲负责 */
#define TCP_BUF_SIZE   (128u * 1024)
/* 首部里的窗口只有 16 位，右移这么多位才放得下 TCP_BUF_SIZE */
#define TCP_WND_SHIFT  2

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

/* 在末尾加 n 个字节，n 不大于 ring_space */
static inline void ring_put(struct tcp_ring *r, const uint8_t *data, uint32_t n)
{
    struct iovec iov[2];

    ring_iov(r, r->len, n, iov);
    memcpy(iov[0].iov_base, data, iov[0].iov_len);
    memcpy(iov[1].iov_base, data + iov[0].iov_len, iov[1].iov_len);
    r->len += n;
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

/* 名字和含义同 RFC 9293 3.3.2。两处和那里不同：
 *   - LISTEN 是已经收到 SYN、正在等 host 连上外面的主机。连上之前不回 SYN,ACK，否则 guest 会以为
 *     外面答应了；
 *   - 没有 SYN-SENT，因为连接总是由 guest 发起 */
enum tcp_state {
    TCPS_CLOSED,                /* guest 那一段已经结束，可能还在把剩下的数据写给 host */
    TCPS_LISTEN,
    TCPS_SYN_RECEIVED,
    TCPS_ESTABLISHED,
    TCPS_FIN_WAIT_1,
    TCPS_FIN_WAIT_2,
    TCPS_CLOSE_WAIT,
    TCPS_CLOSING,
    TCPS_LAST_ACK,
    TCPS_TIME_WAIT,
};

/* RFC 里的变量名把点换成下划线就是这里的字段：SND.UNA 是 snd_una。始终成立的关系：
 *   - tx 里是从 snd_una 开始还没有被确认的数据，前 snd_nxt - snd_una 个字节已经发过（SYN 和 FIN
 *     各占一个序号，但是不在 tx 里）；
 *   - rx 里是 rcv_nxt 之前、还没有写给 host 的数据，rx.len + rcv_wnd <= TCP_BUF_SIZE，所以窗口
 *     之内的数据一定放得下；
 *   - stream 不是 NULL 时，这个连接不会被释放，host 一侧的事件总能找到它 */
struct usernet_conn {
    enum tcp_state state;

    /* 两端的地址，都是 guest 看到的 */
    uint32_t guest, peer;
    uint16_t guest_port, peer_port;

    /* 发给 guest */
    uint32_t iss, snd_una, snd_nxt;
    uint32_t snd_wnd, snd_wl1, snd_wl2;
    uint32_t snd_wnd_max;       /* 见过的最大的窗口，用来猜 guest 的缓冲有多大 */
    uint8_t  snd_shift;
    uint16_t snd_mss;
    bool     fin_sent;
    struct tcp_ring tx;

    /* 从 guest 收 */
    uint32_t irs, rcv_nxt, rcv_wnd;
    uint8_t  rcv_shift;
    bool     fin_received;
    struct tcp_ring rx;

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
    uint64_t override_ms;       /* 到这时不管段多小都发，0 表示没有在等 */
};

/* 没有选项时一个段最多装多少数据，也是在 MSS 选项里告诉 guest 的值（RFC 9293 3.7.1） */
#define TCP_MAX_MSS  (UN_MTU - sizeof(struct iphdr) - sizeof(struct tcphdr))

/* 首部里的选项（RFC 9293 3.2、RFC 7323 2.2） */
enum { TCP_OPT_END, TCP_OPT_NOP, TCP_OPT_MSS, TCP_OPT_WSCALE };

/* 收到的一个段，已经检查过。len 只算数据，不算 SYN 和 FIN */
struct tcp_seg {
    uint32_t       seq, ack;
    uint16_t       wnd;         /* 首部里的值，没有左移 */
    bool           syn, fin, rst, has_ack;
    const uint8_t *data;
    uint32_t       len;
    /* 选项，只在 SYN 里有意义 */
    uint16_t       mss;         /* 没有这个选项时是默认值 */
    bool           has_wscale;
    uint8_t        wscale;
};

const char *tcp_state_name(enum tcp_state s);
void tcp_set_state(struct usernet *un, struct usernet_conn *c, enum tcp_state s);

/* tcp.c */

/* 处理一个 SYN：建立一项，让 host 去连外面的主机。old 是同一对地址端口上刚结束的连接，或者 NULL */
void tcp_open(struct usernet *un, const struct ipv4_info *ip, uint16_t sport, uint16_t dport,
              const struct tcp_seg *seg, struct usernet_conn *old);
/* 立刻结束：host 那一段用 RST 关掉，没有写出去的数据作废。tell_guest 时也给 guest 一个 RST */
void tcp_abort(struct usernet *un, struct usernet_conn *c, bool tell_guest);

/* tcp_output.c */

/* 发出现在能发的：SYN,ACK、窗口允许的数据、FIN、欠着的 ACK。返回 false 表示还有剩下的，因为网线
 * 满了，或者还不知道 guest 的 MAC；段没有交出去就当没有发过，所以这里不会丢 */
bool tcp_output(struct usernet *un, struct usernet_conn *c);
/* 不属于任何连接的 RST，从 src 发给 dst。ack 是 NULL 时不带确认号 */
void tcp_send_rst(struct usernet *un, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                  uint32_t seq, const uint32_t *ack);

#endif /* USERNET_TCP_H */
