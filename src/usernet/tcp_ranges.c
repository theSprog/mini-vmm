/* src/usernet/tcp_ranges.c — 序号空间里不相连的几段，见 usernet/tcp_ranges.h */
#include <string.h>

#include "usernet/tcp_ranges.h"

static void remove_at(struct tcp_ranges *rs, unsigned i)
{
    rs->n--;
    memmove(&rs->r[i], &rs->r[i + 1], (rs->n - i) * sizeof(rs->r[0]));
}

bool tcp_ranges_add(struct tcp_ranges *rs, uint32_t start, uint32_t end)
{
    struct tcp_range *r = rs->r;
    unsigned i = 0;
    bool merged = false;

    while (i < rs->n) {
        if (seq_lt(r[i].end, start) || seq_lt(end, r[i].start)) {
            i++;
            continue;
        }
        start = seq_min(start, r[i].start);
        end = seq_max(end, r[i].end);
        remove_at(rs, i);
        merged = true;
    }
    if (!merged && rs->n == TCP_MAX_RANGES)
        return false;
    memmove(&r[1], &r[0], rs->n * sizeof(r[0]));
    r[0] = (struct tcp_range){ start, end };
    rs->n++;
    return true;
}

void tcp_ranges_drop_below(struct tcp_ranges *rs, uint32_t seq)
{
    unsigned i = 0;

    while (i < rs->n) {
        rs->r[i].start = seq_max(rs->r[i].start, seq);
        if (seq_lt(rs->r[i].start, rs->r[i].end))
            i++;
        else
            remove_at(rs, i);
    }
}

bool tcp_ranges_cover(const struct tcp_ranges *rs, uint32_t start, uint32_t end)
{
    unsigned i;

    for (i = 0; i < rs->n; i++)
        if (seq_le(rs->r[i].start, start) && seq_le(end, rs->r[i].end))
            return true;
    return false;
}

uint32_t tcp_ranges_skip(const struct tcp_ranges *rs, uint32_t seq)
{
    unsigned i;

    for (i = 0; i < rs->n; i++)
        if (seq_le(rs->r[i].start, seq) && seq_lt(seq, rs->r[i].end))
            return rs->r[i].end;
    return seq;
}

uint32_t tcp_ranges_next(const struct tcp_ranges *rs, uint32_t seq, uint32_t limit)
{
    unsigned i;

    for (i = 0; i < rs->n; i++) {
        if (seq_le(rs->r[i].end, seq))
            continue;
        limit = seq_min(limit, seq_max(rs->r[i].start, seq));
    }
    return limit;
}

unsigned tcp_ranges_above(const struct tcp_ranges *rs, uint32_t seq, uint32_t *bytes)
{
    unsigned i, n = 0;

    *bytes = 0;
    for (i = 0; i < rs->n; i++) {
        if (seq_le(rs->r[i].start, seq))
            continue;
        *bytes += rs->r[i].end - rs->r[i].start;
        n++;
    }
    return n;
}
