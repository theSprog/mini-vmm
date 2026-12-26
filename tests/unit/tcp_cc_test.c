/* tests/unit/tcp_cc_test.c — 拥塞控制算法和 RFC 5681、RFC 9438 的公式比较
 *
 * 期望值是从公式手算的，写在注释里。为了好算，一段是 1000 字节，窗口就是段数后面加三个零。
 */
#include <string.h>

#include "usernet/tcp_cc.h"
#include "harness.h"

#define S  1000u

static struct tcp_cc cc;
static uint64_t g_now;

static void init(const char *name, uint32_t cwnd_segs)
{
    const struct tcp_cc_ops *ops = tcp_cc_find(name);

    CHECK(ops != NULL, "no algorithm %s", name);
    tcp_cc_init(&cc, ops ? ops : &tcp_cc_reno, S);
    cc.cwnd = cwnd_segs * S;
    g_now = 5000000;
}

static void ack(uint32_t bytes, double rtt_ms, bool limited)
{
    struct tcp_cc_ack a = { .acked = bytes, .now_ms = g_now, .srtt_ms = rtt_ms,
                            .limited = limited };

    tcp_cc_ack(&cc, &a);
}

/* 过了 ms 毫秒，每个往返里 cwnd 用满，每段各有一个 ACK */
static void run(unsigned ms, unsigned rtt)
{
    uint64_t end = g_now + ms;

    while (g_now < end) {
        uint32_t n = cc.cwnd / S;

        g_now += rtt;
        while (n--)
            ack(S, rtt, true);
    }
}

static void check_segs(double want, double tolerance, const char *what)
{
    double got = (double)cc.cwnd / S;

    CHECK(got >= want - tolerance && got <= want + tolerance, "%s: %.2f segments, want %.2f",
          what, got, want);
}

static void case_common(void)
{
    static const struct {
        uint32_t mss, cwnd;
    } initial[] = {     /* RFC 5681 3.1 */
        { 4000, 8000 }, { 2191, 4382 }, { 2190, 6570 }, { 1096, 3288 }, { 1095, 4380 }, { 536, 2144 },
    };
    size_t i;

    T_CASE("congestion: initial window");
    for (i = 0; i < sizeof(initial) / sizeof(initial[0]); i++) {
        tcp_cc_init(&cc, &tcp_cc_reno, initial[i].mss);
        CHECK_U64(cc.cwnd, initial[i].cwnd, "MSS %u", initial[i].mss);
    }
    CHECK(!tcp_cc_find("vegas") && !tcp_cc_find(""), "an algorithm that does not exist");

    T_CASE("congestion: slow start doubles every round trip");
    init("reno", 4);
    run(100, 100);
    CHECK_U64(cc.cwnd, 8 * S, "after one round trip");
    ack(5 * S, 100, true);
    CHECK_U64(cc.cwnd, 9 * S, "one ACK adds one segment at most");
    ack(100, 100, true);
    CHECK_U64(cc.cwnd, 9 * S + 100, "or what it acknowledged");
    ack(S, 100, false);
    CHECK_U64(cc.cwnd, 9 * S + 100, "a window that was not used does not grow");

    T_CASE("congestion: an idle connection starts again");
    init("reno", 50);
    cc.ssthresh = 30 * S;
    tcp_cc_restart(&cc);
    CHECK_U64(cc.cwnd, 4 * S, "window");
    CHECK_U64(cc.ssthresh, 30 * S, "threshold is kept");
    cc.cwnd = 2 * S;
    tcp_cc_restart(&cc);
    CHECK_U64(cc.cwnd, 2 * S, "never larger than before");
}

static void case_reno(void)
{
    T_CASE("congestion: Reno");
    init("reno", 18);
    tcp_cc_lost(&cc);
    CHECK_U64(cc.ssthresh, 9 * S, "half of the window");
    CHECK_U64(cc.cwnd, 9 * S, "window");
    run(100, 100);
    CHECK_U64(cc.cwnd, 10 * S, "one segment more after a round trip");
    run(500, 100);
    CHECK_U64(cc.cwnd, 15 * S, "after five more");
    ack(15 * S, 100, false);
    CHECK_U64(cc.cwnd, 15 * S, "not used, not enlarged");
    tcp_cc_timeout(&cc, false);
    CHECK_U64(cc.cwnd, S, "one segment after a timeout");
    CHECK_U64(cc.ssthresh, 7500, "threshold");
    tcp_cc_timeout(&cc, true);
    CHECK_U64(cc.ssthresh, 7500, "the same data timed out again");
    run(300, 100);
    CHECK_U64(cc.cwnd, 8 * S, "1, 2, 4 and then past the threshold");
    cc.cwnd = 3 * S;
    tcp_cc_lost(&cc);
    CHECK_U64(cc.cwnd, 2 * S, "never below two segments");
}

