/* src/usernet/tcp_recovery.c — 发出去的段丢了没有，丢了重传哪一段
 *
 * 没有人会通知“这一段丢了”，只能从两件事推测：
 *   - 后面的都到了，中间的却没有。guest 每收到一段就回一个 ACK，里面的 SACK 选项说明它有了哪几段，
 *     缺口后面到了三段还没有补上，就当作丢了，马上重传（快速重传，RFC 6675）；
 *   - 什么消息也没有。等得比平常的往返时间长出一截，就当作路上的全丢了（超时重传，RFC 6298）。
 * 前一种说明路还通着，发送减慢一些继续；后一种说明对路一无所知，从一个段重新开始。
 *
 *            三个重复的 ACK                确认到 recovery_point
 *   OPEN ─────────────────────→ RECOVERY ─────────────────────────→ OPEN
 *     │                            │                                  ↑
 *     └──────── 超时 ──────────────┴──────→ LOSS ─── 同上 ────────────┘
 *
 * 要重传的不另外排队：snd_una 到 snd_nxt 之间没有被 SACK 的就是缺口，tcp_next_retransmit 每次从里面
 * 找出下一段。
 */
#include "usernet/tcp.h"

/* 还没有量过往返时间的时候（RFC 6298 2.1），和 SYN 重传过、开始传数据的时候（5.7） */
#define RTO_INITIAL_MS      1000
#define RTO_SYN_LOST_MS     3000
/* RFC 6298 2.4 建议至少 1 秒，理由是当年的时钟很粗，也怕误判。这里取 Linux 用的 200 毫秒：最末尾的
 * 段丢了只能等超时，等 1 秒太久；而 guest 推迟确认最多也是 200 毫秒，更短的话会误判 */
#define RTO_MIN_MS          200
#define RTO_MAX_MS          60000
/* guest 一直不回应，多久之后放弃。RFC 9293 3.8.3 要求至少 100 秒。取和 Linux 重传 15 次差不多的时间：
 * 虚拟机可能被暂停在调试器里，恢复之后连接应该还在 */
#define GIVE_UP_MS          (15ull * 60 * 1000)

/* 缺口后面到了这么多段才算丢了，而不是次序乱了（RFC 5681 3.2） */
#define DUP_THRESH          3

static void sample(struct usernet *un, const struct usernet_conn *c, const char *event)
{
    struct usernet_tcp_sample s = {
        .event = event, .now_ms = un->now_ms, .guest_port = c->guest_port, .peer = c->peer,
        .peer_port = c->peer_port, .acked = c->snd_una - c->iss, .cwnd = c->cc.cwnd,
        .ssthresh = c->cc.ssthresh, .pipe = tcp_pipe(c), .snd_wnd = c->snd_wnd,
        .srtt_ms = c->srtt, .rto_ms = (unsigned)tcp_rto(c),
    };

    if (un->ops->tcp_sample)
        un->ops->tcp_sample(un->opaque, &s);
}

/* ------------------------------------------------------------------ */
/* 往返时间（RFC 6298 第 2、3 节）                                     */
/* ------------------------------------------------------------------ */

uint64_t tcp_rto(const struct usernet_conn *c)
{
    double rto = c->syn_lost && !tcp_opening(c) ? RTO_SYN_LOST_MS : RTO_INITIAL_MS;
    unsigned i;

    /* 时钟的精度是 1 毫秒，往返时间一点不变的时候也留出这么多 */
    if (c->rtt_valid)
        rto = c->srtt + (4 * c->rttvar > 1 ? 4 * c->rttvar : 1);
    if (rto < RTO_MIN_MS)
        rto = RTO_MIN_MS;
    for (i = 0; i < c->backoff && rto < RTO_MAX_MS; i++)
        rto *= 2;
    return (uint64_t)(rto < RTO_MAX_MS ? rto : RTO_MAX_MS);
}

static void take_rtt(struct usernet_conn *c, double r)
{
    double diff = c->srtt > r ? c->srtt - r : r - c->srtt;

    if (!c->rtt_valid) {
        c->srtt = r;
        c->rttvar = r / 2;
        c->rtt_valid = true;
        return;
    }
    c->rttvar = c->rttvar * 3 / 4 + diff / 4;
    c->srtt = c->srtt * 7 / 8 + r / 8;
}

