/* src/usernet/tcp_input.c — 收到一个段（RFC 9293 3.10.7 SEGMENT ARRIVES）
 *
 * 这里只改连接的状态和缓冲。要发的 ACK 记在 ack_now，由 un_tcp_flush 在这一批帧都处理完之后发，
 * 于是连续到的几个段只引出一个 ACK（RFC 9293 MUST-58、MUST-59）。
 */
#include <arpa/inet.h>

#include "usernet/tcp.h"

/* 对方没有说 MSS 时只能假定这么多（RFC 9293 3.7.1） */
#define DEFAULT_MSS  536
/* 小于它的 MSS 当作它：0 会让这里永远发不出数据，几个字节的会让首部比数据还多几倍 */
#define MIN_MSS      64
/* 窗口扩大最多移这么多位（RFC 7323 2.3） */
#define MAX_WSCALE   14

/* ------------------------------------------------------------------ */
/* 首部                                                                */
/* ------------------------------------------------------------------ */

/* 不认识的选项跳过去（RFC 9293 MUST-6）。长度不对的话，后面的边界都不可信了，到此为止 */
static void parse_options(struct tcp_seg *seg, struct rx_pkt o)
{
    const uint8_t *kind, *len, *value;

    while ((kind = rx_pull(&o, 1)) && *kind != TCP_OPT_END) {
        if (*kind == TCP_OPT_NOP)
            continue;
        len = rx_pull(&o, 1);
        if (!len || *len < 2)
            return;
        value = rx_pull(&o, *len - 2u);
        if (!value)
            return;
        if (*kind == TCP_OPT_MSS && *len == 4) {
            seg->mss = (uint16_t)(value[0] << 8 | value[1]);
        } else if (*kind == TCP_OPT_WSCALE && *len == 3) {
            seg->has_wscale = true;
            seg->wscale = value[0] < MAX_WSCALE ? value[0] : MAX_WSCALE;
        }
    }
}

/* 检查首部，填好 seg。不对时丢弃并返回 NULL */
static const struct tcphdr *tcp_parse(struct usernet *un, struct rx_pkt p,
                                      const struct ipv4_info *ip, struct tcp_seg *seg)
{
    struct rx_pkt whole = p, options;
    const struct tcphdr *t = rx_pull(&p, sizeof(*t));
    size_t hdr_len = t ? t->doff * 4u : 0;

    if (hdr_len < sizeof(*t) || hdr_len > whole.len) {
        un_drop(un, TCP_BAD_HEADER, "%zu of %zu bytes", hdr_len, whole.len);
        return NULL;
    }
    if (un_sum(un_sum_pseudo(ip->src, ip->dst, IPPROTO_TCP, whole.len), whole.data, whole.len) !=
        0xffff) {
        un_drop(un, TCP_BAD_CHECKSUM, "0x%04x", ntohs(t->check));
        return NULL;
    }
    options = (struct rx_pkt){ .data = p.data, .len = hdr_len - sizeof(*t) };
    rx_pull(&p, options.len);
    *seg = (struct tcp_seg){
        .seq = ntohl(t->seq),
        .ack = ntohl(t->ack_seq),
        .wnd = ntohs(t->window),
        .syn = t->syn,
        .fin = t->fin,
        .rst = t->rst,
        .has_ack = t->ack,
        .data = p.data,
        .len = (uint32_t)p.len,
        .mss = DEFAULT_MSS,
    };
    parse_options(seg, options);
    if (seg->mss < MIN_MSS)
        seg->mss = MIN_MSS;
    return t;
}

/* SEG.LEN，SYN 和 FIN 各占一个序号 */
static uint32_t seg_len(const struct tcp_seg *seg)
{
    return seg->len + seg->syn + seg->fin;
}

/* ------------------------------------------------------------------ */
/* 没有连接的段，和还没有建立的连接                                    */
/* ------------------------------------------------------------------ */

/* 回一个 RST，序号选得让发送者能接受（RFC 9293 3.10.7.1） */
static void refuse(struct usernet *un, const struct ipv4_info *ip, const struct tcphdr *t,
                   const struct tcp_seg *seg)
{
    uint32_t ack = seg->seq + seg_len(seg);

    un_drop(un, TCP_NO_CONNECTION, "to " IPV4_FMT " port %u", IPV4_ARG(ip->dst), ntohs(t->dest));
    if (seg->rst)
        return;
    if (seg->has_ack)
        tcp_send_rst(un, ip->dst, ntohs(t->dest), ip->src, ntohs(t->source), seg->ack, NULL);
    else
        tcp_send_rst(un, ip->dst, ntohs(t->dest), ip->src, ntohs(t->source), 0, &ack);
}

/* 是不是 guest 想用同一对地址端口开始一条新连接。c 是上面已有的那一条 */
static bool replaces(const struct usernet_conn *c, const struct tcp_seg *seg)
{
    if (!seg->syn || seg->has_ack || seg->rst)
        return false;
    /* 还在等 host 时又来一个 SYN：序号相同是等不及了在重发，不同就是换了一条 */
    if (c->state == TCPS_LISTEN)
        return seg->seq != c->irs;
    /* TIME-WAIT 防的是旧连接里迟到的段被新连接收下。新的序号比旧的都大，就不会混淆（RFC 9293
     * 3.6.1 MAY-2） */
    return c->state == TCPS_TIME_WAIT && seq_lt(c->rcv_nxt, seg->seq);
}

