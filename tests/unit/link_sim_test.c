/* tests/unit/link_sim_test.c — 坏线路的每一种毛病：发生多少次、怎样发生、同一个种子重不重复 */
#include <string.h>

#include "vmm.h"
#include "net/link_sim.h"
#include "harness.h"

int vmm_log_level = -1;
void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

#define LEN      1000
#define HDR      12
#define PERCENT  10000

static struct link_sim ls;
static uint8_t g_frame[LEN];

static void start(const struct link_params *p, unsigned direction)
{
    link_sim_destroy(&ls);
    link_sim_init(&ls, p, direction, HDR);
}

/* 第 n 帧：网络头，以太网头（IPv4），然后每个字节都说得出自己是谁 */
static void push(uint64_t now, uint32_t n)
{
    size_t i;

    for (i = 0; i < LEN; i++)
        g_frame[i] = (uint8_t)(n + i);
    memcpy(g_frame + HDR + 12, "\x08\x00", 2);
    memcpy(g_frame + HDR + 14, &n, sizeof(n));
    link_sim_push(&ls, now, g_frame, LEN);
}

static uint32_t number(const struct link_frame *f)
{
    uint32_t n;

    memcpy(&n, f->data + HDR + 14, sizeof(n));
    return n;
}

static void case_clean(void)
{
    static const struct link_params p = { .delay_us = 0 };
    uint32_t i;

    T_CASE("link: without faults frames arrive at once, unchanged and in order");
    start(&p, 0);
    CHECK_U64(link_sim_deadline(&ls), UINT64_MAX, "deadline of an empty link");
    for (i = 0; i < 100; i++)
        push(1000, i);
    for (i = 0; i < 100; i++) {
        const struct link_frame *f = link_sim_peek(&ls, 1000);

        CHECK(f && f->len == LEN && number(f) == i && f->data[LEN - 1] == (uint8_t)(i + LEN - 1),
              "frame %u", i);
        if (f)
            link_sim_pop(&ls);
    }
    CHECK(!link_sim_peek(&ls, UINT64_MAX), "more frames than sent");
}

static void case_delay(void)
{
    static const struct link_params p = { .delay_us = 20000 };
    static const struct link_params slow = { .rate = 8000000, .queue = 3, .delay_us = 5000 };
    uint32_t i;

    T_CASE("link: delay");
    start(&p, 0);
    push(1000, 0);
    push(1500, 1);
    CHECK_U64(link_sim_deadline(&ls), 21000, "deadline");
    CHECK(!link_sim_peek(&ls, 20999), "too early");
    CHECK(link_sim_peek(&ls, 21000) != NULL, "not on time");
    link_sim_pop(&ls);
    CHECK_U64(link_sim_deadline(&ls), 21500, "deadline of the second");

    /* 8 Mbit/s 是每微秒一个字节，一帧（不算网络头）988 微秒。队列装得下 3 个满长的帧，即 4542 微秒 */
    T_CASE("link: a bottleneck sends one frame after another and drops what the queue cannot hold");
    start(&slow, 0);
    for (i = 0; i < 10; i++)
        push(1000, i);
    CHECK_U64(ls.stats.overflowed, 5, "dropped");
    for (i = 0; i < 5; i++) {
        CHECK_U64(link_sim_deadline(&ls), 1000 + 988 * (i + 1) + 5000, "arrival of frame %u", i);
        link_sim_pop(&ls);
    }
    push(1000 + 988 * 5, 10);
    CHECK_U64(link_sim_deadline(&ls), 1000 + 988 * 6 + 5000, "the queue is empty again");
    push(100000, 11);
    link_sim_pop(&ls);
    CHECK_U64(link_sim_deadline(&ls), 100000 + 988 + 5000, "after a pause");
}

/* 送 n 帧，每毫秒一帧，*moved 是越过了前面的帧的，返回到达的 */
static uint32_t run(const struct link_params *p, unsigned direction, uint32_t n, uint32_t *moved,
                    uint64_t *digest)
{
    uint32_t got = 0, highest = 0, i;
    const struct link_frame *f;
    size_t k;

    start(p, direction);
    *moved = 0;
    *digest = 0;
    for (i = 0; i <= n; i++) {
        if (i < n)
            push(i * 1000ull, i);
        while ((f = link_sim_peek(&ls, i < n ? i * 1000ull : UINT64_MAX)) != NULL) {
            for (k = 0; k < f->len; k++)
                *digest = *digest * 1099511628211u + f->data[k];
            *moved += number(f) < highest;
            highest = number(f) > highest ? number(f) : highest;
            got++;
            link_sim_pop(&ls);
        }
    }
    return got;
}

static void check_near(uint64_t got, uint64_t want, const char *what)
{
    CHECK(got > want * 85 / 100 && got < want * 115 / 100, "%s: %llu times, want about %llu",
          what, (unsigned long long)got, (unsigned long long)want);
}

