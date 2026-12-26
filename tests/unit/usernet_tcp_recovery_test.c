/* tests/unit/usernet_tcp_recovery_test.c — 每一种补救各自在什么时候、发什么
 *
 * 期望值都由 RFC 里的公式手算出来，写成字面的数。拥塞控制用 Reno，它的窗口容易算；段长 1460，写成 S。
 */
#include "usernet_tcp_harness.h"

#define S  1460u

static uint8_t g_content[40 * 1460];

/* ------------------------------------------------------------------ */
/* 起点和 guest 说的话                                                 */
/* ------------------------------------------------------------------ */

static const uint8_t sack_opt[] = { 2, 4, 5, 0xb4, 1, 1, 4, 2, 1, 3, 3, 7 };

/* 握手花了 rtt 毫秒，这就是第一次量到的往返时间 */
static void open_rtt(const uint8_t *opt, size_t len, unsigned rtt)
{
    size_t i;

    for (i = 0; i < sizeof(g_content); i++)
        g_content[i] = (uint8_t)(i * 7 + i / 251);
    start(false);
    CHECK(usernet_set_congestion(g_un, "reno"), "no Reno");
    say_syn(opt, len, 64240);
    connected(0);
    later(rtt);
    say(ACK, 1, 1);
}

/* g_f 里的段交给协议栈，它要等一批都到了才发送 */
static void frame_of_a_batch(void)
{
    uint8_t mem[256 + USERNET_FRAME_ALIGN];

    memcpy(mem + USERNET_FRAME_ALIGN, g_f, g_len);
    usernet_input(g_un, mem + USERNET_FRAME_ALIGN, g_len, &g_nothing_to_do);
}

/* 选项里带 n 段 SACK，每段两个数，从起点算起 */
static void say_sack(uint32_t ack, unsigned n, const uint32_t (*b)[2])
{
    uint8_t opt[40] = { 1, 1, 5, (uint8_t)(2 + 8 * n) };
    unsigned i, k;

    for (i = 0; i < 2 * n; i++)
        for (k = 0; k < 4; k++)
            opt[4 + 4 * i + k] = (uint8_t)((g_iss + b[i / 2][i % 2]) >> (24 - 8 * k));
    g_opt = opt;
    g_opt_len = 4 + 8 * n;
    say(ACK, 1, ack);
    g_opt_len = 0;
}

#define SACK(ack, ...)                                                          \
    do {                                                                        \
        static const uint32_t b_[][2] = { __VA_ARGS__ };                        \
        say_sack(ack, sizeof(b_) / sizeof(b_[0]), b_);                          \
    } while (0)

/* 上一次输入恰好引出这些段，依次从这些序号开始，都是满的 */
static void expect_segs(unsigned n, const uint32_t *seqs, const char *what)
{
    unsigned i;

    CHECK_U64(g_nr_out, n, "%s: segments", what);
    for (i = 0; i < n && i < g_nr_out; i++) {
        struct seg s = out_seg(i, what);

        CHECK_U64(s.seq, seqs[i], "%s: segment %u", what, i);
        CHECK_U64(s.len, S, "%s: length of segment %u", what, i);
        CHECK(!memcmp(s.data, g_content + s.seq - 1, s.len), "%s: content of segment %u", what, i);
    }
}

#define EXPECT_SEGS(what, ...)                                                  \
    do {                                                                        \
        static const uint32_t s_[] = { __VA_ARGS__ };                           \
        expect_segs(sizeof(s_) / sizeof(s_[0]), s_, what);                      \
    } while (0)

/* 恰好 ms 毫秒之后重传，早 1 毫秒都没有动静。不满的一段总是最后一段，带着 PSH */
static void expect_resent_after(uint64_t ms, uint32_t seq, size_t len, const char *what)
{
    later(ms - 1);
    expect_silence(what);
    later(1);
    expect_seg(ACK | (len % S ? PSH : 0), seq, 1, len, what);
}

/* 有 10 段在路上，后面还有很多可发 */
static void ten_in_flight(size_t total)
{
    conn()->cc.cwnd = 10 * S;
    host_sends(g_content, total);
    CHECK_U64(g_nr_out, 10, "segments in flight");
}

