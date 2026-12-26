/* src/usernet/tcp_cc.c — 各种拥塞控制算法共有的部分，和 Reno，见 usernet/tcp_cc.h */
#include <stddef.h>
#include <string.h>

#include "usernet/tcp_cc.h"

static const struct tcp_cc_ops *const algorithms[] = { &tcp_cc_cubic, &tcp_cc_reno };

const struct tcp_cc_ops *tcp_cc_find(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(algorithms) / sizeof(algorithms[0]); i++)
        if (!strcmp(algorithms[i]->name, name))
            return algorithms[i];
    return NULL;
}

static uint32_t min_u32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

/* RFC 5681 3.1 给出的上限 */
static uint32_t initial_window(uint32_t mss)
{
    return mss > 2190 ? 2 * mss : mss > 1095 ? 3 * mss : 4 * mss;
}

void tcp_cc_init(struct tcp_cc *cc, const struct tcp_cc_ops *ops, uint32_t mss)
{
    /* ssthresh 一开始是无穷大：路有多宽由第一次丢包来说，不由这里猜 */
    *cc = (struct tcp_cc){
        .ops = ops, .mss = mss, .cwnd = initial_window(mss), .ssthresh = UINT32_MAX,
    };
}

void tcp_cc_ack(struct tcp_cc *cc, const struct tcp_cc_ack *a)
{
    /* 慢启动。按确认的字节数加，但是一个 ACK 最多加一个段：对方把一个段分成很多次确认，得不到好处；
     * 一个 ACK 确认了很多，也不会一次放出一大批（RFC 5681 3.1 的式 2） */
    if (cc->cwnd < cc->ssthresh) {
        if (a->limited)
            cc->cwnd += min_u32(a->acked, cc->mss);
        return;
    }
    cc->ops->avoid(cc, a);
}

static void set_ssthresh(struct tcp_cc *cc, bool timeout)
{
    uint32_t t = cc->ops->lost(cc, timeout);

    cc->ssthresh = t > 2 * cc->mss ? t : 2 * cc->mss;
}

void tcp_cc_lost(struct tcp_cc *cc)
{
    set_ssthresh(cc, false);
    cc->cwnd = cc->ssthresh;
}

void tcp_cc_timeout(struct tcp_cc *cc, bool again)
{
    if (!again)
        set_ssthresh(cc, true);
    cc->cwnd = cc->mss;
}

void tcp_cc_restart(struct tcp_cc *cc)
{
    cc->cwnd = min_u32(cc->cwnd, initial_window(cc->mss));
}

/* ------------------------------------------------------------------ */
/* Reno（RFC 5681）：每个往返加一个段，丢包时减半                      */
/* ------------------------------------------------------------------ */

static void reno_avoid(struct tcp_cc *cc, const struct tcp_cc_ack *a)
{
    if (!a->limited)
        return;
    /* 确认的字节攒够一个 cwnd，就是过了一个往返 */
    cc->reno.acked += a->acked;
    if (cc->reno.acked >= cc->cwnd) {
        cc->reno.acked -= cc->cwnd;
        cc->cwnd += cc->mss;
    }
}

static uint32_t reno_lost(struct tcp_cc *cc, bool timeout)
{
    (void)timeout;
    cc->reno.acked = 0;
    return cc->cwnd / 2;
}

const struct tcp_cc_ops tcp_cc_reno = {
    .name = "reno", .avoid = reno_avoid, .lost = reno_lost,
};
