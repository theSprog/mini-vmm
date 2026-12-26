/* tests/unit/usernet_tcp_link_test.c — 经过一条坏线路，两个方向传的内容仍然完全正确
 *
 * 一个很小的 guest TCP 和协议栈之间隔着两条 net/link_sim.h 的线路，时间是虚拟的，所以几分钟的传输
 * 一眨眼就跑完，同一个种子每次都一样。判据和协议栈怎样恢复无关：
 *   - 两边收到的每个字节都和它的位置算出来的一致，长度也对，两个方向都正常结束；
 *   - 发给 guest 的数据从不超出它通告过的窗口；
 *   - 在时限之内完成，之后连接和它占用的东西都还掉了。
 * guest 这一端故意写得简单：收的时候按 RFC 9293 和 2018 确认，发的时候只会从头重发。
 */
#include "usernet_tcp_harness.h"
#include "net/link_sim.h"

#define MSS        1448
#define MAX_BYTES  400000u
#define NEVER      UINT64_MAX

struct scenario {
    struct link_params link;
    uint32_t down, up;          /* 两个方向各多少字节 */
    bool     sack, ts;
    uint32_t buffer;            /* guest 的接收缓冲 */
    uint32_t app_chunk;         /* guest 的程序每 app_ms 读这么多，0 表示马上读完 */
    unsigned app_ms;
    bool     delayed_ack;
};

/* guest 的状态。序号从 SYN 是 0 算起，所以第一个字节是 1 */
static struct {
    const struct scenario *s;
    bool     established;
    /* 收 */
    uint8_t  got[MAX_BYTES + 2];
    uint32_t rcv_nxt, app_read, edge;   /* edge 是通告过的最远的窗口右边 */
    uint32_t newest;            /* 最近一个先到的段的第一个字节 */
    bool     fin;               /* 收到了，在 down + 1 */
    unsigned unacked;           /* 收到了还没有确认的段 */
    uint64_t ack_at, read_at;
    uint32_t ts_recent, last_ack;
    /* 发 */
    uint32_t snd_una, snd_nxt, snd_wnd;
    unsigned dups;
    uint64_t resend_at;
} g;

static struct link_sim g_up, g_down;
static uint64_t g_us;
static uint64_t g_digest;               /* 发给 guest 的所有帧，用来比较两次运行 */
static struct usernet_ops g_ops;
static uint8_t g_content[MAX_BYTES];    /* guest 要下载的 */

static uint8_t byte_at(unsigned dir, uint32_t pos)
{
    return (uint8_t)(pos * 31 + (pos >> 8) * 7 + dir * 101);
}

/* ------------------------------------------------------------------ */
/* guest 发送                                                          */
/* ------------------------------------------------------------------ */

static uint32_t window(void)
{
    uint32_t unread = g.rcv_nxt > g.app_read + 1 ? g.rcv_nxt - 1 - g.app_read : 0;

    return unread < g.s->buffer ? g.s->buffer - unread : 0;
}

static size_t put_block(uint8_t *o, uint32_t start, uint32_t end)
{
    uint32_t v[2] = { __builtin_bswap32(g_iss + start), __builtin_bswap32(g_iss + end) };

    memcpy(o, v, sizeof(v));
    return sizeof(v);
}

/* 从 at 向两边扩展出先到的一段 */
static struct tcp_range block_around(uint32_t at)
{
    struct tcp_range r = { at, at };

    while (r.start > g.rcv_nxt && g.got[r.start - 1])
        r.start--;
    while (r.end <= g.s->down + 1 && g.got[r.end])
        r.end++;
    return r;
}

/* 最近到的那一段在最前面，再从低到高补上其他的 */
static size_t put_sack(uint8_t *o)
{
    unsigned max = g.s->ts ? 3 : 4, n = 0;
    struct tcp_range first = { 0, 0 }, r;
    size_t len = 4;
    uint32_t at;

    if (g.newest > g.rcv_nxt) {
        first = block_around(g.newest);
        len += put_block(o + len, first.start, first.end);
        n++;
    }
    for (at = g.rcv_nxt; n && n < max && at <= g.s->down + 1; at = r.end + 1) {
        while (at <= g.s->down + 1 && !g.got[at])
            at++;
        if (at > g.s->down + 1)
            break;
        r = block_around(at);
        if (r.start == first.start)
            continue;
        len += put_block(o + len, r.start, r.end);
        n++;
    }
    o[0] = o[1] = 1;
    o[2] = 5;
    o[3] = (uint8_t)(len - 2);
    return n ? len : 0;
}

