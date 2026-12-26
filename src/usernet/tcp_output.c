/* src/usernet/tcp_output.c — 决定现在能发什么，生成段（RFC 9293 3.7、3.8.6） */
#include <arpa/inet.h>

#include "usernet/tcp.h"

enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };

struct endpoints {
    struct in6_addr src, dst;
    uint16_t sport, dport;
};

/* 填好 t 的校验和，或者留给 guest 去做。p 从 t 开始 */
static void finish_segment(const struct usernet *un, struct tx_pkt *p, struct tcphdr *t,
                           const struct endpoints *e)
{
    uint16_t sum = un_sum_pseudo(e->src, e->dst, IPPROTO_TCP, p->len);

    /* 要切成几段的，每一段的校验和都不同，只能由切的人算 */
    if (!p->gso_size && !(un->offload & USERNET_CSUM)) {
        t->check = (uint16_t)~un_sum(sum, t, p->len);
        return;
    }
    t->check = sum;
    p->unsummed = (const uint8_t *)t;
    p->csum_offset = offsetof(struct tcphdr, check);
    p->gso_hdr_len = (uint16_t)(t->doff * 4u);
}

/* 在 p 里的选项和数据前面加上首部，发出去。opt_len 是选项的长度，4 的倍数 */
static bool transmit(struct usernet *un, struct tx_pkt *p, const struct endpoints *e, uint32_t seq,
                     uint32_t ack, unsigned flags, uint32_t wnd, size_t opt_len)
{
    struct tcphdr *t = tx_push(p, sizeof(*t));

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
    finish_segment(un, p, t, e);
    if (!un_ip_output(un, p, e->src, e->dst, IPPROTO_TCP))
        return false;
    un->counters[USERNET_TCP_TX]++;
    return true;
}

