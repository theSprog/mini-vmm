/* tests/unit/tcp_ranges_test.c — 序号空间里的几段，和一个一个序号记的位图比较
 *
 * 位图覆盖一小段序号，起点选在 2^32 之前一点，所以一半的操作跨过回绕。
 */
#include <stdlib.h>
#include <string.h>

#include "usernet/tcp_ranges.h"
#include "harness.h"

#define SPAN  400u
#define BASE  (0u - SPAN / 2)

static struct tcp_ranges rs;
static bool g_bits[SPAN + 1];           /* 最后一个总是 false */

static uint32_t rnd(uint32_t n)
{
    return (uint32_t)rand() % n;
}

/* 每个查询在每个位置上都和位图一致，各段之间留有空隙 */
static void compare(unsigned step)
{
    uint32_t i, k, n, bytes, got;
    unsigned j;

    for (i = 0; i < rs.n; i++) {
        uint32_t s = rs.r[i].start - BASE, e = rs.r[i].end - BASE;

        CHECK(s < e && e <= SPAN && !g_bits[e] && (!s || !g_bits[s - 1]),
              "step %u: range %u [%u, %u) has neighbours", step, i, s, e);
    }
    for (i = 0; i < SPAN; i++) {
        for (k = i; g_bits[k]; k++)
            ;
        CHECK_U64(tcp_ranges_skip(&rs, BASE + i) - BASE, k, "step %u: skip from %u", step, i);
        for (k = i; k < SPAN && !g_bits[k]; k++)
            ;
        CHECK_U64(tcp_ranges_next(&rs, BASE + i, BASE + SPAN) - BASE, k, "step %u: next from %u",
                  step, i);
        /* 在 i 之后才开始的段 */
        for (n = j = 0, k = i + 1; k < SPAN; k++)
            if (g_bits[k] && !g_bits[k - 1])
                for (j++; g_bits[k]; k++)
                    n++;
        got = tcp_ranges_above(&rs, BASE + i, &bytes);
        CHECK(got == j && bytes == n, "step %u: above %u are %u with %u bytes, want %u with %u",
              step, i, got, bytes, j, n);
        CHECK_U64(tcp_ranges_cover(&rs, BASE + i, BASE + i + 1), g_bits[i], "step %u: cover %u",
                  step, i);
    }
}

static void case_random(void)
{
    unsigned step;

    T_CASE("ranges: random changes agree with a bitmap, across the wrap");
    srand(1);
    for (step = 0; step < 1500; step++) {
        uint32_t a = rnd(SPAN), len = 1 + rnd(step % 3 ? 4 : 40), i;

        if (a + len > SPAN)
            len = SPAN - a;
        if (step % 10 == 9) {
            tcp_ranges_drop_below(&rs, BASE + a);
            memset(g_bits, 0, a);
        } else if (tcp_ranges_add(&rs, BASE + a, BASE + a + len)) {
            for (i = a; i < a + len; i++)
                g_bits[i] = true;
            CHECK(seq_le(rs.r[0].start, BASE + a) && seq_le(BASE + a + len, rs.r[0].end),
                  "step %u: the newest is not the first", step);
        } else {
            CHECK_U64(rs.n, TCP_MAX_RANGES, "step %u: refused", step);
        }
        if (step % 7 == 0)
            compare(step);
    }
}

static void case_order(void)
{
    uint32_t i;

    T_CASE("ranges: the order is the order of the last change");
    rs.n = 0;
    tcp_ranges_add(&rs, 10, 20);
    tcp_ranges_add(&rs, 30, 40);
    tcp_ranges_add(&rs, 50, 60);
    tcp_ranges_add(&rs, 20, 25);
    CHECK(rs.n == 3 && rs.r[0].start == 10 && rs.r[1].start == 50 && rs.r[2].start == 30,
          "order %u %u %u", rs.r[0].start, rs.r[1].start, rs.r[2].start);
    tcp_ranges_add(&rs, 25, 50);
    CHECK(rs.n == 1 && rs.r[0].start == 10 && rs.r[0].end == 60, "one gap filled, all joined");
    CHECK(!tcp_ranges_cover(&rs, 9, 20) && !tcp_ranges_cover(&rs, 50, 61), "covers too much");

    T_CASE("ranges: a full table only takes what touches a range it has");
    rs.n = 0;
    for (i = 0; i < TCP_MAX_RANGES; i++)
        CHECK(tcp_ranges_add(&rs, 10 * i, 10 * i + 5), "range %u", i);
    CHECK(!tcp_ranges_add(&rs, 10 * i, 10 * i + 5), "one too many");
    CHECK(tcp_ranges_add(&rs, 5, 8), "one that extends another");
    CHECK_U64(rs.n, TCP_MAX_RANGES, "ranges");
    CHECK(tcp_ranges_add(&rs, 0, 10 * i), "one that replaces all");
    CHECK_U64(rs.n, 1, "ranges");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_random();
    case_order();
    return T_SUMMARY();
}