/* ------------------------------------------------------------------ */
/* 重传定时器（RFC 6298）                                              */
/* ------------------------------------------------------------------ */

static void case_timer(void)
{
    T_CASE("tcp: the retransmission timer follows the round trip time and backs off");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    /* srtt 100，rttvar 50，RTO = 100 + 4 * 50 */
    host_sends(g_content, 1000);
    expect_seg(ACK | PSH, 1, 1, 1000, "first time");
    CHECK_U64(usernet_deadline(g_un), g_now + 300, "deadline");
    expect_resent_after(300, 1, 1000, "RTO");
    expect_resent_after(600, 1, 1000, "RTO doubled");
    expect_resent_after(1200, 1, 1000, "RTO doubled twice");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RTO), 3, "timeouts");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RETRANSMITTED), 3, "retransmitted");

    /* 不知道确认的是哪一次，不能用来量；但是定时器不再加倍（Karn，5.7） */
    later(50);
    say(ACK, 1, 1001);
    expect_silence("acknowledged");
    CHECK_U64(usernet_deadline(g_un) > g_now + 60000, true, "timer stopped");
    host_sends(g_content + 1000, 500);
    CHECK_U64(tcp_rto(conn()), 300, "RTO after an ambiguous sample");
    /* 量到 180：rttvar = 3/4 * 50 + 1/4 * 80 = 57.5，srtt = 7/8 * 100 + 180/8 = 110，RTO = 340 */
    later(180);
    say(ACK, 1, 1501);
    host_sends(g_content + 1500, 500);
    expect_resent_after(340, 1501, 500, "RTO after the second sample");

    T_CASE("tcp: the timer starts again when something is acknowledged");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    host_sends(g_content, S + 100);
    later(200);
    say(ACK, 1, 1 + S);
    /* 又量到 200：rttvar = 37.5 + 25，srtt = 112.5，RTO = 362.5 */
    expect_resent_after(362, 1 + S, 100, "second segment");

    T_CASE("tcp: sending more does not put the timer off");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    host_sends(g_content, S);
    later(100);
    host_sends(g_content + S, S);
    expect_resent_after(200, 1, S, "300 ms after the first segment");

    T_CASE("tcp: the timer is never shorter than 200 ms");
    open_rtt(linux_opt, sizeof(linux_opt), 0);
    host_sends(g_content, 100);
    expect_resent_after(200, 1, 100, "RTO");
}

/* 数一数上一次输入引出了几个 TCP 段，*rst 说明其中有没有 RST */
static unsigned tcp_frames(bool *rst)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_out; i++) {
        if (g_out[i].data[ETH_TYPE + 1] != 0)
            continue;
        n++;
        *rst |= (out_seg(i, "a guest that is silent").flags & RST) != 0;
    }
    return n;
}

static void case_give_up(void)
{
    uint64_t t, last = 0, gap = 0;
    unsigned n = 0, k;
    bool rst = false;

    T_CASE("tcp: a guest that never answers is given up");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    host_sends(g_content, 100);
    t = g_now;
    while (the_conn() && g_now - t < 3600 * 1000) {
        later(100);
        k = tcp_frames(&rst);
        /* 它还活着，只是不管这条连接 */
        if (g_nr_out > k) {
            INPUT(arp_request);
            k += tcp_frames(&rst);
        }
        if (k) {
            gap = g_now - t - last;
            last = g_now - t;
            n += k;
        }
    }
    CHECK_U64(gap, 60000, "the interval is limited to a minute");
    /* 间隔从 300 毫秒加倍到 38.4 秒是 8 次，之后每分钟一次，直到离第一次有 15 分钟；最后一次是 RST */
    CHECK_U64(n, 8 + 14, "segments");
    CHECK(last >= 15 * 60 * 1000 && last <= 16 * 60 * 1000, "gave up after %llu ms",
          (unsigned long long)last);
    CHECK(rst, "no RST");
    CHECK(g_stream->reset, "the host connection was not reset");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_EXPIRED), 1, "expired");

    T_CASE("tcp: an answer starts the time to give up again");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    host_sends(g_content, 2 * S);
    for (t = 0; t < 14 * 60; t++)
        later(1000);
    say(ACK, 1, 1 + S);
    for (t = 0; t < 14 * 60; t++)
        later(1000);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_EXPIRED), 0, "given up although the guest had answered");
}

