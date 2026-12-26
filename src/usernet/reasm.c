/* src/usernet/reasm.c — 把分片拼回一个 IP 包（RFC 791 3.2、RFC 815、RFC 1122 3.3.2）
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
 */
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <linux/icmp.h>
#include <linux/ip.h>

#include "usernet/stack.h"

#define IP_MF          0x2000
#define IP_OFFSET      0x1fff

/* 从第一片到达算起。RFC 1122 建议 60 到 120 秒之间的固定值 */
#define REASM_TIMEOUT_MS  60000

/* 缺少的一段 [first, end)，记录就放在缓冲的 first 处。除了最后一片，每片都从 8 的倍数开始、到 8
 * 的倍数为止，所以洞至少有 8 个字节，也对齐到 8 */
struct hole {
    uint16_t first;
    uint16_t end;               /* FOREVER 表示还不知道到哪里为止 */
    uint16_t next;              /* 下一个洞的 first，或者 NO_HOLE */
};

#define FOREVER   UINT16_MAX    /* 比任何一片的末尾都大 */
#define NO_HOLE   UINT16_MAX    /* 不是 8 的倍数，不会和真的位置混淆 */

struct reasm {
    /* 这四项相同的分片属于同一个包（RFC 791 3.2） */
    uint32_t src, dst;
    uint16_t id;
    uint8_t  protocol;

    uint8_t  ttl;               /* 第一片的 */
    uint16_t first_len;         /* 第一片有多长，0 表示还没有收到 */
    uint16_t total;             /* 内容的总长度，由最后一片得知，0 表示还不知道 */
    uint16_t min_total;         /* 从收到的几片看，总长度不会比这短 */
    uint16_t first_hole;        /* 第一个洞的 first，或者 NO_HOLE */
    uint64_t deadline_ms;
    /* 拼好的包，首部在交出去的时候才写。data 比最长的内容多出来的部分，用来放没有尽头的那个洞 */
    _Alignas(8) uint8_t pad[4];
    struct iphdr hdr;
    uint8_t  data[UN_IP_DATA_MAX + sizeof(struct hole)];
};

_Static_assert(offsetof(struct reasm, data) % 8 == 0, "holes are aligned");
_Static_assert(offsetof(struct reasm, data) == offsetof(struct reasm, hdr) + sizeof(struct iphdr),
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

/* 这一片和已经收到的对总长度的说法一致吗 */
static bool consistent(const struct reasm *r, uint16_t end, bool more)
{
    if (more)
        return !r->total || end < r->total;
    return r->total ? end == r->total : end >= r->min_total;
}

/* 作为一个完整的包，内容是 data 的前 len 个字节。frag 是首部里的标志 */
static struct ipv4_info reasm_packet(struct reasm *r, uint16_t len, uint16_t frag)
{
    r->hdr = (struct iphdr){
        .version = 4,
        .ihl = sizeof(r->hdr) / 4,
        .tot_len = htons((uint16_t)(sizeof(r->hdr) + len)),
        .id = htons(r->id),
        .frag_off = htons(frag),
        .ttl = r->ttl,
        .protocol = r->protocol,
        .saddr = htonl(r->src),
        .daddr = htonl(r->dst),
    };
    r->hdr.check = un_checksum(&r->hdr, sizeof(r->hdr));
    return (struct ipv4_info){
        .src = r->src,
        .dst = r->dst,
        .protocol = r->protocol,
        .ttl = r->ttl,
        .packet = { .data = (const uint8_t *)&r->hdr, .len = sizeof(r->hdr) + len },
    };
}

/* ------------------------------------------------------------------ */
/* 正在拼的包                                                          */
/* ------------------------------------------------------------------ */

static void reasm_free(struct usernet *un, size_t i)
{
    free(un->reasm[i]);
    un->reasm[i] = NULL;
}

/* 这一片所属的包在表里的位置，没有就是 REASM_TABLE_SIZE */
static size_t reasm_find(const struct usernet *un, const struct iphdr *ip)
{
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++) {
        const struct reasm *r = un->reasm[i];

        if (r && r->src == ntohl(ip->saddr) && r->dst == ntohl(ip->daddr) &&
            r->id == ntohs(ip->id) && r->protocol == ip->protocol)
            break;
    }
    return i;
}

/* 开始拼一个新的包，返回它的位置。满了就放弃最早开始的：它最可能是缺了一片，再也等不到 */
static size_t reasm_new(struct usernet *un, const struct iphdr *ip)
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
    r->src = ntohl(ip->saddr);
    r->dst = ntohl(ip->daddr);
    r->id = ntohs(ip->id);
    r->protocol = ip->protocol;
    r->ttl = r->first_len = r->total = r->min_total = 0;
    r->deadline_ms = un->now_ms + REASM_TIMEOUT_MS;
    r->first_hole = 0;
    *hole_at(r, 0) = (struct hole){ 0, FOREVER, NO_HOLE };
    un->reasm[slot] = r;
    return slot;
}

void un_reasm_input(struct usernet *un, struct rx_pkt p, const struct iphdr *ip)
{
    uint16_t frag = ntohs(ip->frag_off);
    bool more = frag & IP_MF;
    size_t first = (frag & IP_OFFSET) * 8u, end = first + p.len, i;
    struct ipv4_info info;
    struct reasm *r;

    if (!p.len || end > UN_IP_DATA_MAX || (more && p.len % 8)) {
        un_drop(un, FRAG_BAD, "bytes %zu to %zu, %s", first, end, more ? "more follow" : "last");
        return;
    }
    un->counters[USERNET_FRAG_RX]++;
    i = reasm_find(un, ip);
    if (i == REASM_TABLE_SIZE)
        i = reasm_new(un, ip);
    if (i == REASM_TABLE_SIZE) {
        un_drop(un, FRAG_EVICTED, "out of memory");
        return;
    }
    r = un->reasm[i];
    if (!consistent(r, (uint16_t)end, more)) {
        un_drop(un, FRAG_BAD, "bytes %zu to %zu contradict the length", first, end);
        reasm_free(un, i);
        return;
    }
    /* 先改洞的记录再拷数据：要填的洞的记录可能就在数据要去的地方。剩下的洞都在这一片之外 */
    fill_holes(r, (uint16_t)first, (uint16_t)end, more);
    memcpy(r->data + first, p.data, p.len);
    if (end + more > r->min_total)
        r->min_total = (uint16_t)(end + more);
    if (!more)
        r->total = (uint16_t)end;
    if (!first) {
        r->first_len = (uint16_t)end;
        r->ttl = ip->ttl;
    }
    if (r->first_hole != NO_HOLE)
        return;
    un->reasm[i] = NULL;
    un->counters[USERNET_FRAG_REASSEMBLED]++;
    info = reasm_packet(r, r->total, 0);
    un_ipv4_deliver(un, (struct rx_pkt){ .data = r->data, .len = r->total }, &info);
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
    struct ipv4_info info;
    size_t i;

    for (i = 0; i < REASM_TABLE_SIZE; i++) {
        struct reasm *r = un->reasm[i];

        if (!r || r->deadline_ms > un->now_ms)
            continue;
        un_drop(un, FRAG_TIMEOUT, "from " IPV4_FMT, IPV4_ARG(r->src));
        /* 发送者的内核要从第一片里的端口认出是哪个 socket 发的，没有第一片就不报告 */
        if (r->first_len) {
            info = reasm_packet(r, r->first_len, IP_MF);
            un_icmp_error(un, &info, ICMP_TIME_EXCEEDED, ICMP_EXC_FRAGTIME, 0);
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
