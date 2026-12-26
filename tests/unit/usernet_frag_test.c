/* tests/unit/usernet_frag_test.c — 用户态协议栈的 IPv4 分片：重组和产生
 *
 * 判据来源：RFC 791 3.2（分片的格式，哪几个字段认出同一个包）、RFC 815（什么时候齐了）、RFC 1122
 * 3.3.2（时限，以及超时要报告）。
 *
 * 重组有三种检查：几片的每一种到达次序；随机的分片（会重叠、重复、互相矛盾），和逐字节记账的
 * 模型对照；以及一条条列出的非法分片。齐了的包是一个 UDP 数据报，会原样交给 host 的 socket，内容
 * 从那里比较。
 */
#include "usernet_harness.h"

#define OUTSIDE    IPV4(192, 0, 2, 7)
#define DATA_MAX   65515            /* 65535 减去 20 字节的 IP 首部 */

/* 一个 IP 包的内容：UDP 首部（不带校验和）和后面的数据 */
static uint8_t g_msg[DATA_MAX + 8];

static void make_message(size_t len)
{
    size_t i;

    for (i = 0; i < sizeof(g_msg); i++)
        g_msg[i] = (uint8_t)(i * 7 + i / 256);
    memcpy(g_msg, "\x9c\x40\x27\x0f\0\0\0\0", 8);
    g_msg[4] = (uint8_t)(len >> 8);
    g_msg[5] = (uint8_t)len;
}

struct frag {
    uint16_t id;
    size_t   first, end;
    bool     more;
};

/* 从 data 里发出一片。第一片的 TTL 和别的不同 */
static void send_from(const uint8_t *data, struct frag f)
{
    static const uint8_t header[] = {
        0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 0x08, 0x00,
        0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x11,
        0x00, 0x00, 0x0a, 0x00, 0x02, 0x0f, 0xc0, 0x00, 0x02, 0x07,
    };

    BASE(header);
    memcpy(g_f + g_len, data + f.first, f.end - f.first);
    g_len += f.end - f.first;
    put16(IP_LEN, (uint16_t)(g_len - IP_HDR));
    put16(IP_ID, f.id);
    g_f[IP_HOPS] = f.first ? 3 : 7;
    put16(IP_FRAG, (uint16_t)(f.first / 8 | (f.more ? 0x2000 : 0)));
    fix_ip();
    input(g_f, g_len);
}

#define SEND(id, first, end, more)  send_from(g_msg, (struct frag){ id, first, end, more })

/* 上一片只是收下了 */
static void expect_kept(const char *what)
{
    expect_drop(-1, what);
    CHECK_U64(g_sent.nr + g_nr_out, 0, "%s: output", what);
}

static void expect_message(size_t len, const char *what)
{
    expect_sent(addr_v4(OUTSIDE), 9999, g_msg + 8, len - 8, what);
    CHECK_U64(delta(USERNET_FRAG_REASSEMBLED), 1, "%s: frag.reassembled", what);
}

static void start(void)
{
    fresh();
    INPUT(arp_request);
}

/* ------------------------------------------------------------------ */
/* 重组                                                                */
/* ------------------------------------------------------------------ */

/* 剩下的几片（left 里的位）按每一种次序发完，每走一条路都从头开始 */
static unsigned permute(const struct frag *f, int n, const int *order, int depth)
{
    unsigned total = 0;
    int next[8], i, k;

    if (depth == n) {
        for (k = 0; k < n - 1; k++) {
            send_from(g_msg, f[order[k]]);
            expect_kept("not complete");
        }
        send_from(g_msg, f[order[n - 1]]);
        expect_message(f[n - 1].end, "complete");
        return 1;
    }
    for (i = 0; i < n; i++) {
        for (k = 0; k < depth && order[k] != i; k++)
            next[k] = order[k];
        if (k < depth)
            continue;
        next[depth] = i;
        total += permute(f, n, next, depth + 1);
    }
    return total;
}

