/* src/usernet/reasm.c — 把分片拼回一个 IP 包（RFC 791 3.2、RFC 815、RFC 1122 3.3.2、RFC 8200 4.5）
 *
 * 分片可以按任何次序到，可以重复，也可以永远缺一片。每个正在拼的包有一块放得下最长 IP 包的
 * 缓冲，收到一片就拷到它的位置上；难的是知道什么时候齐了。这里用 RFC 815 的办法：记着还缺哪些
 * 段（洞），一开始只有一个从 0 到无穷远的洞，每来一片就把洞填小、切开或去掉，一个洞都不剩就齐
 * 了。洞的记录写在缓冲里洞自己的位置上，那里反正还没有数据，所以不管切成多少片都不用另外分配
 * 内存。
 *
 * 分片的偏移、长度和次序完全由 guest 决定，有三条防线：
 *   越界      一片的末尾超出一个 IP 包可能的长度，就丢掉它
 *   泄漏      最后一片决定总长度。之后再有别的说法，或者有数据在总长度之外，这个包整个作废，
 *             否则会把没有写过的缓冲当成内容交出去
 *   耗尽内存  同时拼的包数固定，每个有时限
 *
 * 两种 IP 的办法一样，差别只在哪几项相同才算同一个包，以及重叠的分片怎么办。
 */
#include <stdlib.h>
#include <string.h>

#include "usernet/stack.h"

/* 从第一片到达算起。IPv6 规定 60 秒，IPv4 建议 60 到 120 秒之间的固定值 */
#define REASM_TIMEOUT_MS  60000

/* 缺少的一段 [first, end)，记录就放在缓冲的 first 处。除了最后一片，每片都从 8 的倍数开始、到 8
 * 的倍数为止，所以洞至少有 8 个字节，也对齐到 8 */
struct hole {
    uint16_t first;
    uint16_t end;               /* FOREVER 表示还不知道到哪里为止 */
    uint16_t next;              /* 下一个洞的 first，或者 NO_HOLE */
};

#define FOREVER   UINT16_MAX    /* 没有哪一片的末尾比它大 */
#define NO_HOLE   UINT16_MAX    /* 不是 8 的倍数，不会和真的位置混淆 */

struct reasm {
    struct in6_addr src, dst;
    uint32_t id;
    uint8_t  protocol;          /* 第一片里写的 */
    uint8_t  ttl;               /* 同上 */
    uint16_t first_len;         /* 第一片有多长，0 表示还没有收到 */
    uint16_t total;             /* 内容的总长度，由最后一片得知，0 表示还不知道 */
    uint16_t min_total;         /* 从收到的几片看，总长度不会比这短 */
    uint16_t first_hole;        /* 第一个洞的 first，或者 NO_HOLE */
    uint64_t deadline_ms;
    /* 拼好的包。首部在交出去的时候才写，紧挨着内容，所以短的首部前面空着。data 放得下两种 IP 里
     * 最长的内容，没有尽头的那个洞再靠后也在它里面 */
    _Alignas(8) uint8_t hdr[IPV6_HEADER_LEN];
    uint8_t  data[UINT16_MAX + 1];
};

_Static_assert(offsetof(struct reasm, data) % 8 == 0, "holes are aligned");
_Static_assert(offsetof(struct reasm, data) == offsetof(struct reasm, hdr) + IPV6_HEADER_LEN,
               "the content follows the header");

static struct hole *hole_at(struct reasm *r, uint16_t first)
{
    return (struct hole *)(r->data + first);
}

/* 从洞里去掉 [first, end)，more 表示后面还有分片。RFC 815 第 3 节的八个步骤 */
static void fill_holes(struct reasm *r, uint16_t first, uint16_t end, bool more)
{
    uint16_t *link = &r->first_hole;

    while (*link != NO_HOLE) {
        struct hole *h = hole_at(r, *link), old = *h;

        if (first >= old.end || end <= old.first) {
            link = &h->next;
            continue;
        }
        *link = old.next;
        if (first > old.first) {        /* 前面还缺一段 */
            *h = (struct hole){ old.first, first, old.next };
            *link = old.first;
            link = &h->next;
        }
        if (end < old.end && more) {    /* 后面还缺一段 */
            struct hole *tail = hole_at(r, end);

            *tail = (struct hole){ end, old.end, old.next };
            *link = end;
            link = &tail->next;
        }
    }
}

