/* src/usernet/tcp_cubic.c — CUBIC（RFC 9438），变量名和那里相同
 *
 * Reno 每个往返加一个段，往返时间长、带宽大的路要几百个往返才能爬回丢包之前的窗口。CUBIC 把窗口写成
 * 离上次丢包的时间的三次函数，和往返时间无关：
 *
 *   W_cubic(t) = C * (t - K)^3 + W_max
 *
 *          │                                  ╱   convex：过了 W_max 还没有丢包，说明路变宽了，
 *    W_max ┤             ________────────────     越来越快地试探
 *          │         ──                        平坦的一段：上次就是在这附近丢的，小心地经过
 *          │      ╱   concave：很快回到上次的地方附近
 *          └──────────────────────┬──────────→ t
 *           丢包                  K
 */
#include <math.h>
#include <stddef.h>

#include "usernet/tcp_cc.h"

#define BETA   0.7              /* 4.6：丢包之后留下这么多 */
#define C      0.4              /* 5.1 */
#define ALPHA  (3 * (1 - BETA) / (1 + BETA))    /* 4.3：平均起来和 Reno 一样快时，每个往返加多少段 */

static double segments(const struct tcp_cc *cc, uint32_t bytes)
{
    return (double)bytes / cc->mss;
}

/* 拥塞避免阶段的第一个 ACK */
static void begin_epoch(struct tcp_cc *cc, uint64_t now_ms)
{
    double cwnd = segments(cc, cc->cwnd);

    cc->cubic.in_epoch = true;
    cc->cubic.epoch_ms = cc->cubic.last_ms = now_ms;
    cc->cubic.cwnd = cc->cubic.w_est = cwnd;
    /* 没有“上次丢包时的窗口”可以回去：以现在的为起点（4.8、4.10） */
    if (cc->cubic.w_max < cwnd)
        cc->cubic.w_max = cwnd;
    cc->cubic.k = cbrt((cc->cubic.w_max - cwnd) / C);
}

static double w_cubic(const struct tcp_cc *cc, double t)
{
    double d = t - cc->cubic.k;

    return C * d * d * d + cc->cubic.w_max;
}

static void cubic_avoid(struct tcp_cc *cc, const struct tcp_cc_ack *a)
{
    double t, target, cwnd, alpha;

    if (!cc->cubic.in_epoch)
        begin_epoch(cc, a->now_ms);
    /* cwnd 没有用满的时间不算在 t 里，否则闲了一阵之后 W_cubic 已经大得没有根据（4.2） */
    if (!a->limited)
        cc->cubic.epoch_ms += a->now_ms - cc->cubic.last_ms;
    cc->cubic.last_ms = a->now_ms;
    if (!a->limited)
        return;

    t = (double)(a->now_ms - cc->cubic.epoch_ms) / 1000;
    cwnd = cc->cubic.cwnd;
    alpha = cc->cubic.w_est >= cc->cubic.cwnd_prior ? 1 : ALPHA;
    cc->cubic.w_est += alpha * segments(cc, a->acked) / cwnd;
    if (w_cubic(cc, t) < cc->cubic.w_est) {
        cwnd = fmax(cwnd, cc->cubic.w_est);     /* 4.3：至少和 Reno 一样快 */
    } else {
        target = fmin(fmax(w_cubic(cc, t + a->srtt_ms / 1000), cwnd), 1.5 * cwnd);
        cwnd += (target - cwnd) / cwnd;         /* 4.4、4.5 */
    }
    cc->cubic.cwnd = cwnd;
    cc->cwnd = (uint32_t)(cwnd * cc->mss);
}

static uint32_t cubic_lost(struct tcp_cc *cc, bool timeout)
{
    double cwnd = segments(cc, cc->cwnd);

    /* 4.7：还没有回到上次的窗口就又丢了，说明有别的连接加入，多让出一些 */
    cc->cubic.w_max = cwnd < cc->cubic.w_max ? cwnd * (1 + BETA) / 2 : cwnd;
    /* 4.8：超时说明路的情况已经变了，不再拿以前的窗口作参照 */
    if (timeout)
        cc->cubic.w_max = 0;
    cc->cubic.cwnd_prior = cwnd;
    cc->cubic.in_epoch = false;
    return (uint32_t)(cc->cwnd * BETA);
}

const struct tcp_cc_ops tcp_cc_cubic = {
    .name = "cubic", .avoid = cubic_avoid, .lost = cubic_lost,
};