/* ------------------------------------------------------------------ */
/* 已经有连接的段，步骤和 3.10.7.4 一一对应                            */
/* ------------------------------------------------------------------ */

/* 第一步：段里有没有落在窗口里的部分。从 rcv_nxt 开始的总是算有：窗口是 0 时里面的数据一个字节也
 * 不会收，但是 ACK 和 RST 仍然要处理 */
static bool in_window(const struct usernet_conn *c, const struct tcp_seg *seg)
{
    uint32_t last = seg->seq + seg_len(seg) - 1, end = c->rcv_nxt + c->rcv_wnd;

    if (seg->seq == c->rcv_nxt)
        return true;
    if (seq_lt(c->rcv_nxt, seg->seq) && seq_lt(seg->seq, end))
        return true;
    return seg_len(seg) && seq_le(c->rcv_nxt, last) && seq_lt(last, end);
}

/* 去掉窗口之外的部分：前面是已经收过的，后面是放不下的。去掉了后面的要回 ACK：窗口是 0 时 guest
 * 就靠这样的段来问窗口现在有多大（RFC 9293 3.8.6.1） */
static void trim(struct usernet_conn *c, struct tcp_seg *seg)
{
    uint32_t old = seq_lt(seg->seq, c->rcv_nxt) ? c->rcv_nxt - seg->seq : 0;
    uint32_t room;

    /* in_window 保证最后一个字节是新的，所以 old 最多把数据去完，留下 FIN */
    seg->seq += old;
    seg->data += old;
    seg->len -= old;
    room = c->rcv_nxt + c->rcv_wnd - seg->seq;
    if (seg->len > room) {
        seg->len = room;
        seg->fin = false;
        c->ack_now = true;
    }
}

/* 第二步。序号必须正好，否则知道这条连接存在的人猜一个落在窗口里的序号就能把它断开；不正好时回一个
 * ACK，真的已经没有这条连接的 guest 会照着它再发一个正好的（RFC 5961 第 3 节） */
static void process_rst(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg)
{
    if (seg->seq != c->rcv_nxt) {
        c->ack_now = true;
        return;
    }
    un->counters[USERNET_TCP_RST_RX]++;
    tcp_abort(un, c, false);
}

/* 第五步的前一半：确认号说得通吗 */
static bool check_ack(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg)
{
    if (c->state == TCPS_SYN_RECEIVED) {
        if (seq_lt(c->snd_una, seg->ack) && seq_le(seg->ack, c->snd_nxt))
            return true;
        un_drop(un, TCP_UNACCEPTABLE, "ack %u of the handshake", seg->ack);
        tcp_send_rst(un, c->peer, c->peer_port, c->guest, c->guest_port, seg->ack, NULL);
        return false;
    }
    /* 比 snd_una 旧一点是正常的，太旧或者确认了还没有发的，不可能来自这条连接（RFC 5961 第 5 节） */
    if (seq_le(c->snd_una - c->snd_wnd_max, seg->ack) && seq_le(seg->ack, c->snd_nxt))
        return true;
    un_drop(un, TCP_UNACCEPTABLE, "ack %u, sent %u to %u", seg->ack, c->snd_una, c->snd_nxt);
    c->ack_now = true;
    return false;
}

/* seg 确认了新的内容。返回它是不是确认了这一端的 FIN */
static bool take_ack(struct usernet_conn *c, const struct tcp_seg *seg)
{
    bool fin = c->fin_sent && seg->ack == c->snd_nxt;

    /* 只要没有确认过 FIN，它就还在 snd_una 和 snd_nxt 之间；确认过之后不会再有新的内容 */
    ring_drop(&c->tx, seg->ack - c->snd_una - fin);
    c->snd_una = seg->ack;
    return fin;
}

/* 用这个段里的窗口。次序乱了的话，旧的段里是旧的窗口，不能用它盖掉新的 */
static void take_window(struct usernet_conn *c, const struct tcp_seg *seg)
{
    if (seq_lt(seg->ack, c->snd_una) ||
        !(seq_lt(c->snd_wl1, seg->seq) ||
          (c->snd_wl1 == seg->seq && seq_le(c->snd_wl2, seg->ack))))
        return;
    c->snd_wnd = (uint32_t)seg->wnd << c->snd_shift;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = seg->ack;
    if (c->snd_wnd > c->snd_wnd_max)
        c->snd_wnd_max = c->snd_wnd;
}