static void case_order(void)
{
    static const struct frag five[] = {
        { 1, 0, 8, true }, { 1, 8, 800, true }, { 1, 800, 2000, true }, { 1, 2000, 2008, true },
        { 1, 2008, 2021, false },
    };
    size_t i;

    T_CASE("reassembly: five fragments in each of the 120 orders");
    start();
    make_message(2021);
    CHECK_U64(permute(five, 5, NULL, 0), 120, "orders");

    T_CASE("reassembly: the whole packet has the TTL of the first fragment, and no DF");
    CHECK_U64(g_sent.d.ttl, 6, "TTL, the first fragment came last");
    make_message(100);
    SEND(9, 0, 48, true);
    SEND(9, 48, 100, false);
    expect_message(100, "in order");
    CHECK_U64(g_sent.d.ttl, 6, "TTL, the first fragment came first");
    CHECK(!g_sent.d.dont_fragment, "DF");

    T_CASE("reassembly: the longest packet possible");
    make_message(DATA_MAX);
    for (i = 0; i + 1480 < DATA_MAX; i += 1480) {
        SEND(2, i, i + 1480, true);
        expect_kept("not complete");
    }
    SEND(2, i, DATA_MAX, false);
    expect_message(DATA_MAX, "65535 bytes");

    T_CASE("reassembly: a repeated fragment does not matter");
    make_message(100);
    SEND(3, 0, 48, true);
    SEND(3, 0, 48, true);
    expect_kept("first one twice");
    SEND(3, 48, 100, false);
    expect_message(100, "complete");
    SEND(3, 48, 100, false);
    expect_kept("a late copy starts over");
}

/* 改动首部里的一个字节，就属于另一个包 */
static void case_key(void)
{
    static const struct { int off; uint8_t v; const char *what; } keys[] = {
        { IP_ID + 1, 9, "identification" },
        { IP_SRC + 3, 16, "source" },
        { IP_DST + 3, 8, "destination" },
        { IP_PROTO, 1, "protocol" },
    };
    size_t i;

    T_CASE("reassembly: identification, addresses and protocol tell packets apart");
    make_message(100);
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        start();
        SEND(1, 0, 48, true);
        SEND(1, 48, 100, false);
        expect_message(100, "all the same");
        SEND(1, 0, 48, true);
        /* 上一次输入留在 g_f 里的正是要改的那种帧 */
        memcpy(g_f + UDP_HDR, g_msg + 48, 52);
        g_len = UDP_HDR + 52;
        put16(IP_LEN, 72);
        put16(IP_FRAG, 6);
        g_f[keys[i].off] = keys[i].v;
        fix_ip();
        input(g_f, g_len);
        expect_kept(keys[i].what);
        SEND(1, 48, 100, false);
        expect_message(100, "completed by the right one");
    }
}

/* ------------------------------------------------------------------ */
/* 和模型对照                                                          */
/* ------------------------------------------------------------------ */

/* 逐字节记着收到了什么。空间小，重叠和矛盾才常见 */
#define MODEL_MAX  160

static struct {
    uint8_t data[MODEL_MAX], have[MODEL_MAX];
    size_t  total;                  /* 0 表示不知道 */
    size_t  at_least;               /* 从收到的几片看，总长度不会比这短 */
} g_model;

enum outcome { KEPT, COMPLETE, CONTRADICTION };

static enum outcome model_input(const uint8_t *data, const struct frag *f)
{
    size_t i;

    if (f->more ? g_model.total && f->end >= g_model.total
                : g_model.total ? f->end != g_model.total : f->end < g_model.at_least) {
        memset(&g_model, 0, sizeof(g_model));
        return CONTRADICTION;
    }
    memcpy(g_model.data + f->first, data + f->first, f->end - f->first);
    memset(g_model.have + f->first, 1, f->end - f->first);
    if (f->end + f->more > g_model.at_least)
        g_model.at_least = f->end + f->more;
    if (!f->more)
        g_model.total = f->end;
    for (i = 0; i < g_model.total && g_model.have[i]; i++)
        ;
    return g_model.total && i == g_model.total ? COMPLETE : KEPT;
}

