/* src/usernet/neigh.c — 从 IP 地址找到 MAC 地址的表
 *
 * 怎么去问，两种 IP 不同：IPv4 用 ARP（arp.c），IPv6 用邻居发现（ndp.c）。什么时候问、答案能用多久、
 * 等着的包怎么办，是一样的，都在这里。
 *
 * guest 发第一个 IP 包之前一定先问过网关的地址，从那个请求里就学到了它的。要主动去问的是：外面先来
 * 联系它，它手工写死了网关的 MAC，或者表项过期。
 *
 * 表里没有定时器：过期与否在用到的时候按时间判断。
 */
#include <string.h>

#include "usernet/stack.h"

/* 表项多久没有更新就要重新问。guest 换了网卡地址又没有广播时，靠它纠正；RFC 1122 2.3.2.1
 * 建议一分钟左右，RFC 4861 是半分钟 */
#define NEIGH_LIFETIME_MS       60000
/* 重新问的时候，旧的地址继续用，直到问了这么久还没有回答，因为它多半没有变。立刻停用的话，一个包
 * 分成的几片里只有最后一片会等到回答，前面的都丢了，整个包就白发了 */
#define NEIGH_GIVE_UP_MS        5000

struct neigh_entry *un_neigh_find(struct usernet *un, struct in6_addr ip)
{
    size_t i;

    for (i = 0; i < NEIGH_TABLE_SIZE; i++)
        if (addr_equal(un->neigh[i].ip, ip))
            return &un->neigh[i];
    return NULL;
}

/* 这一项上次有动静的时间 */
static uint64_t last_used(const struct neigh_entry *e)
{
    return e->updated_ms > e->requested_ms ? e->updated_ms : e->requested_ms;
}

/* 为 ip 准备一个新表项：用空的，没有就顶掉最久没有动静的 */
static struct neigh_entry *neigh_new(struct usernet *un, struct in6_addr ip)
{
    struct neigh_entry *e = &un->neigh[0];
    size_t i;

    for (i = 0; i < NEIGH_TABLE_SIZE && !addr_is_none(e->ip); i++)
        if (addr_is_none(un->neigh[i].ip) || last_used(&un->neigh[i]) < last_used(e))
            e = &un->neigh[i];
    if (e->has_waiting)
        un_drop(un, NEIGH_UNRESOLVED, "table full, forgetting %s", ADDR_TEXT(e->ip));
    e->ip = ip;
    e->resolved = e->requested = e->has_waiting = false;
    e->updated_ms = e->requested_ms = 0;
    return e;
}

static bool send_to(struct usernet *un, const struct neigh_entry *e, struct tx_pkt *p)
{
    return un_eth_output(un, p, e->mac, addr_is_v4(e->ip) ? ETH_P_IP : ETH_P_IPV6);
}

void un_neigh_learn(struct usernet *un, struct in6_addr ip, const uint8_t mac[ETH_ALEN],
                    bool create)
{
    struct neigh_entry *e = un_neigh_find(un, ip);

    if (!e && !create)
        return;
    if (!e)
        e = neigh_new(un, ip);
    memmove(e->mac, mac, ETH_ALEN);     /* mac 可能就是 e 里的 */
    e->resolved = true;
    e->requested = false;
    e->updated_ms = un->now_ms;
    if (e->has_waiting) {
        e->has_waiting = false;
        send_to(un, e, &e->waiting);
    }
}

/* 每个地址只留最新的一个包（RFC 1122 2.3.2.2、RFC 4861 7.2.2）。留得更多没有好处：上层会重发 */
static void neigh_wait(struct usernet *un, struct neigh_entry *e, const struct tx_pkt *p)
{
    if (e->has_waiting)
        un_drop(un, NEIGH_UNRESOLVED, "a newer packet to %s waits", ADDR_TEXT(e->ip));
    tx_init(&e->waiting);
    memcpy(tx_append(&e->waiting, p->len), p->data, p->len);
    e->has_waiting = true;
}

/* 找到 dst 的表项，没有就加一个，并且看看它的 MAC 还能不能用：问了很久没有回答的不能 */
static struct neigh_entry *neigh_lookup(struct usernet *un, struct in6_addr dst)
{
    struct neigh_entry *e = un_neigh_find(un, dst);

    if (!e)
        e = neigh_new(un, dst);
    if (e->resolved && e->requested && un->now_ms - e->asked_ms >= NEIGH_GIVE_UP_MS)
        e->resolved = false;
    return e;
}

/* 不知道 MAC，或者知道得太久了，就问一次。太频繁的话等下一次 */
static void neigh_refresh(struct usernet *un, struct neigh_entry *e)
{
    if (e->resolved && un->now_ms - e->updated_ms < NEIGH_LIFETIME_MS)
        return;
    if (e->requested && un->now_ms - e->requested_ms < NEIGH_ASK_EVERY_MS)
        return;
    /* 上次没有问到，而且已经很久没有人再问，这是重新开始 */
    if (!e->requested || (!e->resolved && un->now_ms - e->requested_ms >= NEIGH_GIVE_UP_MS))
        e->asked_ms = un->now_ms;
    e->requested = true;
    e->requested_ms = un->now_ms;
    if (addr_is_v4(e->ip))
        un_arp_ask(un, e->ip);
    else
        un_ndp_ask(un, e->ip, e->resolved ? e->mac : NULL);
}

bool un_neigh_output(struct usernet *un, struct tx_pkt *p, struct in6_addr dst)
{
    struct neigh_entry *e = neigh_lookup(un, dst);
    bool sent = false;

    if (e->resolved)
        sent = send_to(un, e, p);
    else
        neigh_wait(un, e, p);
    neigh_refresh(un, e);
    return sent;
}

bool un_neigh_ready(struct usernet *un, struct in6_addr dst)
{
    struct neigh_entry *e = neigh_lookup(un, dst);

    if (!e->resolved)
        neigh_refresh(un, e);
    return e->resolved;
}

bool un_neigh_failed(struct usernet *un, struct in6_addr dst)
{
    const struct neigh_entry *e = neigh_lookup(un, dst);

    return !e->resolved && e->requested && un->now_ms - e->asked_ms >= NEIGH_GIVE_UP_MS;
}