/* 第五步的后一半：按确认号转移状态 */
static void process_ack(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg)
{
    bool fin_acked = false;

    if (c->state == TCPS_SYN_RECEIVED) {
        c->snd_una = seg->ack;
        c->snd_wl1 = seg->seq;
        c->snd_wl2 = seg->ack;
        un->counters[USERNET_TCP_CONNECTED]++;
        tcp_set_state(un, c, TCPS_ESTABLISHED);
    } else if (seq_lt(c->snd_una, seg->ack)) {
        fin_acked = take_ack(c, seg);
    }
    take_window(c, seg);
    if (!fin_acked)
        return;
    if (c->state == TCPS_FIN_WAIT_1)
        tcp_set_state(un, c, TCPS_FIN_WAIT_2);
    else if (c->state == TCPS_CLOSING)
        tcp_set_state(un, c, TCPS_TIME_WAIT);
    else if (c->state == TCPS_LAST_ACK)
        tcp_set_state(un, c, TCPS_CLOSED);
}

/* 第七步。URG（第六步）不用处理：紧急数据本来就在字节流里，和别的数据一起到达外面 */
static void process_text(struct usernet_conn *c, const struct tcp_seg *seg)
{
    ring_put(&c->rx, seg->data, seg->len);
    c->rcv_nxt += seg->len;
    c->rcv_wnd -= seg->len;
    c->ack_now = true;
}

/* 第八步 */
static void process_fin(struct usernet *un, struct usernet_conn *c)
{
    c->fin_received = true;
    c->rcv_nxt++;
    c->ack_now = true;
    if (c->state == TCPS_ESTABLISHED)
        tcp_set_state(un, c, TCPS_CLOSE_WAIT);
    else if (c->state == TCPS_FIN_WAIT_1)
        tcp_set_state(un, c, TCPS_CLOSING);
    else
        tcp_set_state(un, c, TCPS_TIME_WAIT);
}

static void segment_arrives(struct usernet *un, struct usernet_conn *c, struct tcp_seg seg)
{
    if (!in_window(c, &seg)) {
        un_drop(un, TCP_UNACCEPTABLE, "seq %u length %u, want %u", seg.seq, seg_len(&seg),
                c->rcv_nxt);
        if (seg.rst)
            return;
        c->ack_now = true;
        /* guest 重发 FIN，说明上一个 ACK 没有到，从头再等一次 */
        if (c->state == TCPS_TIME_WAIT && seg.fin)
            c->used_ms = un->now_ms;
        return;
    }
    if (seg.rst) {
        process_rst(un, c, &seg);
        return;
    }
    /* 第三步检查的安全选项没有人用。第四步：连接建立之后不该再有 SYN。可能是 guest 重启之后碰巧用了
     * 同一个端口，这个 ACK 会让它发来 RST，再重新连接（RFC 9293 3.5.1） */
    if (seg.syn) {
        un_drop(un, TCP_UNACCEPTABLE, "SYN in %s", tcp_state_name(c->state));
        c->ack_now = true;
        return;
    }
    if (!seg.has_ack || !check_ack(un, c, &seg))
        return;
    trim(c, &seg);
    process_ack(un, c, &seg);
    if (c->fin_received || c->state == TCPS_CLOSED)
        return;
    if ((seg.len || seg.fin) && seg.seq != c->rcv_nxt) {
        /* 前面缺了一段。不留着它，立刻回 ACK，guest 从缺的地方开始重发 */
        un_drop(un, TCP_OUT_OF_ORDER, "seq %u, want %u", seg.seq, c->rcv_nxt);
        c->ack_now = true;
        return;
    }
    if (seg.len)
        process_text(c, &seg);
    if (seg.fin)
        process_fin(un, c);
}

/* ------------------------------------------------------------------ */
/* 入口                                                                */
/* ------------------------------------------------------------------ */

static struct usernet_conn *tcp_find(struct usernet *un, const struct ipv4_info *ip,
                                     uint16_t sport, uint16_t dport)
{
    size_t i;

    for (i = 0; i < TCP_TABLE_SIZE; i++) {
        struct usernet_conn *c = un->conns[i];

        if (c && c->state != TCPS_CLOSED && c->guest == ip->src && c->guest_port == sport &&
            c->peer == ip->dst && c->peer_port == dport)
            return c;
    }
    return NULL;
}

void un_tcp_input(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip)
{
    const struct tcphdr *t;
    struct usernet_conn *c;
    struct tcp_seg seg;

    /* 连接只能在两台主机之间，回应广播会让一个段引来一群回应（RFC 9293 MUST-57） */
    if (un_is_broadcast(ip->dst)) {
        un_drop(un, TCP_BROADCAST, "from " IPV4_FMT, IPV4_ARG(ip->src));
        return;
    }
    t = tcp_parse(un, p, ip, &seg);
    if (!t)
        return;
    un->counters[USERNET_TCP_RX]++;
    c = tcp_find(un, ip, ntohs(t->source), ntohs(t->dest));
    if (!c || replaces(c, &seg)) {
        if (seg.syn && !seg.has_ack && !seg.rst)
            tcp_open(un, ip, ntohs(t->source), ntohs(t->dest), &seg, c);
        else
            refuse(un, ip, t, &seg);
        return;
    }
    c->dirty = true;
    if (c->state != TCPS_TIME_WAIT)
        c->used_ms = un->now_ms;
    if (c->state != TCPS_LISTEN)
        segment_arrives(un, c, seg);
    else if (seg.has_ack)
        refuse(un, ip, t, &seg);
}