static void case_handshake(void)
{
    T_CASE("tcp: a lost SYN,ACK is sent again");
    start(false);
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    connected(0);
    expect_seg(SYN | ACK, 0, 1, 0, "SYN,ACK");
    later(999);
    expect_silence("less than a second");
    later(1);
    expect_seg(SYN | ACK, 0, 1, 0, "after a second");
    later(1999);
    expect_silence("less than two seconds");
    later(1);
    expect_seg(SYN | ACK, 0, 1, 0, "after two more");
    /* guest 等不及了，又发了一次 SYN */
    say_syn(linux_opt, sizeof(linux_opt), 64240);
    expect_seg(SYN | ACK, 0, 1, 0, "to a repeated SYN");
    say(ACK, 1, 1);
    expect_state("ESTABLISHED", "handshake");
    /* 5.7：握手时重传过，数据的 RTO 从 3 秒开始；RFC 5681 3.1：cwnd 只有一段 */
    host_sends(g_content, 5 * S);
    EXPECT_SEGS("one segment only", 1);
    expect_resent_after(3000, 1, S, "first data");
}

/* ------------------------------------------------------------------ */
/* 快速重传，没有 SACK（RFC 5681）                                     */
/* ------------------------------------------------------------------ */

static void case_reno_recovery(void)
{
    unsigned i;

    T_CASE("tcp: three duplicate ACKs, a guest without SACK");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    ten_in_flight(sizeof(g_content));
    /* 前两个各放出一段新的，路上仍然是 10 段（3.2 第 1 步） */
    say(ACK, 1, 1);
    EXPECT_SEGS("first duplicate", 1 + 10 * S);
    say(ACK, 1, 1);
    EXPECT_SEGS("second duplicate", 1 + 11 * S);
    say(ACK, 1, 1);
    EXPECT_SEGS("third duplicate", 1);
    CHECK_U64(delta(USERNET_TCP_RECOVERY), 1, "recoveries");
    CHECK_U64(conn()->cc.ssthresh, 5 * S, "half of the 10 segments");
    /* 一共发过 13 段（算上重传），到了 3 段，还有 9 段在路上。要少于 5 段才能发新的 */
    for (i = 4; i <= 7; i++) {
        say(ACK, 1, 1);
        expect_silence("still too much in flight");
    }
    say(ACK, 1, 1);
    EXPECT_SEGS("eighth duplicate", 1 + 12 * S);

    T_CASE("tcp: a partial ACK shows the next hole");
    say(ACK, 1, 1 + 3 * S);
    /* 三段离开了网络，其中一段是重传的：cwnd 里又有了一段的地方 */
    EXPECT_SEGS("the segment it stops at", 1 + 3 * S, 1 + 13 * S);
    CHECK_U64(delta(USERNET_TCP_RECOVERY), 0, "still the same recovery");
    /* 确认到进入恢复时的 snd_nxt 才结束。窗口从 ssthresh 继续 */
    say(ACK, 1, 1 + 12 * S);
    CHECK_U64(conn()->cc.cwnd, 5 * S, "congestion window");
    EXPECT_SEGS("back to normal", 1 + 14 * S, 1 + 15 * S, 1 + 16 * S);
    CHECK(conn()->phase == TCPP_OPEN, "still in recovery");

    T_CASE("tcp: what is not a duplicate ACK");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    ten_in_flight(10 * S);
    for (i = 0; i < 5; i++)
        say_data(ACK, 1, 1, (uint16_t)(WND + 1 + i), NULL, 0);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RECOVERY), 0, "window updates");
    for (i = 0; i < 5; i++)
        say_data(ACK, 1 + i, 1, WND + 5, "x", 1);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RECOVERY), 0, "segments with data");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    ten_in_flight(10 * S);
    say(ACK, 1, 1);
    say(ACK, 1, 1);
    say(ACK, 1, 1 + S);
    say(ACK, 1, 1 + S);
    say(ACK, 1, 1 + S);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RECOVERY), 0, "two and two for different segments");
    say(ACK, 1, 1 + 10 * S);
    for (i = 0; i < 5; i++)
        say(ACK, 1, 1 + 10 * S);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RECOVERY), 0, "nothing in flight");
}

