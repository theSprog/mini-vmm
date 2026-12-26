/* src/usernet/tcp_output.c — 决定现在能发什么，生成段（RFC 9293 3.7、3.8.6） */
#include <arpa/inet.h>

#include "usernet/tcp.h"

/* 窗口太小时最多等多久，RFC 9293 3.8.6.2.1 建议 0.1 到 1 秒 */
#define OVERRIDE_MS  200

enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };

struct endpoints {
    uint32_t src, dst;
    uint16_t sport, dport;
};

/* 在 p 里的选项和数据前面加上首部，发出去。opt_len 是选项的长度，4 的倍数 */
static bool transmit(struct usernet *un, struct tx_pkt *p, const struct endpoints *e, uint32_t seq,
                     uint32_t ack, unsigned flags, uint32_t wnd, size_t opt_len)
{
    struct tcphdr *t = tx_push(p, sizeof(*t));
    uint16_t sum;

    *t = (struct tcphdr){
        .source = htons(e->sport),
        .dest = htons(e->dport),
        .seq = htonl(seq),
        .ack_seq = htonl(flags & ACK ? ack : 0),
        .doff = (sizeof(*t) + opt_len) / 4,
        .fin = !!(flags & FIN),
        .syn = !!(flags & SYN),
        .rst = !!(flags & RST),
        .psh = !!(flags & PSH),
        .ack = !!(flags & ACK),
        .window = htons(wnd > UINT16_MAX ? UINT16_MAX : (uint16_t)wnd),
    };
    sum = un_sum_pseudo(e->src, e->dst, IPPROTO_TCP, p->len);
    t->check = (uint16_t)~un_sum(sum, t, p->len);
    if (!un_ipv4_output(un, p, e->src, e->dst, IPPROTO_TCP))
        return false;
    un->counters[USERNET_TCP_TX]++;
    return true;
}

void tcp_send_rst(struct usernet *un, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                  uint32_t seq, const uint32_t *ack)
{
    struct endpoints e = { src, dst, sport, dport };
    struct tx_pkt p;

    tx_init(&p);
    transmit(un, &p, &e, seq, ack ? *ack : 0, ack ? RST | ACK : RST, 0, 0);
}

/* 从 tx 的第 off 个字节起带上 len 个字节的数据。交出去了才返回 true */
static bool send_segment(struct usernet *un, struct usernet_conn *c, unsigned flags, uint32_t off,
                         uint32_t len)
{
    struct endpoints e = { c->peer, c->guest, c->peer_port, c->guest_port };
    struct iovec iov[2];
    struct tx_pkt p;

    /* 等 ARP 回答的包只留得住一个，后面的会把前面的顶掉。这里一次可能发很多个，所以先问清楚 */
    if (!un_arp_ready(un, c->guest))
        return false;
    tx_init(&p);
    if (len) {
        ring_iov(&c->tx, off, len, iov);
        memcpy(tx_append(&p, iov[0].iov_len), iov[0].iov_base, iov[0].iov_len);
        memcpy(tx_append(&p, iov[1].iov_len), iov[1].iov_base, iov[1].iov_len);
    }
    if (!transmit(un, &p, &e, c->snd_nxt, c->rcv_nxt, flags | ACK,
                  flags & RST ? 0 : c->rcv_wnd >> c->rcv_shift, 0))
        return false;
    c->ack_now = false;
    return true;
}

static bool send_syn_ack(struct usernet *un, struct usernet_conn *c)
{
    struct endpoints e = { c->peer, c->guest, c->peer_port, c->guest_port };
    const uint16_t mss = TCP_MAX_MSS;
    const uint8_t opt[] = {
        TCP_OPT_MSS, 4, mss >> 8, mss & 0xff,
        TCP_OPT_NOP, TCP_OPT_WSCALE, 3, TCP_WND_SHIFT,
    };
    /* 对方的 SYN 里有窗口扩大选项时，回答里才可以有（RFC 7323 2.2） */
    size_t opt_len = c->rcv_shift ? sizeof(opt) : 4;
    struct tx_pkt p;

    if (!un_arp_ready(un, c->guest))
        return false;
    tx_init(&p);
    memcpy(tx_append(&p, opt_len), opt, opt_len);
    /* SYN 里的窗口不移位，放不下时就是 65535 */
    if (!transmit(un, &p, &e, c->iss, c->rcv_nxt, SYN | ACK, c->rcv_wnd, opt_len))
        return false;
    c->snd_nxt = c->iss + 1;
    return true;
}