static void case_random(void)
{
    unsigned seen[3] = { 0 }, round, step;
    uint8_t data[MODEL_MAX];

    T_CASE("reassembly: random fragments that overlap and contradict, against a model");
    srand(1);
    for (round = 0; round < 20000 && !t_fails; round++) {
        size_t total = 9 + (size_t)rand() % (MODEL_MAX - 8);

        start();
        memset(&g_model, 0, sizeof(g_model));
        for (step = 0; step < 40; step++) {
            struct frag f = { .id = (uint16_t)round };
            enum outcome want;
            size_t i;

            /* 每一片的内容都不同，重叠的地方就看得出留下的是哪一份 */
            for (i = 0; i < MODEL_MAX; i++)
                data[i] = (uint8_t)rand();
            memcpy(data, "\x9c\x40\x27\x0f\0\0\0\0", 8);
            data[5] = (uint8_t)total;
            f.first = (size_t)rand() % ((total + 7) / 8) * 8;
            f.end = f.first + 8 * (1 + (size_t)rand() % 6);
            f.more = f.end < total;
            if (!f.more)
                f.end = total;
            /* 说谎的一片。从 0 开始又没有后续的不是分片，是一个完整的包 */
            if (rand() % 100 == 0 && f.end > f.first + 8 && (f.first || !f.more)) {
                f.more = !f.more;
                f.end = f.first + 8;
            }
            want = model_input(data, &f);
            send_from(data, f);
            seen[want]++;
            /* 说谎的末尾被当真时，拼出来的比 UDP 首部说的短 */
            expect_drop(want == CONTRADICTION ? USERNET_FRAG_BAD :
                        want == COMPLETE && g_model.total != total ? USERNET_UDP_BAD_LENGTH : -1,
                        "random");
            CHECK_U64(g_sent.nr, want == COMPLETE && g_model.total == total, "delivered");
            if (want == COMPLETE && g_sent.nr)
                CHECK(g_sent.d.len == total - 8 &&
                      !memcmp(g_sent.data, g_model.data + 8, total - 8), "content");
            if (want != KEPT)
                break;
        }
    }
    CHECK(seen[COMPLETE] > 10000 && seen[CONTRADICTION] > 100 && seen[KEPT] > 50000,
          "%u complete, %u contradictions, %u kept", seen[COMPLETE], seen[CONTRADICTION],
          seen[KEPT]);
}

/* ------------------------------------------------------------------ */
/* 非法的分片                                                          */
/* ------------------------------------------------------------------ */

static void case_bad(void)
{
    T_CASE("reassembly: a fragment that cannot be part of a packet is dropped");
    start();
    make_message(100);
    SEND(1, 0, 48, true);
    SEND(1, 48, 48, true);
    expect_dropped(USERNET_FRAG_BAD, "empty");
    SEND(1, 48, 95, true);
    expect_dropped(USERNET_FRAG_BAD, "47 bytes and more to follow");
    SEND(1, 48, 92, true);
    expect_dropped(USERNET_FRAG_BAD, "44 bytes and more to follow");
    SEND(1, 65512, DATA_MAX + 1, false);
    expect_dropped(USERNET_FRAG_BAD, "ends at 65516");
    SEND(1, 48, 100, false);
    expect_message(100, "the packet itself is not harmed");

    /* 第二个“最后一片”如果被接受，两者之间没有写过的内存就会作为内容交出去 */
    T_CASE("reassembly: two different ends void the packet");
    SEND(2, 48, 100, false);
    SEND(2, 200, 208, false);
    expect_dropped(USERNET_FRAG_BAD, "a later end");
    SEND(3, 200, 208, false);
    SEND(3, 48, 100, false);
    expect_dropped(USERNET_FRAG_BAD, "an earlier end");

    T_CASE("reassembly: data beyond the end voids the packet");
    SEND(4, 48, 100, false);
    SEND(4, 104, 112, true);
    expect_dropped(USERNET_FRAG_BAD, "after the end is known");
    SEND(5, 104, 112, true);
    SEND(5, 48, 100, false);
    expect_dropped(USERNET_FRAG_BAD, "before the end is known");
    SEND(6, 48, 96, true);
    SEND(6, 48, 96, false);
    expect_dropped(USERNET_FRAG_BAD, "more was to follow, but there is nothing");
}