/* [first, end) 是不是一个字节都还没有收到 */
static bool all_missing(struct reasm *r, uint16_t first, uint16_t end)
{
    uint16_t at;

    for (at = r->first_hole; at != NO_HOLE; at = hole_at(r, at)->next)
        if (first >= hole_at(r, at)->first && end <= hole_at(r, at)->end)
            return true;
    return false;
}

/* 这一片和已经收到的对总长度的说法一致吗 */
static bool consistent(const struct reasm *r, uint16_t end, bool more)
{
    if (more)
        return !r->total || end < r->total;
    return r->total ? end == r->total : end >= r->min_total;
}

/* 作为一个包，内容是 data 的前 len 个字节。frag 是 IPv4 首部里的标志 */
static struct ip_info reasm_packet(struct reasm *r, uint16_t len, uint16_t frag)
{
    size_t hdr_len = un_ip_header_len(r->dst);
    uint8_t *hdr = r->hdr + sizeof(r->hdr) - hdr_len;
    struct ip_info ip = {
        .src = r->src,
        .dst = r->dst,
        .protocol = r->protocol,
        .ttl = r->ttl,
        .protocol_at = addr_is_v4(r->dst) ? IPV4_PROTOCOL_AT : IPV6_NEXT_HEADER_AT,
        .packet = { .data = hdr, .len = hdr_len + len },
    };

    if (addr_is_v4(r->dst))
        un_ipv4_fill(hdr, &ip, (uint16_t)r->id, frag, len);
    else
        un_ipv6_fill(hdr, &ip, len);
    return ip;
}

/* ------------------------------------------------------------------ */
/* 正在拼的包                                                          */
/* ------------------------------------------------------------------ */

static void reasm_free(struct usernet *un, size_t i)
{
    free(un->reasm[i]);
    un->reasm[i] = NULL;
}

/* 这一片所属的包在表里的位置，没有就是 REASM_TABLE_SIZE。IPv4 还要求协议相同（RFC 791 3.2），IPv6 不看
 * 它（RFC 8200 4.5） */
static size_t reasm_find(const struct usernet *un, const struct ip_fragment *f)
{
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++) {
        const struct reasm *r = un->reasm[i];

        if (r && addr_equal(r->src, f->ip.src) && addr_equal(r->dst, f->ip.dst) &&
            r->id == f->id && (!addr_is_v4(r->dst) || r->protocol == f->ip.protocol))
            break;
    }
    return i;
}

/* 开始拼一个新的包，返回它的位置。满了就放弃最早开始的：它最可能是缺了一片，再也等不到 */
static size_t reasm_new(struct usernet *un, const struct ip_fragment *f)
{
    size_t i, slot = 0;
    struct reasm *r;

    for (i = 0; i < REASM_TABLE_SIZE && un->reasm[slot]; i++)
        if (!un->reasm[i] || un->reasm[i]->deadline_ms < un->reasm[slot]->deadline_ms)
            slot = i;
    if (un->reasm[slot]) {
        un_drop(un, FRAG_EVICTED, "%d packets are incomplete", REASM_TABLE_SIZE);
        reasm_free(un, slot);
    }
    r = malloc(sizeof(*r));
    if (!r)
        return REASM_TABLE_SIZE;
    r->src = f->ip.src;
    r->dst = f->ip.dst;
    r->id = f->id;
    r->protocol = f->ip.protocol;
    r->ttl = r->first_len = r->total = r->min_total = 0;
    r->deadline_ms = un->now_ms + REASM_TIMEOUT_MS;
    r->first_hole = 0;
    *hole_at(r, 0) = (struct hole){ 0, FOREVER, NO_HOLE };
    un->reasm[slot] = r;
    return slot;
}