/* rtt_seq 被确认了吗 */
static void measure_rtt(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg)
{
    if (!c->rtt_timing || seq_lt(c->snd_una, c->rtt_seq))
        return;
    c->rtt_timing = false;
    /* guest 把段里的时间戳原样带回来，所以重传过的也知道回应的是哪一次 */
    take_rtt(c, c->ts_ok ? (uint32_t)un->now_ms - seg->ts_ecr
                         : (double)(un->now_ms - c->rtt_start_ms));
}

void tcp_sent(struct usernet *un, struct usernet_conn *c, uint32_t end, bool fresh)
{
    if (!c->rto_at_ms)
        c->rto_at_ms = un->now_ms + tcp_rto(c);
    if (fresh && !c->rtt_timing) {
        c->rtt_timing = true;
        c->rtt_seq = end;
        c->rtt_start_ms = un->now_ms;
    }
    /* 没有时间戳时，重传之后的确认分不清是哪一次引来的，不能用来量（Karn 算法，RFC 6298 第 3 节） */
    if (!fresh && !c->ts_ok)
        c->rtt_timing = false;
}

/* ------------------------------------------------------------------ */
/* 哪些丢了，还有多少在路上（RFC 6675 第 4 节）                        */
/* ------------------------------------------------------------------ */

/* 从 SACK 看，seq 是不是丢了。后面到了几段按段数算，也按字节数算，因为一段 SACK 可能包含好几个段 */
static bool passed_over(const struct usernet_conn *c, uint32_t seq)
{
    uint32_t bytes;

    return tcp_ranges_above(&c->sacked, seq, &bytes) >= DUP_THRESH ||
           bytes > (DUP_THRESH - 1) * c->snd_mss;
}

/* RFC 6675 的 IsLost()，加上 lost_below：guest 不支持 SACK 或者超时的时候，由它说明 */
static bool is_lost(const struct usernet_conn *c, uint32_t seq)
{
    return (c->phase != TCPP_OPEN && seq_lt(seq, c->lost_below)) || passed_over(c, seq);
}

/* RFC 6675 的 SetPipe()。一个缺口里的序号后面到了的都一样多，所以丢没丢只要看它的第一个 */
uint32_t tcp_pipe(const struct usernet_conn *c)
{
    uint32_t pipe = 0, left = c->dup_acks * c->snd_mss, s, e, from;

    for (s = tcp_ranges_skip(&c->sacked, c->snd_una); seq_lt(s, c->snd_nxt);
         s = tcp_ranges_skip(&c->sacked, e)) {
        e = tcp_ranges_next(&c->sacked, s, c->snd_nxt);
        if (seq_lt(s, c->high_rxt))
            pipe += seq_min(e, c->high_rxt) - s;
        from = c->phase == TCPP_OPEN ? s : seq_max(s, c->lost_below);
        if (seq_lt(from, e) && !passed_over(c, s))
            pipe += e - from;
    }
    /* 不知道是哪几段到了，但是每个重复的 ACK 都是一个到了的段引来的 */
    if (!c->sack_ok)
        pipe -= left < pipe ? left : pipe;
    return pipe;
}

/* 从高处数第一个没有被 SACK 的序号所在的段 */
static struct tcp_range last_gap(const struct usernet_conn *c)
{
    struct tcp_range gap = { c->snd_una, c->snd_una };
    uint32_t s, e;

    for (s = tcp_ranges_skip(&c->sacked, c->snd_una); seq_lt(s, c->snd_nxt);
         s = tcp_ranges_skip(&c->sacked, e)) {
        e = tcp_ranges_next(&c->sacked, s, c->snd_nxt);
        gap = (struct tcp_range){ e - s > c->snd_mss ? e - c->snd_mss : s, e };
    }
    return gap;
}