/* ------------------------------------------------------------------ */
/* SACK（RFC 6675）                                                    */
/* ------------------------------------------------------------------ */

static void case_sack_recovery(void)
{
    T_CASE("tcp: SACK says which segments are missing");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(sizeof(g_content));
    /* 一次报告了三段的内容，不用等到三个 ACK。丢了的是第 1 段和第 5 段：
     * 路上剩下第 9、10 段，加上重传的 1 段，cwnd 5 段里还有 2 段的地方 */
    SACK(1, { 1 + 5 * S, 1 + 8 * S }, { 1 + S, 1 + 4 * S });
    EXPECT_SEGS("both holes, then new data", 1, 1 + 4 * S, 1 + 10 * S);
    SACK(1, { 1 + 5 * S, 1 + 8 * S }, { 1 + S, 1 + 4 * S });
    expect_silence("the same again");
    /* 第 9 段也到了 */
    SACK(1, { 1 + 5 * S, 1 + 9 * S }, { 1 + S, 1 + 4 * S });
    EXPECT_SEGS("one arrived, one more", 1 + 11 * S);
    /* 第 1 段补上了，确认到第二个缺口 */
    SACK(1 + 4 * S, { 1 + 5 * S, 1 + 9 * S });
    EXPECT_SEGS("the second hole is on its way already", 1 + 12 * S);
    say(ACK, 1, 1 + 10 * S);
    CHECK(conn()->phase == TCPP_OPEN, "still in recovery");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_RETRANSMITTED), 2, "retransmitted");
    CHECK_U64(conn()->sacked.n, 0, "blocks left");

    T_CASE("tcp: one or two segments out of order are not a loss");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 1 + S, 1 + 2 * S });
    expect_silence("one");
    SACK(1, { 1 + S, 1 + 2 * S });
    SACK(1, { 1 + S, 1 + 2 * S });
    expect_silence("the same one three times");
    SACK(1, { 1 + S, 1 + 3 * S });
    expect_silence("two");
    SACK(1, { 1 + S, 1 + 4 * S });
    CHECK(g_nr_out && out_seg(0, "three").seq == 1, "three: not retransmitted");

    T_CASE("tcp: the last segment is lost as well");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 1 + S, 1 + 9 * S });
    EXPECT_SEGS("first", 1);
    /* 第 10 段后面没有东西会再到来说明它丢了。第一段补上之后，碰一次运气（NextSeg 的 (4)） */
    say(ACK, 1, 1 + 9 * S);
    CHECK_U64(g_nr_out, 1, "segments");
    CHECK_U64(out_seg(0, "last").seq, 1 + 9 * S, "last");
    later(200);
    expect_silence("once is enough");

    T_CASE("tcp: with room left, a segment that is only suspected is sent again");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 1 + S, 1 + 4 * S });
    /* 第 5 段后面只到了两段，还不算丢。路上有第 5、8、9、10 段，cwnd 是 5 段（NextSeg 的 (3)） */
    SACK(1 + 4 * S, { 1 + 5 * S, 1 + 7 * S });
    EXPECT_SEGS("the suspect", 1 + 4 * S);

    T_CASE("tcp: only the hole is sent again");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 701, 1 + 4 * S });
    CHECK_U64(out_seg(0, "a hole of 700 bytes").len, 700, "length");

    T_CASE("tcp: impossible SACK blocks are ignored");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 1 + 4 * S, 1 + S }, { 1 + 8 * S, 2 + 10 * S }, { 0, 1 + 4 * S });
    expect_silence("inverted, not sent yet, before the start");
    CHECK_U64(conn()->sacked.n, 0, "blocks");
}

/* ------------------------------------------------------------------ */
/* 超时                                                                */
/* ------------------------------------------------------------------ */