static void case_cubic(void)
{
    T_CASE("congestion: CUBIC returns to the last window along the curve");
    /* W_max = 100，丢包后 70，K = cbrt(30 / 0.4) = 4.217 秒 */
    init("cubic", 100);
    tcp_cc_lost(&cc);
    CHECK_U64(cc.cwnd, 70 * S, "0.7 of the window");
    run(2100, 100);     /* 100 - 0.4 * 2.117^3 = 96.2 */
    check_segs(96.2, 0.7, "half way");
    run(2100, 100);
    check_segs(100, 0.5, "plateau");
    run(4200, 100);     /* 100 + 0.4 * 4.183^3 = 129.3 */
    check_segs(129.3, 2, "beyond it");

    T_CASE("congestion: CUBIC is not slower than Reno");
    /* 往返 10 毫秒，窗口 10：曲线一秒才走零点几段。Reno 的那条：从 7 起每个往返加
     * 3 * 0.3 / 1.7 = 0.529 段，5.7 个往返之后回到 10，再每个往返加 1 */
    init("cubic", 10);
    tcp_cc_lost(&cc);
    run(50, 10);
    check_segs(9.6, 0.5, "five round trips");
    run(150, 10);
    /* 每个往返只确认了整数个段，所以比上面算的略少 */
    check_segs(24.3, 1.5, "twenty round trips");

    T_CASE("congestion: CUBIC grows by at most half in a round trip");
    /* W_max = 10，丢包后 7，K = 1.957 秒。第一个往返时 t = 0，走 Reno 那条，加 0.5 段；第二个往返
     * 时 t = 5 秒，再过一个往返曲线在 0.4 * 8.04^3 + 10 = 218，限制在 7.5 的一半：3.5 段左右 */
    init("cubic", 10);
    tcp_cc_lost(&cc);
    run(10000, 5000);
    check_segs(11, 0.7, "a very long round trip");

    T_CASE("congestion: CUBIC gives way to a new connection");
    /* 没有回到 100 就又丢了：W_max = 70 * 0.85 = 59.5。K = cbrt((59.5 - 49) / 0.4) = 2.97 秒 */
    init("cubic", 100);
    tcp_cc_lost(&cc);
    tcp_cc_lost(&cc);
    CHECK_U64(cc.cwnd, 49 * S, "window");
    run(3000, 100);
    CHECK(cc.cwnd < 66 * S, "window %u after 3 seconds", cc.cwnd);

    T_CASE("congestion: CUBIC forgets the curve after a timeout");
    init("cubic", 100);
    tcp_cc_timeout(&cc, false);
    CHECK_U64(cc.cwnd, S, "window");
    CHECK_U64(cc.ssthresh, 70 * S, "threshold");
    run(700, 100);      /* 慢启动 1、2、4、……、64、70 多 */
    CHECK(cc.cwnd >= 70 * S && cc.cwnd <= 72 * S, "slow start ended at %u", cc.cwnd);
    run(1000, 100);
    /* 以 70 为起点，平坦的一段在开头：1 秒的曲线只加 0.4 段，Reno 那条是 10 * 0.529 = 5.3 */
    check_segs(76, 2, "a second later");

    T_CASE("congestion: time without data does not count for CUBIC");
    init("cubic", 100);
    tcp_cc_lost(&cc);
    run(4200, 100);
    g_now += 20000;     /* 20 秒之后曲线本来在 100 + 0.4 * 20^3 */
    ack(S, 100, false);
    run(100, 100);
    check_segs(100, 1.5, "after 20 idle seconds");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_common();
    case_reno();
    case_cubic();
    return T_SUMMARY();
}