bool tcp_next_retransmit(const struct usernet_conn *c, bool guess, struct tcp_range *r,
                         bool *rescue)
{
    uint32_t s = tcp_ranges_skip(&c->sacked, seq_max(c->snd_una, c->high_rxt)), end, bytes;

    *rescue = false;
    if (c->phase == TCPP_OPEN)
        return false;
    /* 括号里是 RFC 6675 的 NextSeg() 里的编号。(2) 是发新的数据，由调用者在两次调用之间做 */
    if (seq_lt(s, c->snd_nxt) &&
        (guess ? c->phase == TCPP_RECOVERY && tcp_ranges_above(&c->sacked, s, &bytes) /* (3) */
               : is_lost(c, s))) {                                                    /* (1) */
        end = tcp_ranges_next(&c->sacked, s, c->snd_nxt);
        *r = (struct tcp_range){ s, seq_min(end, s + c->snd_mss) };
        return true;
    }
    /* (4) 最末尾的段丢了，后面不会再有东西到达来说明这一点。每一轮给它一次机会，免得等到超时 */
    if (guess && c->sack_ok && c->phase == TCPP_RECOVERY && seq_lt(c->rescue_rxt, c->snd_una)) {
        *r = last_gap(c);
        *rescue = true;
        return r->start != r->end;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 确认                                                                */
/* ------------------------------------------------------------------ */

/* 记下 guest 说已经收到的。返回里面有没有新的消息，这是 RFC 6675 对重复 ACK 的定义 */
static bool take_sacks(struct usernet_conn *c, const struct tcp_seg *seg)
{
    bool news = false;
    unsigned i;

    for (i = 0; c->sack_ok && i < seg->nr_sacks; i++) {
        const struct tcp_range *b = &seg->sacks[i];

        /* 旧的 ACK 里的可能已经确认过；没有发过的不可能收到 */
        if (seq_le(b->end, b->start) || seq_lt(b->start, c->snd_una) ||
            seq_lt(c->snd_nxt, b->end) || tcp_ranges_cover(&c->sacked, b->start, b->end))
            continue;
        news |= tcp_ranges_add(&c->sacked, b->start, b->end);
    }
    return news;
}

static uint32_t first_segment_end(const struct usernet_conn *c)
{
    return seq_min(c->snd_una + c->snd_mss, c->snd_nxt);
}

/* RFC 6675 第 5 节 (4)，没有 SACK 时是 RFC 5681 3.2 的第 2、3 步 */
static void enter_recovery(struct usernet *un, struct usernet_conn *c)
{
    un->counters[USERNET_TCP_RECOVERY]++;
    tcp_cc_lost(&c->cc);
    c->phase = TCPP_RECOVERY;
    c->recovery_point = c->snd_nxt;
    c->lost_below = c->rescue_rxt = first_segment_end(c);
    c->high_rxt = c->snd_una;
    c->rxt_now = true;
    sample(un, c, "recovery");
}

static void grow(struct usernet *un, struct usernet_conn *c, uint32_t acked)
{
    struct tcp_cc_ack a = {
        .acked = acked, .now_ms = un->now_ms, .srtt_ms = c->srtt,
        .limited = seq_le(c->snd_una, c->limited_seq),
    };

    tcp_cc_ack(&c->cc, &a);
}

/* 没有 SACK 的 guest。确认向前走了，但是没有到 recovery_point，说明停下来的地方也丢了（RFC 5681 4.3
 * 说的部分确认） */
static void partial_ack(struct usernet_conn *c, uint32_t acked)
{
    unsigned segs = (acked + c->snd_mss - 1) / c->snd_mss;

    /* 确认里的第一段是重传的，其余的是当初引来重复 ACK 的那些 */
    c->dup_acks -= segs - 1 < c->dup_acks ? segs - 1 : c->dup_acks;
    c->lost_below = first_segment_end(c);
    c->rxt_now = true;
}

static void phase_open(struct usernet *un, struct usernet_conn *c, uint32_t acked, bool dup)
{
    if (acked)
        c->dup_acks = 0;
    if (dup) {
        c->dup_acks++;
        if (c->dup_acks >= DUP_THRESH || passed_over(c, c->snd_una)) {
            enter_recovery(un, c);
            return;
        }
    }
    if (acked)
        grow(un, c, acked);
}

/* 一轮恢复还没有结束时来了一个 ACK */
static void phase_repair(struct usernet *un, struct usernet_conn *c, uint32_t acked, bool dup)
{
    bool slow_start = c->phase == TCPP_LOSS;

    if (acked && seq_le(c->recovery_point, c->snd_una)) {
        c->phase = TCPP_OPEN;
        c->dup_acks = 0;
    } else if (c->phase == TCPP_RECOVERY && !c->sack_ok) {
        c->dup_acks += dup;
        if (acked)
            partial_ack(c, acked);
    }
    /* 超时之后从一个段重新慢启动。快速恢复时已经减到位，不再变 */
    if (acked && slow_start)
        grow(un, c, acked);
}

void tcp_acked(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg,
               uint32_t acked, bool same_window)
{
    bool news = take_sacks(c, seg);
    bool dup = c->sack_ok ? news : !acked && same_window && !seg->len && !seg->fin &&
                                       c->snd_una != c->snd_nxt;

    c->silent_since_ms = 0;
    if (acked) {
        measure_rtt(un, c, seg);
        c->backoff = 0;
        c->rto_at_ms = c->snd_una == c->snd_nxt ? 0 : un->now_ms + tcp_rto(c);
        tcp_ranges_drop_below(&c->sacked, c->snd_una);
        c->high_rxt = seq_max(c->high_rxt, c->snd_una);
    }
    if (c->phase == TCPP_OPEN)
        phase_open(un, c, acked, dup);
    else
        phase_repair(un, c, acked, dup);
    if (acked) {
        /* 不让它落后太多，否则序号绕过一圈之后又显得在前面 */
        c->limited_seq = seq_max(c->limited_seq, c->snd_una - acked);
        sample(un, c, "ack");
    }
}

void tcp_recovery_start(struct usernet *un, struct usernet_conn *c, const struct tcp_seg *seg)
{
    /* SYN 发出去的时候还不知道有没有时间戳，没有的话重传过就不能量 */
    if (c->syn_lost && !c->ts_ok)
        c->rtt_timing = false;
    measure_rtt(un, c, seg);
    c->silent_since_ms = 0;
    c->high_rxt = c->limited_seq = c->snd_una;
    c->rto_at_ms = 0;
    c->backoff = 0;
    c->sent_ms = un->now_ms;
    c->rxt_now = false;
    tcp_cc_init(&c->cc, un->cc, c->snd_mss);
    /* SYN 都丢了，不能一下子放出几个段（RFC 5681 3.1） */
    if (c->syn_lost)
        c->cc.cwnd = c->snd_mss;
}

/* ------------------------------------------------------------------ */
/* 超时（RFC 6298 第 5 节、RFC 6675 5.1）                              */
/* ------------------------------------------------------------------ */

bool tcp_give_up(struct usernet *un, struct usernet_conn *c)
{
    if (!c->silent_since_ms)
        c->silent_since_ms = un->now_ms;
    if (un->now_ms - c->silent_since_ms < GIVE_UP_MS)
        return false;
    un->counters[USERNET_TCP_EXPIRED]++;
    tcp_abort(un, c, true);
    return true;
}

void tcp_timeout(struct usernet *un, struct usernet_conn *c)
{
    un->counters[USERNET_TCP_RTO]++;
    if (tcp_give_up(un, c))
        return;
    if (tcp_opening(c)) {
        c->syn_lost = true;
    } else {
        tcp_cc_timeout(&c->cc, c->phase == TCPP_LOSS && c->timeout_una == c->snd_una);
        c->phase = TCPP_LOSS;
        c->timeout_una = c->high_rxt = c->snd_una;
        c->recovery_point = c->lost_below = c->snd_nxt;
        c->dup_acks = 0;
        /* guest 可能反悔了，扔掉了 SACK 过的数据。从头重传，它这时报告的 SACK 会指出哪些不用传 */
        c->sacked.n = 0;
    }
    c->backoff++;
    c->rto_at_ms = un->now_ms + tcp_rto(c);
    c->rxt_now = c->dirty = true;
    sample(un, c, "timeout");
}