static void case_timeout(void)
{
    T_CASE("reassembly: given up 60 seconds after the first arrival, the sender is told");
    start();
    make_message(100);
    SEND(1, 0, 48, true);
    CHECK_U64(usernet_deadline(g_un), START_MS + 60000, "deadline");
    usernet_set_time(g_un, START_MS + 59999);
    INPUT(arp_request);             /* 否则 guest 的地址同时到期，会多问一次 */
    SEND(1, 0, 48, true);
    CHECK_U64(usernet_deadline(g_un), START_MS + 60000, "a later fragment does not extend it");
    begin();
    usernet_expire(g_un);
    CHECK_U64(g_nr_out + delta(USERNET_FRAG_TIMEOUT), 0, "a moment before");
    usernet_set_time(g_un, START_MS + 60000);
    begin();
    usernet_expire(g_un);
    expect_drop(USERNET_FRAG_TIMEOUT, "expired");
    CHECK_U64(g_nr_out, 1, "messages");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR, "\x0b\1", 2), "time exceeded, reassembly");
    CHECK_U64(ref_checksum(g_out[0].data + ICMP_HDR, 8 + 20 + 48), 0, "ICMP checksum");
    CHECK(!memcmp(g_out[0].data + ICMP_HDR + 8 + 20, g_msg, 48), "quotes the first fragment");
    CHECK_U64(ref_checksum(g_out[0].data + ICMP_HDR + 8, 20), 0, "with a valid header");
    CHECK_U64(usernet_deadline(g_un), UINT64_MAX, "nothing left to wait for");

    T_CASE("reassembly: without the first fragment nobody is told");
    SEND(2, 48, 100, false);
    usernet_set_time(g_un, START_MS + 120000);
    begin();
    usernet_expire(g_un);
    expect_dropped(USERNET_FRAG_TIMEOUT, "expired");
}

static void case_limit(void)
{
    unsigned i;

    T_CASE("reassembly: one packet too many replaces the oldest");
    start();
    make_message(100);
    for (i = 0; i < REASM_TABLE_SIZE; i++) {
        usernet_set_time(g_un, START_MS + i);
        SEND((uint16_t)i, 0, 48, true);
        expect_kept("room");
    }
    usernet_set_time(g_un, START_MS + 100);
    SEND(100, 0, 48, true);
    expect_dropped(USERNET_FRAG_EVICTED, "one too many");
    SEND(1, 48, 100, false);
    expect_message(100, "the second oldest is still there");
    SEND(0, 48, 100, false);
    expect_kept("the oldest is gone, this starts anew");
}

/* ------------------------------------------------------------------ */
/* 产生                                                                */
/* ------------------------------------------------------------------ */

/* 检查输出的分片，拼起来放进 whole，返回总长度 */
static size_t join_output(uint8_t *whole, const char *what)
{
    size_t len = 0;
    unsigned i;

    for (i = 0; i < g_nr_out && i < MAX_OUT; i++) {
        const uint8_t *ip = g_out[i].data + IP_HDR;
        unsigned frag = (unsigned)ip[6] << 8 | ip[7], total = (unsigned)ip[2] << 8 | ip[3];
        bool last = i == g_nr_out - 1;

        CHECK(total <= 1500, "%s: fragment %u has %u bytes", what, i, total);
        CHECK_U64(ref_checksum(ip, 20), 0, "%s: header checksum of %u", what, i);
        CHECK(!memcmp(ip + 4, g_out[0].data + IP_ID, 2), "%s: identification of %u", what, i);
        CHECK_U64(frag, len / 8 | (last ? 0u : 0x2000u), "%s: position of %u", what, i);
        CHECK(last || (total - 20) % 8 == 0, "%s: length of %u", what, i);
        memcpy(whole + len, ip + 20, total - 20);
        len += total - 20;
    }
    return len;
}