static void guest_send(unsigned flags, uint32_t seq, uint32_t len)
{
    uint8_t opt[40], data[MSS];
    uint32_t now = (uint32_t)(g_us / 1000) + 7000, i;
    uint32_t v[2] = { __builtin_bswap32(now), __builtin_bswap32(flags & ACK ? g.ts_recent : 0) };
    size_t n = 0;

    if (flags & SYN) {
        memcpy(opt, linux_opt, sizeof(linux_opt));
        n = sizeof(linux_opt);
        if (g.s->sack) {
            memcpy(opt + n, (uint8_t[]){ 1, 1, 4, 2 }, 4);
            n += 4;
        }
    }
    if (g.s->ts) {
        memcpy(opt + n, (uint8_t[]){ 1, 1, 8, 10 }, 4);
        memcpy(opt + n + 4, v, 8);
        n += 12;
    }
    if (!(flags & SYN) && g.s->sack && !len)
        n += put_sack(opt + n);
    for (i = 0; i < len; i++)
        data[i] = byte_at(1, seq - 1 + i);
    g_opt = opt;
    g_opt_len = n;
    make(flags, seq, g.rcv_nxt, (uint16_t)(flags & SYN ? g.s->buffer < 65535 ? g.s->buffer : 65535
                                                       : window() >> 7), data, len);
    g_opt_len = 0;
    if (flags & ACK) {
        g.edge = g.rcv_nxt + window() > g.edge ? g.rcv_nxt + window() : g.edge;
        g.last_ack = g.rcv_nxt;
        g.unacked = 0;
        g.ack_at = NEVER;
    }
    link_sim_push(&g_up, g_us, g_f, g_len);
}

/* 发出窗口里还没有发过的，最后带上 FIN */
static void guest_push(void)
{
    uint32_t end = g.s->up + 1, limit = g.snd_una + g.snd_wnd, len;

    while (g.established && g.snd_nxt <= end && g.snd_nxt < limit &&
           g.snd_nxt - g.snd_una < 20 * MSS) {
        len = end - g.snd_nxt;
        len = len > MSS ? MSS : len;
        len = len > limit - g.snd_nxt ? limit - g.snd_nxt : len;
        guest_send(g.snd_nxt + len == end ? ACK | FIN : ACK, g.snd_nxt, len);
        g.snd_nxt += len + (g.snd_nxt + len == end);
    }
    /* 窗口关着的时候也要定期问 */
    if (g.resend_at == NEVER && g.snd_una <= end)
        g.resend_at = g_us + 400000 + 4 * g.s->link.delay_us;
}

static void guest_go_back(void)
{
    if (!g.established) {
        guest_send(SYN, 0, 0);
        g.resend_at = g_us + 1000000 + 4 * g.s->link.delay_us;
        return;
    }
    g.snd_nxt = g.snd_una;
    g.resend_at = NEVER;
    guest_push();
    if (g.snd_nxt == g.snd_una)
        guest_send(ACK, g.snd_una, 1);      /* 问一下窗口 */
}

/* ------------------------------------------------------------------ */
/* guest 接收                                                          */
/* ------------------------------------------------------------------ */

static void guest_app_reads(void)
{
    uint32_t have = g.rcv_nxt - 1 > g.s->down ? g.s->down : g.rcv_nxt - 1;
    uint32_t before = window();

    if (!g.established)
        return;
    if (!g.s->app_chunk || have - g.app_read < g.s->app_chunk)
        g.app_read = have;
    else
        g.app_read += g.s->app_chunk;
    /* 窗口从关着变成打开，要告诉对方 */
    if (before < 2 * MSS && window() >= 2 * MSS)
        guest_send(ACK, g.snd_nxt, 0);
}

static bool frame_intact(const struct link_frame *f)
{
    size_t total = (size_t)(f->data[IP_LEN] << 8 | f->data[IP_LEN + 1]);

    return f->data[IP_HDR] == 0x45 && !ref_checksum(f->data + IP_HDR, 20) && total >= 40 &&
           total + 14 <= f->len && ref_sum(ref_sum(6 + (uint32_t)total - 20, f->data + IP_SRC, 8),
                                           f->data + TCP_HDR, total - 20) == 0xffff;
}