static void case_timeout_recovery(void)
{
    unsigned i;

    T_CASE("tcp: after a timeout everything is sent again, one segment first");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(10 * S);
    SACK(1, { 1 + 2 * S, 1 + 3 * S });
    later(300);
    EXPECT_SEGS("timeout", 1);
    CHECK_U64(conn()->cc.cwnd, S, "congestion window");
    CHECK_U64(conn()->cc.ssthresh, 5 * S, "slow start threshold");
    later(600);
    EXPECT_SEGS("again", 1);
    CHECK_U64(conn()->cc.ssthresh, 5 * S, "not reduced by the same loss");
    /* 慢启动。之前的 SACK 作废，第 3 段照样重传 */
    say(ACK, 1, 1 + S);
    EXPECT_SEGS("two", 1 + S, 1 + 2 * S);
    /* 新的 SACK 有效：第 5 段不用再传 */
    SACK(1 + 3 * S, { 1 + 4 * S, 1 + 5 * S });
    CHECK_U64(g_nr_out, 3, "segments after a jump of two");
    CHECK_U64(out_seg(0, "next").seq, 1 + 3 * S, "next");
    CHECK_U64(out_seg(1, "after the block").seq, 1 + 5 * S, "after the block");
    say(ACK, 1, 1 + 10 * S);
    CHECK(conn()->phase == TCPP_OPEN, "recovery not finished");

    /* 减窗口是对一次丢包的反应，同一次丢包里再超时，不能把已经只剩一段的窗口当作丢包时的窗口 */
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    conn()->cc.ops = tcp_cc_find("cubic");
    ten_in_flight(10 * S);
    later(300);
    later(600);
    CHECK(conn()->cc.cubic.cwnd_prior == 10, "CUBIC remembers a window of %.1f",
          conn()->cc.cubic.cwnd_prior);

    T_CASE("tcp: a loss reduces the window, not the amount that happens to be unacknowledged");
    /* 一批里先确认了 6 段，紧接着说第 7 段丢了。中间没有机会补发新的，没有确认的只剩 4 段，但是这条路
     * 刚才装得下 11 段（确认让它加了一段） */
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    ten_in_flight(sizeof(g_content));
    begin();
    for (i = 0; i < 4; i++) {
        make(ACK, 1, 1 + 6 * S, WND, NULL, 0);
        frame_of_a_batch();
    }
    usernet_flush(g_un);
    CHECK_U64(conn()->phase, TCPP_RECOVERY, "the loss was noticed");
    CHECK_U64(conn()->cc.ssthresh, 11 * S / 2, "few unacknowledged");
    /* 重传的那一段又丢了，后面的一直在到达：没有确认的越来越多，在路上的始终只有 5 段 */
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    ten_in_flight(sizeof(g_content));
    SACK(1, { 1 + S, 1 + 10 * S });
    SACK(1, { 1 + S, 1 + 14 * S });
    SACK(1, { 1 + S, 1 + 18 * S });
    CHECK(conn()->snd_nxt - conn()->snd_una > 20 * S, "it goes on sending new data");
    later(300);
    CHECK_U64(conn()->phase, TCPP_LOSS, "timeout");
    CHECK_U64(conn()->cc.ssthresh, 5 * S / 2, "many unacknowledged");

    T_CASE("tcp: a connection that was idle starts slowly");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    conn()->cc.cwnd = 20 * S;
    later(301);
    host_sends(g_content, 20 * S);
    CHECK_U64(g_nr_out, 3, "initial window");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    conn()->cc.cwnd = 20 * S;
    later(300);
    host_sends(g_content, 20 * S);
    CHECK_U64(g_nr_out, 20, "idle for no longer than the RTO");
}

/* FIN 丢了也由同一个定时器重传 */
static void case_lost_fin(void)
{
    T_CASE("tcp: a lost FIN is sent again, with the data before it");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    g_stream->in_eof = true;
    host_sends(g_content, 100);
    expect_seg(ACK | PSH | FIN, 1, 1, 100, "data and FIN");
    later(300);
    expect_seg(ACK | PSH | FIN, 1, 1, 100, "both again");
    say(ACK, 1, 101);
    expect_silence("the data arrived");
    later(300);
    expect_seg(ACK | FIN, 101, 1, 0, "only the FIN");
    say(ACK, 1, 102);
    expect_state("FIN-WAIT-2", "acknowledged");
}