static void host_sends(struct usernet_socket *s, size_t len)
{
    begin();
    usernet_flow_input(g_un, s->flow, &(struct usernet_dgram){
        .addr = addr_v4(OUTSIDE), .port = 9999, .data = g_msg, .len = len });
}

static void case_output(void)
{
    static uint8_t whole[DATA_MAX + 1480], pseudo[12];
    static const struct { size_t len; unsigned frames; } sizes[] = {
        { 1472, 1 }, { 1473, 2 }, { 2952, 2 }, { 2953, 3 }, { 65507, 45 },
    };
    uint16_t id = 0;
    size_t i, len;

    T_CASE("fragmentation: a datagram longer than the MTU is cut, the checksum covers all of it");
    start();
    make_message(100);
    SEND(1, 0, 48, true);
    SEND(1, 48, 100, false);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        host_sends(g_sent.sock, sizes[i].len);
        expect_drop(-1, "from the host");
        CHECK_U64(g_nr_out, sizes[i].frames, "%zu bytes: frames", sizes[i].len);
        if (sizes[i].frames == 1) {
            CHECK_U64(g_out[0].data[IP_FRAG], 0x40, "one packet, DF");
            continue;
        }
        len = join_output(whole, "output");
        CHECK_U64(len, sizes[i].len + 8, "length");
        CHECK(!memcmp(whole + 8, g_msg, sizes[i].len), "content");
        memcpy(pseudo, g_out[0].data + IP_SRC, 8);
        pseudo[9] = 17;
        pseudo[10] = (uint8_t)(len >> 8);
        pseudo[11] = (uint8_t)len;
        CHECK_U64(ref_sum(ref_sum(0, pseudo, 12), whole, len), 0xffff, "UDP checksum");
        CHECK(i < 2 || id != (g_out[0].data[IP_ID] << 8 | g_out[0].data[IP_ID + 1]),
              "each packet has its own identification");
        id = (uint16_t)(g_out[0].data[IP_ID] << 8 | g_out[0].data[IP_ID + 1]);
    }

    T_CASE("fragmentation: a long ping of the gateway comes back whole");
    memset(g_msg, 0, 8);
    g_msg[0] = 8;
    len = ref_checksum(g_msg, 4008);
    g_msg[2] = (uint8_t)(len >> 8);
    g_msg[3] = (uint8_t)len;
    for (i = 0; i < 4008; i += 1480) {
        SEND(9, i, i + 1480 < 4008 ? i + 1480 : 4008, i + 1480 < 4008);
        g_f[IP_PROTO] = 1;
        memcpy(g_f + IP_DST, "\x0a\0\2\2", 4);
        fix_ip();
        input(g_f, g_len);
    }
    CHECK_U64(join_output(whole, "ping"), 4008, "length");
    CHECK(whole[0] == 0 && !memcmp(whole + 8, g_msg + 8, 4000), "echo reply with the same data");
    CHECK_U64(ref_checksum(whole, 4008), 0, "checksum");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    if (argc > 1 && !strcmp(argv[1], "-v"))
        vmm_log_level = 3;
    /* 只兜死循环，正常不到一秒 */
    T_HANG_GUARD(60);
    case_order();
    case_key();
    case_random();
    case_bad();
    case_timeout();
    case_limit();
    case_output();
    usernet_destroy(g_un);
    return T_SUMMARY();
}