static void take_data(const struct seg *s)
{
    uint32_t end = s->seq + (uint32_t)s->len, old = g.rcv_nxt, i;

    if (s->len) {
        CHECK(end <= g.edge, "data up to %u, the window ends at %u", end, g.edge);
        CHECK(end <= g.s->down + 1, "data up to %u of %u", end, g.s->down);
        for (i = 0; i < s->len && s->data[i] == byte_at(0, s->seq - 1 + i); i++)
            ;
        CHECK(i == s->len, "byte %u of the download is wrong", s->seq - 1 + i);
        if (end <= g.s->down + 1)
            memset(g.got + s->seq, 1, s->len);
    }
    if (s->flags & FIN) {
        CHECK_U64(end, g.s->down + 1, "position of the FIN");
        g.fin = true;
        g.got[g.s->down + 1] = 1;
    }
    while (g.rcv_nxt <= g.s->down + 1 && g.got[g.rcv_nxt])
        g.rcv_nxt++;
    g.newest = s->seq > g.rcv_nxt ? s->seq : 0;
    if (g.rcv_nxt != old && !g.newest && g.s->delayed_ack && !(s->flags & FIN) && ++g.unacked < 2)
        g.ack_at = g_us + 40000;
    else
        guest_send(ACK, g.snd_nxt, 0);
}

static void take_ack(const struct seg *s)
{
    if (s->ack > g.snd_una) {
        g.snd_una = s->ack;
        g.snd_nxt = g.snd_nxt > s->ack ? g.snd_nxt : s->ack;
        g.dups = 0;
        g.resend_at = NEVER;
    } else if (!s->len && s->ack == g.snd_una && g.snd_nxt > g.snd_una && ++g.dups == 3) {
        guest_send(ACK, g.snd_una, g.s->up + 1 - g.snd_una < MSS ? g.s->up + 1 - g.snd_una : MSS);
    }
    g.snd_wnd = s->wnd << TCP_WND_SHIFT;
}

static void read_timestamp(const struct seg *s)
{
    size_t i;

    for (i = 0; i + 12 <= s->opt_len; i += 4)
        if (s->opt[i] == 1 && s->opt[i + 1] == 1 && s->opt[i + 2] == 8 && s->seq <= g.last_ack)
            g.ts_recent = get32(s->opt + i + 4);
}

static void guest_receive(const struct link_frame *f)
{
    struct seg s;
    size_t i;

    for (i = 0; i < f->len; i++)
        g_digest = g_digest * 1099511628211u + f->data[i];
    if (f->data[ETH_TYPE + 1] == 6) {
        if (f->data[ARP_OP + 1] == 1)       /* 问 guest 的 MAC。它自己问一次，里面就有 */
            link_sim_push(&g_up, g_us, arp_request, sizeof(arp_request));
        return;
    }
    if (!frame_intact(f))
        return;
    memcpy(g_out[0].data, f->data, f->len);
    g_out[0].len = f->len;
    g_nr_out = 1;
    s = out_seg(0, "to the guest");
    CHECK(!(s.flags & RST), "the connection was reset");
    if (s.flags & RST)
        return;
    read_timestamp(&s);
    if (s.flags & SYN) {
        if (!g.established) {
            g.established = true;
            g.rcv_nxt = g.snd_una = g.snd_nxt = 1;
            g.snd_wnd = s.wnd;
            g.resend_at = NEVER;
        }
        guest_send(ACK, g.snd_nxt, 0);
    } else {
        take_ack(&s);
        if (s.len || s.flags & FIN)
            take_data(&s);
        else if (s.seq < g.rcv_nxt)
            guest_send(ACK, g.snd_nxt, 0);  /* 旧的序号：对方在问窗口 */
        if (!g.s->app_chunk)
            guest_app_reads();
    }
    guest_push();
}

/* ------------------------------------------------------------------ */
/* 一次传输                                                            */
/* ------------------------------------------------------------------ */

static bool to_link(void *opaque, const uint8_t *frame, size_t len,
                    const struct usernet_offload *todo)
{
    (void)opaque; (void)todo;
    link_sim_push(&g_down, g_us, frame, len);
    return true;
}