/* 只看这一片自己，它的位置和长度可能吗 */
static bool fragment_ok(struct usernet *un, const struct rx_pkt *p, const struct ip_fragment *f)
{
    size_t end = f->first + p->len;
    bool uneven = f->more && p->len % 8, too_long = end > un_ip_data_max(f->ip.dst);

    if (p->len && !uneven && !too_long)
        return true;
    un_drop(un, FRAG_BAD, "bytes %zu to %zu, %s", f->first, end, f->more ? "more follow" : "last");
    /* RFC 8200 4.5 要求说出是哪个字段不对。IPv4 没有这个要求 */
    if (!addr_is_v4(f->ip.dst) && (uneven || too_long))
        un_ip_error(un, &f->ip, UN_ERR_HEADER, uneven ? IPV6_LENGTH_AT : f->first_at);
    return false;
}

void un_reasm_input(struct usernet *un, struct rx_pkt p, const struct ip_fragment *f)
{
    size_t end = f->first + p.len, i;
    struct ip_info info;
    struct reasm *r;

    if (!fragment_ok(un, &p, f))
        return;
    un->counters[USERNET_FRAG_RX]++;
    i = reasm_find(un, f);
    if (i == REASM_TABLE_SIZE)
        i = reasm_new(un, f);
    if (i == REASM_TABLE_SIZE) {
        un_drop(un, FRAG_EVICTED, "out of memory");
        return;
    }
    r = un->reasm[i];
    /* IPv4 允许重叠，后来的盖住先来的。IPv6 不允许：正常的发送者不会这样发，而防火墙只看过第一片里的端口
     * 号，后面的一片却能把它改掉，所以整个包都不要了 */
    if (!consistent(r, (uint16_t)end, f->more) ||
        (!addr_is_v4(r->dst) && !all_missing(r, (uint16_t)f->first, (uint16_t)end))) {
        un_drop(un, FRAG_BAD, "bytes %zu to %zu contradict the others", f->first, end);
        reasm_free(un, i);
        return;
    }
    /* 先改洞的记录再拷数据：要填的洞的记录可能就在数据要去的地方。剩下的洞都在这一片之外 */
    fill_holes(r, (uint16_t)f->first, (uint16_t)end, f->more);
    memcpy(r->data + f->first, p.data, p.len);
    if (end + f->more > r->min_total)
        r->min_total = (uint16_t)(end + f->more);
    if (!f->more)
        r->total = (uint16_t)end;
    if (!f->first) {
        r->first_len = (uint16_t)end;
        r->ttl = f->ip.ttl;
        r->protocol = f->ip.protocol;
    }
    if (r->first_hole != NO_HOLE)
        return;
    un->reasm[i] = NULL;
    un->counters[USERNET_FRAG_REASSEMBLED]++;
    info = reasm_packet(r, r->total, 0);
    un_ip_reassembled(un, (struct rx_pkt){ .data = r->data, .len = r->total }, &info);
    free(r);
}

/* ------------------------------------------------------------------ */
/* 时限                                                                */
/* ------------------------------------------------------------------ */

uint64_t un_reasm_deadline(const struct usernet *un)
{
    uint64_t d = UINT64_MAX;
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++)
        if (un->reasm[i] && un->reasm[i]->deadline_ms < d)
            d = un->reasm[i]->deadline_ms;
    return d;
}

void un_reasm_expire(struct usernet *un)
{
    struct ip_info info;
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++) {
        struct reasm *r = un->reasm[i];

        if (!r || r->deadline_ms > un->now_ms)
            continue;
        un_drop(un, FRAG_TIMEOUT, "from %s", ADDR_TEXT(r->src));
        /* 发送者的内核要从第一片里的端口认出是哪个 socket 发的，没有第一片就不报告 */
        if (r->first_len) {
            info = reasm_packet(r, r->first_len, IPV4_MF);
            un_ip_error(un, &info, UN_ERR_REASSEMBLY, 0);
        }
        reasm_free(un, i);
    }
}

void un_reasm_destroy(struct usernet *un)
{
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++)
        reasm_free(un, i);
}