/* rx 腾出了地方，就把窗口的右边往前移。一次只移一点的话，guest 会跟着发很小的段，所以攒够一个段
 * 或者半个缓冲才移（RFC 9293 3.8.6.2.2） */
static void update_window(struct usernet_conn *c)
{
    uint32_t space = ring_space(&c->rx);

    if (space - c->rcv_wnd >= c->snd_mss || space - c->rcv_wnd >= TCP_BUF_SIZE / 2) {
        c->rcv_wnd = space;
        c->ack_now = true;
    }
}

/* 下一个段带多少数据，0 表示现在不发。只发得出一小段时要不要发，规则来自 RFC 9293 3.8.6.2.1，编号
 * 和那里一样。没有实现 Nagle 算法（方括号里的条件）：它为了攒成大段而等前一个段的确认，而数据是
 * 外面的程序发来的，那边的 TCP 已经替它做过这个决定，再等一次只会增加延迟 */
static uint32_t next_len(struct usernet *un, struct usernet_conn *c)
{
    uint32_t in_flight = c->snd_nxt - c->snd_una;
    uint32_t usable = c->snd_wnd > in_flight ? c->snd_wnd - in_flight : 0;
    uint32_t unsent = c->tx.len - in_flight;
    uint32_t n = unsent < usable ? unsent : usable;

    if (n >= c->snd_mss)                        /* (1) 能装满一个段 */
        return c->snd_mss;
    if (n == unsent)                            /* (2) 手头的都能发完 */
        return n;
    if (n && n >= c->snd_wnd_max / 2)           /* (3) guest 的缓冲本来就小 */
        return n;
    if (n && c->override_ms && c->override_ms <= un->now_ms)    /* (4) 等得太久了 */
        return n;
    /* 有确认在路上的话，它会带来新的窗口；没有的话，可能不会再有任何消息 */
    if (n && !in_flight && !c->override_ms)
        c->override_ms = un->now_ms + OVERRIDE_MS;
    return 0;
}

/* 数据发完之后才轮到 FIN。它占一个序号，也要在窗口里 */
static bool fin_is_next(const struct usernet_conn *c, uint32_t len)
{
    uint32_t end = c->snd_nxt - c->snd_una + len;

    return c->eof && end == c->tx.len && end < c->snd_wnd;
}

static bool send_data(struct usernet *un, struct usernet_conn *c)
{
    while (!c->fin_sent) {
        uint32_t off = c->snd_nxt - c->snd_una, len = next_len(un, c);
        bool fin = fin_is_next(c, len);
        /* PSH 告诉 guest 后面暂时没有了，不必再等（RFC 9293 3.9.1.2） */
        unsigned flags = (len && off + len == c->tx.len ? PSH : 0) | (fin ? FIN : 0);

        if (!len && !fin)
            break;
        if (!send_segment(un, c, flags, off, len))
            return false;
        c->snd_nxt += len + fin;
        c->override_ms = 0;
        if (fin) {
            c->fin_sent = true;
            tcp_set_state(un, c, c->state == TCPS_ESTABLISHED ? TCPS_FIN_WAIT_1 : TCPS_LAST_ACK);
        }
    }
    return true;
}

bool tcp_output(struct usernet *un, struct usernet_conn *c)
{
    if (c->rst_now) {
        if (!send_segment(un, c, RST, 0, 0))
            return false;
        c->rst_now = false;
        return true;
    }
    if (c->state == TCPS_CLOSED || c->state == TCPS_LISTEN)
        return true;
    if (c->state == TCPS_SYN_RECEIVED && c->snd_nxt == c->iss)
        return send_syn_ack(un, c);
    if (c->state == TCPS_ESTABLISHED || c->state == TCPS_FIN_WAIT_1 || c->state == TCPS_FIN_WAIT_2)
        update_window(c);
    if ((c->state == TCPS_ESTABLISHED || c->state == TCPS_CLOSE_WAIT) && !send_data(un, c))
        return false;
    return !c->ack_now || send_segment(un, c, 0, 0, 0);
}