static uint64_t earliest(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* 时间走到下一件事，把到时候的都做了 */
static void step(void)
{
    uint64_t stack = usernet_deadline(g_un), next;
    const struct link_frame *f;

    next = earliest(link_sim_deadline(&g_up), link_sim_deadline(&g_down));
    next = earliest(next, earliest(g.resend_at, g.ack_at));
    next = earliest(next, g.read_at);
    if (stack != NEVER)
        next = earliest(next, stack * 1000);
    if (next > g_us)
        g_us = next;
    usernet_set_time(g_un, g_us / 1000);

    while ((f = link_sim_peek(&g_up, g_us)) != NULL) {
        input(f->data, f->len);
        link_sim_pop(&g_up);
        /* SYN 到了。host 马上连上，要下载的内容已经在那里等着读 */
        if (g_stream && g_stream->open && !g_stream->connected) {
            g_iss = g_stream->conn->iss;
            g_stream->in = g_content;
            g_stream->in_len = g.s->down;
            g_stream->in_eof = true;
            connected(0);
        }
    }
    while ((f = link_sim_peek(&g_down, g_us)) != NULL) {
        guest_receive(f);
        link_sim_pop(&g_down);
    }
    if (g.resend_at <= g_us)
        guest_go_back();
    if (g.ack_at <= g_us)
        guest_send(ACK, g.snd_nxt, 0);
    if (g.read_at <= g_us) {
        g.read_at = g_us + g.s->app_ms * 1000;
        guest_app_reads();
    }
    if (usernet_deadline(g_un) <= g_us / 1000)
        usernet_expire(g_un);
}

static bool finished(void)
{
    return g.established && g.rcv_nxt == g.s->down + 2 && g.snd_una == g.s->up + 2;
}

static void connect_guest(const struct scenario *s, unsigned seed)
{
    uint32_t i;

    usernet_destroy(g_un);
    g_stream = NULL;
    memset(&g, 0, sizeof(g));
    g.s = s;
    g.ack_at = NEVER;
    g.read_at = s->app_chunk ? 0 : NEVER;
    g_ops = fake_ops;
    g_ops.output = to_link;
    g_un = usernet_create("test", &g_ops, g_out);
    if (!g_un)
        exit(2);
    link_sim_init(&g_up, &s->link, 0, 0);
    link_sim_init(&g_down, &s->link, 1, 0);
    g_us = 1000000000ull + seed * 1234567ull;
    g_isn = 0xffffffff - seed * 7919 % MAX_BYTES;       /* 多数会在传输中绕回 0 */
    g_iss = (uint32_t)(g_us / 1000 * 250);
    g_digest = 14695981039346656037u;
    for (i = 0; i < s->down; i++)
        g_content[i] = byte_at(0, i);
    usernet_set_time(g_un, g_us / 1000);
    input(arp_request, sizeof(arp_request));
    g.snd_nxt = 0;
    guest_send(SYN, 0, 0);
    g.resend_at = g_us + 1000000 + 4 * s->link.delay_us;
}

/* 返回用了多少虚拟的毫秒 */
static uint64_t transfer(const struct scenario *s, unsigned seed, uint64_t limit_ms)
{
    uint64_t start_us, took;
    uint32_t i;

    connect_guest(s, seed);
    start_us = g_us;
    while (!finished() && g_us - start_us < limit_ms * 1000)
        step();
    took = (g_us - start_us) / 1000;
    CHECK(finished(), "seed %u: after %llu ms got %u of %u, sent %u of %u", seed,
          (unsigned long long)took, g.rcv_nxt, s->down + 2, g.snd_una, s->up + 2);
    CHECK_U64(g_stream ? g_stream->out_len : 0, s->up, "seed %u: bytes uploaded", seed);
    for (i = 0; g_stream && i < g_stream->out_len && g_stream->out[i] == byte_at(1, i); i++)
        ;
    CHECK_U64(i, s->up, "seed %u: first wrong byte of the upload", seed);
    /* 最后的 ACK 也可能丢，协议栈会再发 FIN，guest 再回答 */
    for (start_us = g_us; the_conn() && g_us - start_us < 300 * 1000000ull; )
        step();
    CHECK(!the_conn(), "seed %u: the connection is still in %s", seed, state());
    link_sim_destroy(&g_up);
    link_sim_destroy(&g_down);
    return took;
}

static uint64_t count(int c)
{
    return usernet_counter(g_un, c);
}

#define PERCENT  10000

static void case_good_link(void)
{
    const struct scenario s = {
        .down = 300000, .up = 200000, .sack = true, .ts = true, .buffer = 65535,
    };

    T_CASE("a link without faults: nothing is sent twice");
    transfer(&s, 1, 1000);
    CHECK_U64(count(USERNET_TCP_RETRANSMITTED), 0, "retransmitted without any loss");
    CHECK_U64(count(USERNET_TCP_RTO), 0, "timeouts without any loss");
}

/* 所有毛病一起来，选项和 guest 的缓冲轮流换 */
static void case_every_fault_at_once(void)
{
    static const uint32_t buffers[] = { 2920, 16384, 65535, 1 << 20 };
    uint64_t rtx = 0, early = 0, bad = 0, rto = 0, recovery = 0, probes = 0;
    unsigned seed;

    T_CASE("loss, duplicates, corruption and reordering together, every combination of options");
    for (seed = 0; seed < 192; seed++) {
        const struct scenario s = {
            .link = {
                .loss = (1 + seed % 5) * PERCENT, .duplicate = 1 * PERCENT,
                .corrupt = 1 * PERCENT, .reorder = seed % 3 * PERCENT, .delay_us = 10000,
                .rate = seed % 2 ? 20000000 : 0, .queue = 40, .seed = seed,
            },
            .down = 50000 + seed * 977, .up = 20000 + seed * 331,
            .sack = seed & 4, .ts = seed & 8, .delayed_ack = seed & 16,
            .buffer = buffers[seed / 32 % 4],
            .app_chunk = seed / 32 == 4 ? 8000 : 0, .app_ms = 30,
        };

        transfer(&s, seed, 300000);
        rtx += count(USERNET_TCP_RETRANSMITTED);
        early += count(USERNET_TCP_EARLY);
        bad += count(USERNET_TCP_BAD_CHECKSUM) + count(USERNET_IPV4_BAD_CHECKSUM);
        rto += count(USERNET_TCP_RTO);
        recovery += count(USERNET_TCP_RECOVERY);
        probes += count(USERNET_TCP_PROBE);
    }
    printf("       %llu retransmitted, %llu early, %llu bad checksums, %llu timeouts, "
           "%llu recoveries, %llu probes\n", (unsigned long long)rtx, (unsigned long long)early,
           (unsigned long long)bad, (unsigned long long)rto, (unsigned long long)recovery,
           (unsigned long long)probes);
    /* 每种机制都确实用到了 */
    CHECK(rtx && early && bad && rto && recovery && probes, "a mechanism was never used");
}

/* 一半的帧都丢：很慢，但是仍然正确 */
static void case_terrible_link(void)
{
    unsigned seed;

    T_CASE("a link that loses 40 percent");
    for (seed = 0; seed < 8; seed++) {
        const struct scenario s = {
            .link = { .loss = 40 * PERCENT, .delay_us = 5000, .seed = seed },
            .down = 20000, .up = 5000, .sack = seed & 1, .ts = seed & 2, .buffer = 65535,
        };

        transfer(&s, seed, 3600000);
    }
}

static void case_same_seed_same_result(void)
{
    const struct scenario s = {
        .link = { .loss = 3 * PERCENT, .duplicate = PERCENT, .corrupt = PERCENT,
                  .reorder = PERCENT, .delay_us = 10000, .seed = 5 },
        .down = 200000, .up = 50000, .sack = true, .ts = true, .buffer = 65535,
    };
    struct scenario t = s;
    uint64_t took, digest;

    T_CASE("the same seed gives the same frames");
    took = transfer(&s, 5, 300000);
    digest = g_digest;
    CHECK_U64(transfer(&s, 5, 300000), took, "time of the second run");
    CHECK_U64(g_digest, digest, "frames of the second run");
    t.link.seed = 6;
    transfer(&t, 5, 300000);
    CHECK(g_digest != digest, "another seed gives the same frames");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(120);
    case_good_link();
    case_every_fault_at_once();
    case_terrible_link();
    case_same_seed_same_result();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