/* ------------------------------------------------------------------ */
/* 收的一方                                                            */
/* ------------------------------------------------------------------ */

/* 上一次输入引出的第 i 段是一个 ACK，带着这些 SACK */
static void expect_ack(unsigned i, uint32_t ack, unsigned n, const uint32_t (*b)[2],
                       const char *what)
{
    struct seg s = out_seg(i, what);
    unsigned k;

    CHECK_U64(s.ack, ack, "%s: acknowledgment number", what);
    CHECK_U64(s.opt_len, n ? 4 + 8 * n : 0, "%s: options", what);
    if (!n || s.opt_len != 4 + 8 * n)
        return;
    CHECK(s.opt[2] == 5 && s.opt[3] == 2 + 8 * n, "%s: not a SACK option", what);
    for (k = 0; k < n; k++) {
        CHECK_U64(get32(s.opt + 4 + 8 * k) - g_isn, b[k][0], "%s: start of block %u", what, k);
        CHECK_U64(get32(s.opt + 8 + 8 * k) - g_isn, b[k][1], "%s: end of block %u", what, k);
    }
}

#define EXPECT_SACK(i, ack, what, ...)                                          \
    do {                                                                        \
        static const uint32_t b_[][2] = { __VA_ARGS__ };                        \
        expect_ack(i, ack, sizeof(b_) / sizeof(b_[0]), b_, what);               \
    } while (0)

static void guest_sends(uint32_t from, uint32_t to)
{
    say_data(ACK, from, 1, WND, g_content + from - 1, to - from);
}

static void expect_uploaded(uint32_t len, const char *what)
{
    CHECK_U64(g_stream->out_len, len, "%s: bytes", what);
    CHECK(!memcmp(g_stream->out, g_content, g_stream->out_len), "%s: content", what);
}

static void case_early(void)
{
    uint32_t i;

    T_CASE("tcp: segments that are early wait for the missing one");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    guest_sends(101, 201);
    EXPECT_SACK(0, 1, "one early", { 101, 201 });
    expect_uploaded(0, "nothing yet");
    guest_sends(301, 401);
    EXPECT_SACK(0, 1, "the newest first", { 301, 401 }, { 101, 201 });
    guest_sends(501, 601);
    EXPECT_SACK(0, 1, "three", { 501, 601 }, { 301, 401 }, { 101, 201 });
    guest_sends(151, 251);
    EXPECT_SACK(0, 1, "overlapping", { 101, 251 }, { 501, 601 }, { 301, 401 });
    /* 补上第一个缺口，和后面的连成一片 */
    guest_sends(1, 101);
    EXPECT_SACK(0, 251, "first hole filled", { 501, 601 }, { 301, 401 });
    expect_uploaded(250, "up to the next hole");
    guest_sends(251, 301);
    guest_sends(401, 501);
    expect_ack(0, 601, 0, NULL, "all of it");
    expect_uploaded(600, "all of it");
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_EARLY), 4, "early segments");

    T_CASE("tcp: every early segment is answered at once");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    begin();
    for (i = 0; i < 3; i++) {
        make(ACK, 101 + 100 * i, 1, WND, g_content + 100 + 100 * i, 100);
        frame_of_a_batch();
    }
    usernet_flush(g_un);
    CHECK_U64(g_nr_out, 3, "ACKs for three segments in one batch");
    expect_ack(2, 1, 0, NULL, "a guest without SACK");

    T_CASE("tcp: a data segment has no room for SACK, the ACK is sent as well");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    conn()->cc.cwnd = S;
    host_sends(g_content, 2 * S);
    guest_sends(101, 201);
    guest_sends(301, 401);
    say_data(ACK, 1, 1 + S, WND, g_content, 100);
    CHECK_U64(g_nr_out, 2, "data and an ACK");
    CHECK_U64(out_seg(0, "data").len, S, "length");
    CHECK_U64(out_seg(0, "data").opt_len, 0, "options with the data");
    EXPECT_SACK(1, 201, "ACK", { 301, 401 });

    T_CASE("tcp: a FIN that is early");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    say_data(ACK | FIN, 101, 1, WND, g_content + 100, 100);
    expect_state("ESTABLISHED", "the FIN waits");
    CHECK(!g_stream->shut, "the outside was told too early");
    guest_sends(1, 101);
    expect_ack(0, 202, 0, NULL, "data and FIN");
    expect_state("CLOSE-WAIT", "now it counts");
    expect_uploaded(200, "before the FIN");
    CHECK(g_stream->shut, "the outside was not told");

    T_CASE("tcp: more holes than can be remembered");
    open_rtt(sack_opt, sizeof(sack_opt), 100);
    for (i = 0; i < TCP_MAX_RANGES; i++)
        guest_sends(11 + 20 * i, 21 + 20 * i);
    CHECK_U64(usernet_counter(g_un, USERNET_TCP_OUT_OF_ORDER), 0, "dropped");
    guest_sends(11 + 20 * i, 21 + 20 * i);
    CHECK_U64(delta(USERNET_TCP_OUT_OF_ORDER), 1, "one too many");
    CHECK_U64(g_nr_out, 1, "still answered");
    /* 丢了的那一段再来一次就好 */
    guest_sends(1, 1 + 20 * i);
    guest_sends(1 + 20 * i, 21 + 20 * i);
    expect_uploaded(20 * i + 20, "everything");
}