static void case_faults(void)
{
    const uint32_t n = 50000;
    uint64_t d, d2;
    uint32_t moved;

    T_CASE("link: each fault happens as often as asked");
    CHECK_U64(run(&(struct link_params){ .loss = 5 * PERCENT, .seed = 1 }, 0, n, &moved, &d),
              n - ls.stats.lost, "frames that arrive");
    check_near(ls.stats.lost, n / 20, "loss");
    CHECK_U64(run(&(struct link_params){ .duplicate = 5 * PERCENT, .seed = 1 }, 0, n, &moved, &d),
              n + ls.stats.duplicated, "frames that arrive");
    check_near(ls.stats.duplicated, n / 20, "duplicates");
    run(&(struct link_params){ .reorder = 5 * PERCENT, .delay_us = 20000, .seed = 1 }, 0, n,
        &moved, &d);
    check_near(ls.stats.reordered, n / 20, "reordering");
    CHECK(moved > ls.stats.reordered, "only %u frames arrived late", moved);
    run(&(struct link_params){ .loss = LINK_PPM, .seed = 1 }, 0, 1000, &moved, &d);
    CHECK_U64(ls.stats.lost, 1000, "100 percent");

    T_CASE("link: a seed repeats, another seed or direction differs");
    run(&(struct link_params){ .loss = PERCENT, .corrupt = PERCENT, .seed = 7 }, 0, 5000, &moved, &d);
    run(&(struct link_params){ .loss = PERCENT, .corrupt = PERCENT, .seed = 7 }, 0, 5000, &moved, &d2);
    CHECK_U64(d2, d, "the same seed");
    run(&(struct link_params){ .loss = PERCENT, .corrupt = PERCENT, .seed = 7 }, 1, 5000, &moved, &d2);
    CHECK(d2 != d, "the other direction is the same");
    run(&(struct link_params){ .loss = PERCENT, .corrupt = PERCENT, .seed = 8 }, 0, 5000, &moved, &d2);
    CHECK(d2 != d, "another seed is the same");
}

/* 一帧的几个决定，和相邻的帧的决定，都互不相关 */
static void case_independent(void)
{
    static const struct link_params half = { .loss = 50 * PERCENT, .duplicate = 50 * PERCENT };
    const uint32_t n = 20000;
    uint32_t i, both = 0, before = 0;
    struct link_stats old;

    T_CASE("link: a fault says nothing about the next one");
    start(&half, 0);
    for (i = 0; i < n; i++) {
        old = ls.stats;
        push(i, i);
        both += before && ls.stats.lost > old.lost;
        before = ls.stats.duplicated > old.duplicated;
        while (ls.head)
            link_sim_pop(&ls);
    }
    /* 重复的占四分之一，下一帧丢掉的是其中的一半 */
    check_near(both, n / 8, "a duplicate before a loss");
}

/* 每一帧恰好坏一个比特，都在以太网头之后 */
static void case_corrupt(void)
{
    static const struct link_params all = { .corrupt = LINK_PPM, .seed = 3 };
    static const struct link_params twice = {
        .corrupt = LINK_PPM, .duplicate = LINK_PPM, .seed = 3,
    };
    const struct link_frame *f;
    uint32_t i, bits, damaged = 0;
    size_t k, first = LEN, last = 0;

    T_CASE("link: a corrupted frame has one wrong bit, behind the Ethernet header");
    start(&all, 0);
    for (i = 0; i < 20000; i++) {
        push(0, i);
        f = link_sim_peek(&ls, 0);
        for (k = bits = 0; k < LEN; k++) {
            uint8_t x = (uint8_t)(f->data[k] ^ g_frame[k]);

            bits += (uint32_t)__builtin_popcount(x);
            if (x && k < first)
                first = k;
            if (x && k > last)
                last = k;
        }
        CHECK_U64(bits, 1, "wrong bits in frame %u", i);
        link_sim_pop(&ls);
    }
    CHECK_U64(first, HDR + 14, "first byte that was ever wrong");
    CHECK_U64(last, LEN - 1, "last byte that was ever wrong");
    CHECK_U64(ls.stats.corrupted, i, "counted");

    T_CASE("link: only one of two copies is corrupted, ARP never");
    start(&twice, 0);
    push(0, 1);
    while ((f = link_sim_peek(&ls, 0)) != NULL) {
        damaged += memcmp(f->data, g_frame, LEN) != 0;
        link_sim_pop(&ls);
    }
    CHECK_U64(damaged, 1, "damaged copies");
    start(&all, 0);
    memcpy(g_frame + HDR + 12, "\x08\x06", 2);
    link_sim_push(&ls, 0, g_frame, LEN);
    CHECK(!memcmp(link_sim_peek(&ls, 0)->data, g_frame, LEN), "ARP");
    link_sim_push(&ls, 0, g_frame, HDR + 14);
    CHECK_U64(ls.stats.corrupted, 0, "nothing behind the header");
}

static void case_limit(void)
{
    static const struct link_params p = { .delay_us = 1000000 };
    uint32_t i;

    T_CASE("link: the number of frames on the way is limited");
    start(&p, 0);
    for (i = 0; i < 20000; i++)
        push(0, i);
    CHECK(ls.nr_frames < 10000 && ls.nr_frames + ls.stats.overflowed == i, "%u frames",
          ls.nr_frames);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_clean();
    case_delay();
    case_faults();
    case_independent();
    case_corrupt();
    case_limit();
    link_sim_destroy(&ls);
    return T_SUMMARY();
}