void tcp_send_rst(struct usernet *un, struct in6_addr src, uint16_t sport, struct in6_addr dst,
                  uint16_t dport, uint32_t seq, const uint32_t *ack)
{
    struct endpoints e = { src, dst, sport, dport };
    struct tx_pkt p;

    tx_init(&p);
    transmit(un, &p, &e, seq, ack ? *ack : 0, ack ? RST | ACK : RST, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 选项                                                                */
/* ------------------------------------------------------------------ */

static void put_option(struct tx_pkt *p, uint8_t kind, uint8_t len, uint32_t v1, uint32_t v2)
{
    uint8_t *o = tx_append(p, len);

    v1 = htonl(v1);
    v2 = htonl(v2);
    o[0] = kind;
    o[1] = len;
    if (len >= 6)
        memcpy(o + 2, &v1, 4);
    if (len >= 10)
        memcpy(o + 6, &v2, 4);
}

/* 每个选项都补齐到 4 的倍数，补在前面：这样里面的 32 位数是对齐的 */
static void put_padding(struct tx_pkt *p, size_t n)
{
    memset(tx_append(p, n), TCP_OPT_NOP, n);
}

static void put_timestamp(const struct usernet *un, const struct usernet_conn *c, struct tx_pkt *p)
{
    put_padding(p, 2);
    put_option(p, TCP_OPT_TIMESTAMP, 10, (uint32_t)un->now_ms, c->ts_recent);
}

/* 先到的几段，最近变化的在前面 */
static void put_sacks(const struct usernet_conn *c, struct tx_pkt *p)
{
    unsigned n = c->ts_ok ? TCP_MAX_SACKS - 1 : TCP_MAX_SACKS, i;

    if (!c->sack_ok || !c->early.n)
        return;
    if (n > c->early.n)
        n = c->early.n;
    put_padding(p, 2);
    put_option(p, TCP_OPT_SACK, 2, 0, 0);
    for (i = 0; i < n; i++) {
        const uint32_t edges[] = { htonl(c->early.r[i].start), htonl(c->early.r[i].end) };

        memcpy(tx_append(p, sizeof(edges)), edges, sizeof(edges));
    }
    p->data[p->len - 8 * n - 1] = (uint8_t)(2 + 8 * n);
}

/* 回答 guest 的 SYN,ACK 里，除了 MSS 都只能在它的 SYN 里也有时才写（RFC 7323 2.2、3.2，RFC 2018） */
static void put_syn_options(const struct usernet *un, const struct usernet_conn *c,
                            struct tx_pkt *p)
{
    const uint16_t mss = tcp_max_mss(c);
    const uint8_t mss_opt[] = { TCP_OPT_MSS, 4, mss >> 8, mss & 0xff };
    const uint8_t scale_opt[] = { TCP_OPT_NOP, TCP_OPT_WSCALE, 3, TCP_WND_SHIFT };

    memcpy(tx_append(p, sizeof(mss_opt)), mss_opt, sizeof(mss_opt));
    if (c->ts_ok)
        put_timestamp(un, c, p);
    if (c->sack_ok) {
        put_padding(p, 2);
        put_option(p, TCP_OPT_SACK_OK, 2, 0, 0);
    }
    if (c->rcv_shift)
        memcpy(tx_append(p, sizeof(scale_opt)), scale_opt, sizeof(scale_opt));
}

/* ------------------------------------------------------------------ */
/* 一条连接的段                                                        */
/* ------------------------------------------------------------------ */

/* 等 ARP 回答的包只留得住一个，后面的会把前面的顶掉。这里一次可能发很多个，所以先问清楚。没有回答的话，
 * 除了时间没有别的会来提醒再问一次 */
static bool know_mac(struct usernet *un, struct usernet_conn *c)
{
    bool ready = un_neigh_ready(un, c->guest);

    c->mac_at_ms = ready ? 0 : un->now_ms + NEIGH_ASK_EVERY_MS;
    return ready;
}

/* 从序号 seq 起带上 tx 里 len 个字节的数据，比一个段长的由 guest 去切。交出去了才返回 true */
static bool send_segment(struct usernet *un, struct usernet_conn *c, unsigned flags, uint32_t seq,
                         uint32_t len)
{
    struct endpoints e = { c->peer, c->guest, c->peer_port, c->guest_port };
    struct iovec iov[2];
    struct tx_pkt p;
    size_t opt_len;

    if (!know_mac(un, c))
        return false;
    tx_init(&p);
    if (c->ts_ok)
        put_timestamp(un, c, &p);
    /* SACK 要占的地方不定，只放在不带数据的段里，段的长度就不用跟着变 */
    if (!len)
        put_sacks(c, &p);
    if (len > c->snd_mss)
        p.gso_size = c->snd_mss;
    opt_len = p.len;
    if (len) {
        ring_iov(&c->tx, seq - c->snd_una, len, iov);
        memcpy(tx_append(&p, iov[0].iov_len), iov[0].iov_base, iov[0].iov_len);
        memcpy(tx_append(&p, iov[1].iov_len), iov[1].iov_base, iov[1].iov_len);
    }
    if (!transmit(un, &p, &e, seq, c->rcv_nxt, flags | ACK,
                  flags & RST ? 0 : c->rcv_wnd >> c->rcv_shift, opt_len))
        return false;
    c->last_ack_sent = c->rcv_nxt;
    if (!len || !c->early.n)
        c->ack_now = false;
    return true;
}

bool tcp_send_ack(struct usernet *un, struct usernet_conn *c)
{
    return send_segment(un, c, 0, c->snd_nxt, 0);
}

/* SYN-SENT 时是 SYN，SYN-RECEIVED 时是 SYN,ACK */
static bool send_syn(struct usernet *un, struct usernet_conn *c)
{
    unsigned flags = c->state == TCPS_SYN_SENT ? SYN : SYN | ACK;
    struct endpoints e = { c->peer, c->guest, c->peer_port, c->guest_port };
    bool fresh = c->snd_nxt == c->iss;
    struct tx_pkt p;

    if (!know_mac(un, c)) {
        /* 和一台连不上的主机一样，马上让外面知道，不等到超时 */
        if (un_neigh_failed(un, c->guest))
            tcp_abort(un, c, false);
        return false;
    }
    tx_init(&p);
    put_syn_options(un, c, &p);
    /* SYN 里的窗口不移位，放不下时就是 65535 */
    if (!transmit(un, &p, &e, c->iss, c->rcv_nxt, flags, c->rcv_wnd, p.len))
        return false;
    c->snd_nxt = c->iss + 1;
    c->last_ack_sent = c->rcv_nxt;
    c->rxt_now = false;
    un->counters[USERNET_TCP_RETRANSMITTED] += !fresh;
    tcp_sent(un, c, c->snd_nxt, fresh);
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

/* 一次最多交给 guest 多少数据：它肯自己分段的话，一个 IP 包放得下多少就是多少 */
static uint32_t max_len(const struct usernet *un, const struct usernet_conn *c)
{
    const unsigned tso = addr_is_v4(c->guest) ? USERNET_TSO4 : USERNET_TSO6;
    const uint32_t headers = un_ip_header_len(c->guest) + sizeof(struct tcphdr) +
                             (c->ts_ok ? TCP_TS_LEN : 0);

    if (!(un->offload & tso))
        return c->snd_mss;
    return UINT16_MAX - headers;
}

/* 现在能发的新数据有多少，0 表示不发。除了末尾剩下的，总是整数个段。room 是 cwnd 里剩下的。窗口只放得
 * 下一小段时要不要发，规则来自 RFC 9293 3.8.6.2.1，编号和那里一样。没有实现 Nagle 算法（方括号里的条
 * 件）：它为了攒成大段而等前一个段的确认，而数据是外面的程序发来的，那边的 TCP 已经替它做过这个决定，
 * 再等一次只会增加延迟 */
static uint32_t next_len(const struct usernet *un, struct usernet_conn *c, uint32_t room)
{
    uint32_t in_flight = c->snd_nxt - c->snd_una, max = max_len(un, c);
    uint32_t usable = c->snd_wnd > in_flight ? c->snd_wnd - in_flight : 0;
    uint32_t unsent = c->tx.len - in_flight;
    uint32_t n = unsent < usable ? unsent : usable;

    if (n > max)
        n = max;
    if (n > room) {
        c->limited_seq = c->snd_nxt;
        n = room - room % c->snd_mss;
    } else if (n > c->snd_mss && n != unsent) {
        n -= n % c->snd_mss;                    /* (1) 能装满一个段 */
    } else if (n < c->snd_mss && n != unsent && /* (2) 手头的不能都发完 */
               n < c->snd_wnd_max / 2 &&        /* (3) guest 的缓冲并不是本来就小 */
               !(c->probe_at_ms && c->probe_at_ms <= un->now_ms)) {     /* (4) 还可以再等等 */
        return 0;
    }
    return n;
}

/* 数据发完之后才轮到 FIN。它占一个序号，也要在窗口里 */
static bool fin_is_next(const struct usernet_conn *c, uint32_t len)
{
    uint32_t end = c->snd_nxt - c->snd_una + len;

    return c->eof && end == c->tx.len && end < c->snd_wnd;
}

/* 发送 [start, end)，两头都在已经发过的和可以发的范围里。它可以包括 FIN 的那个序号 */
static bool send_range(struct usernet *un, struct usernet_conn *c, uint32_t start, uint32_t end)
{
    uint32_t fin_seq = c->snd_una + c->tx.len, data_end = seq_min(end, fin_seq);
    /* PSH 告诉 guest 后面暂时没有了，不必再等（RFC 9293 3.9.1.2） */
    unsigned flags = data_end == fin_seq && data_end != start ? PSH : 0;

    if (seq_lt(fin_seq, end))
        flags |= FIN;
    return send_segment(un, c, flags, start, data_end - start);
}

/* 返回 false 表示网线满了 */
static bool send_new(struct usernet *un, struct usernet_conn *c, uint32_t len, bool fin)
{
    uint32_t end = c->snd_nxt + len + fin, first_end = seq_min(end, c->snd_nxt + c->snd_mss);

    if (!send_range(un, c, c->snd_nxt, end))
        return false;
    c->snd_nxt = end;
    c->sent_ms = un->now_ms;
    c->probe_at_ms = 0;
    tcp_sent(un, c, first_end, true);
    if (fin) {
        c->fin_sent = true;
        tcp_set_state(un, c, c->state == TCPS_ESTABLISHED ? TCPS_FIN_WAIT_1 : TCPS_LAST_ACK);
    }
    return true;
}

static bool retransmit(struct usernet *un, struct usernet_conn *c, const struct tcp_range *r,
                       bool rescue)
{
    if (!send_range(un, c, r->start, r->end))
        return false;
    un->counters[USERNET_TCP_RETRANSMITTED]++;
    if (rescue)
        c->rescue_rxt = c->recovery_point;
    else
        c->high_rxt = r->end;
    c->rxt_now = false;
    tcp_sent(un, c, r->end, false);
    return true;
}

/* 先补丢了的，再发新的，都没有时补可能丢了的（RFC 6675 的 NextSeg()），直到 cwnd 或者窗口用完 */
static bool send_data(struct usernet *un, struct usernet_conn *c)
{
    /* 停了很久，之前猜的 cwnd 不一定还对，也没有 ACK 来控制节奏（RFC 5681 4.1） */
    if (c->snd_una == c->snd_nxt && un->now_ms - c->sent_ms > tcp_rto(c))
        tcp_cc_restart(&c->cc);
    for (;;) {
        uint32_t pipe = tcp_pipe(c), room = c->cc.cwnd > pipe ? c->cc.cwnd - pipe : 0, len;
        bool full = room < c->snd_mss, rescue, fin;
        struct tcp_range r;

        if (tcp_next_retransmit(c, false, &r, &rescue)) {
            if (full && !c->rxt_now) {
                c->limited_seq = c->snd_nxt;
                break;
            }
            if (!retransmit(un, c, &r, rescue))
                return false;
            continue;
        }
        len = c->fin_sent ? 0 : next_len(un, c, room);
        fin = !c->fin_sent && fin_is_next(c, len);
        if (len || fin) {
            if (!send_new(un, c, len, fin))
                return false;
            continue;
        }
        if (full || !tcp_next_retransmit(c, true, &r, &rescue))
            break;
        if (!retransmit(un, c, &r, rescue))
            return false;
    }
    c->rxt_now = false;
    return true;
}

/* 有东西要发，但是窗口不让，路上又什么都没有，guest 就没有理由再发来任何消息。它打开窗口的那个 ACK
 * 要是丢了，两边就会永远等下去。所以过一阵主动问一次（RFC 9293 3.8.6.1）：发一个序号已经确认过的空段，
 * guest 不会接受它，但是必须回一个 ACK，里面有现在的窗口（3.10.7.4 第一步）。
 *
 * RFC 说的是发一个字节的新数据。那样的话窗口打开的时候，分不清这个字节收下了没有 */
static bool probe_window(struct usernet *un, struct usernet_conn *c)
{
    if (c->fin_sent || c->snd_una != c->snd_nxt || (!c->tx.len && !c->eof))
        return true;
    if (c->probe_at_ms && c->probe_at_ms <= un->now_ms) {
        if (!send_segment(un, c, 0, c->snd_una - 1, 0))
            return false;
        un->counters[USERNET_TCP_PROBE]++;
        c->backoff++;
        c->probe_at_ms = 0;
    }
    if (!c->probe_at_ms)
        c->probe_at_ms = un->now_ms + tcp_rto(c);
    return true;
}

bool tcp_output(struct usernet *un, struct usernet_conn *c)
{
    if (c->rst_now) {
        /* 连 MAC 都不知道的话，不值得为它等着 */
        c->rst_now = un_neigh_ready(un, c->guest) && !send_segment(un, c, RST, c->snd_nxt, 0);
        return !c->rst_now;
    }
    if (c->state == TCPS_CLOSED || c->state == TCPS_LISTEN)
        return true;
    if (tcp_opening(c))
        return (c->snd_nxt != c->iss && !c->rxt_now) || send_syn(un, c);
    if (c->state == TCPS_ESTABLISHED || c->state == TCPS_FIN_WAIT_1 || c->state == TCPS_FIN_WAIT_2)
        update_window(c);
    if (c->state != TCPS_TIME_WAIT && (!send_data(un, c) || !probe_window(un, c)))
        return false;
    return !c->ack_now || tcp_send_ack(un, c);
}