/* ------------------------------------------------------------------ */
/* 窗口                                                                */
/* ------------------------------------------------------------------ */

static void case_probe(void)
{
    T_CASE("tcp: a closed window is asked about");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    say_data(ACK, 1, 1, 0, NULL, 0);
    host_sends(g_content, 1000);
    expect_silence("closed");
    later(299);
    expect_silence("not yet");
    CHECK_U64(usernet_deadline(g_un), g_now + 1, "deadline");
    /* 别的输入先到了，时限不能因为到点了就消失 */
    begin();
    usernet_set_time(g_un, g_now + 1);
    CHECK_U64(usernet_deadline(g_un), g_now + 1, "deadline when it is due");
    later(1);
    expect_seg(ACK, 0, 1, 0, "probe");
    CHECK_U64(delta(USERNET_TCP_PROBE), 1, "probes");
    say_data(ACK, 1, 1, 0, NULL, 0);
    expect_silence("still closed");
    later(599);
    expect_silence("twice as long");
    later(1);
    expect_seg(ACK, 0, 1, 0, "second probe");
    /* 回答说打开了 */
    say(ACK, 1, 1);
    expect_seg(ACK | PSH, 1, 1, 1000, "open");
    CHECK_U64(tcp_rto(conn()), 300, "the interval starts again");

    T_CASE("tcp: the window belongs to the newest acknowledgment");
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    guest_sends(1001, 2001);
    say_data(ACK, 1, 1, 0, NULL, 0);
    host_sends(g_content, S);
    EXPECT_SEGS("an older segment does not close it", 1);
    open_rtt(linux_opt, sizeof(linux_opt), 100);
    no_congestion();
    guest_sends(1001, 2001);
    host_sends(g_content, 2 * S);
    /* guest 补发丢了的那一段：序号比见过的小，但是确认是新的，里面的窗口也是 */
    say_data(ACK, 1, 1 + 2 * S, 0, g_content, 1000);
    host_sends(g_content + 2 * S, S);
    expect_silence("closed by a segment with an old sequence number");
    /* 真正过时的：序号和确认都旧 */
    say(ACK, 2001, 1);
    expect_silence("an old segment does not open it");
}

/* ------------------------------------------------------------------ */
/* 时间戳（RFC 7323）                                                  */
/* ------------------------------------------------------------------ */

static uint8_t g_ts_opt[24];

static void put_ts(size_t at, uint32_t val, uint32_t ecr)
{
    unsigned k;

    for (k = 0; k < 4; k++) {
        g_ts_opt[at + k] = (uint8_t)(val >> (24 - 8 * k));
        g_ts_opt[at + 4 + k] = (uint8_t)(ecr >> (24 - 8 * k));
    }
}

/* 之后 guest 说的每一段都带着这两个时间戳 */
static void set_ts(uint32_t val, uint32_t ecr)
{
    memcpy(g_ts_opt, (uint8_t[]){ 1, 1, 8, 10 }, 4);
    put_ts(4, val, ecr);
    g_opt = g_ts_opt;
    g_opt_len = 12;
}

static uint32_t echoed(const char *what)
{
    struct seg s = out_seg(0, what);

    CHECK(s.opt_len >= 12 && s.opt[2] == 8, "%s: no timestamp", what);
    return s.opt_len >= 12 ? get32(s.opt + 8) : 0;
}

static void open_ts(unsigned rtt)
{
    uint8_t opt[24] = { 2, 4, 5, 0xb4, 1, 1, 8, 10, 0, 0, 0, 50, 0, 0, 0, 0, 1, 1, 4, 2, 1, 3, 3, 7 };

    start(false);
    usernet_set_congestion(g_un, "reno");
    say_syn(opt, sizeof(opt), 64240);
    connected(0);
    later(rtt);
    set_ts(50 + rtt, (uint32_t)g_now - rtt);
    say(ACK, 1, 1);
}

static void case_timestamps(void)
{
    unsigned i;

    T_CASE("tcp: timestamps measure the round trip even of a retransmission");
    open_ts(100);
    host_sends(g_content, 5000);
    CHECK_U64(g_nr_out, 3, "segments");
    CHECK_U64(out_seg(0, "data").len, 1448, "the option takes 12 bytes of each segment");
    later(300);
    CHECK_U64(g_nr_out, 1, "retransmitted");
    later(180);
    /* 回应的是重传的那一次，量到 180：RTO 和没有重传时一样是 340 */
    set_ts(700, (uint32_t)g_now - 180);
    say(ACK, 1, 1449);
    CHECK_U64(tcp_rto(conn()), 340, "RTO");

    T_CASE("tcp: an old timestamp marks an old segment");
    open_ts(100);
    set_ts(200, 0);
    guest_sends(1, 101);
    CHECK_U64(echoed("in order"), 200, "echoed");
    set_ts(199, 0);
    guest_sends(101, 201);
    CHECK_U64(delta(USERNET_TCP_UNACCEPTABLE), 1, "dropped");
    CHECK_U64(out_seg(0, "answer").ack, 101, "answered with an ACK");
    expect_uploaded(100, "not taken");
    g_opt_len = 0;
    guest_sends(101, 201);
    CHECK_U64(delta(USERNET_TCP_UNACCEPTABLE), 1, "no timestamp at all");
    expect_silence("no answer to it");

    /* 先到的那一段的时间戳不能用：补上缺口之后回给 guest 的话，量到的时间会偏短（4.3） */
    set_ts(300, 0);
    guest_sends(201, 301);
    CHECK_U64(echoed("early"), 200, "the last one in order");
    set_ts(310, 0);
    guest_sends(101, 201);
    CHECK_U64(echoed("hole filled"), 310, "echoed");

    T_CASE("tcp: with timestamps there is room for three SACK blocks");
    for (i = 0; i < 4; i++) {
        set_ts(320 + i, 0);
        guest_sends(401 + 200 * i, 501 + 200 * i);
    }
    CHECK_U64(out_seg(0, "four holes").opt_len, 12 + 4 + 3 * 8, "options");
    g_opt_len = 0;
}

static void case_names(void)
{
    T_CASE("tcp: congestion control has a name");
    fresh();
    CHECK(usernet_set_congestion(g_un, "cubic") && usernet_set_congestion(g_un, "reno"), "known");
    CHECK(!usernet_set_congestion(g_un, "cubi") && !usernet_set_congestion(g_un, "reno2"),
          "unknown");
}

static void all_cases(void)
{
    case_timer();
    case_give_up();
    case_handshake();
    case_reno_recovery();
    case_sack_recovery();
    case_timeout_recovery();
    case_lost_fin();
    case_early();
    case_probe();
    case_timestamps();
    case_names();
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    all_cases();
    /* 校验和与分段留给 guest 做，线上的段应该一个字节也不差 */
    g_offload = USERNET_CSUM | USERNET_TSO4 | USERNET_TSO6;
    all_cases();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
