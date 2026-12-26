/* src/usernet/arp.c — 从 IPv4 地址找到 MAC 地址（RFC 826）
 *
 * 两个方向都要：guest 问这台主机的 MAC，这里回答；这里要给 guest 发 IP 包时，查表或者去问。guest
 * 发第一个 IP 包之前一定先问过网关的地址，从那个请求里就学到了它的。要主动去问的是：外面先来联系
 * 它，它手工写死了网关的 MAC，或者表项过期。
 *
 * 表里没有定时器：过期与否在用到的时候按时间判断。
 */
#include <string.h>
#include <arpa/inet.h>
#include <linux/if_arp.h>

#include "usernet/stack.h"

/* 表项多久没有更新就要重新问。guest 换了网卡地址又没有广播时，靠它纠正；RFC 1122 2.3.2.1
 * 建议一分钟左右 */
#define ARP_LIFETIME_MS       60000
/* 重新问的时候，旧的地址继续用，直到问了这么久还没有回答，因为它多半没有变。立刻停用的话，一个包
 * 分成的几片里只有最后一片会等到回答，前面的都丢了，整个包就白发了 */
#define ARP_GIVE_UP_MS        5000

/* 以太网上的 IPv4 用的 ARP 包。地址在 struct arphdr 之后紧挨着排，没有对齐，所以按字节放 */
struct arp_ipv4 {
    struct arphdr hdr;
    uint8_t       sender_mac[ETH_ALEN];
    uint8_t       sender_ip[4];
    uint8_t       target_mac[ETH_ALEN];
    uint8_t       target_ip[4];
};

_Static_assert(sizeof(struct arp_ipv4) == 28, "ARP packet layout");

static uint32_t get_ip(const uint8_t b[4])
{
    return IPV4(b[0], b[1], b[2], b[3]);
}

static void put_ip(uint8_t b[4], uint32_t ip)
{
    uint32_t be = htonl(ip);

    memcpy(b, &be, 4);
}

/* ------------------------------------------------------------------ */
/* 地址表                                                              */
/* ------------------------------------------------------------------ */

static struct arp_entry *arp_find(struct usernet *un, uint32_t ip)
{
    size_t i;

    for (i = 0; i < ARP_TABLE_SIZE; i++)
        if (un->arp[i].ip == ip)
            return &un->arp[i];
    return NULL;
}

/* 这一项上次有动静的时间 */
static uint64_t last_used(const struct arp_entry *e)
{
    return e->updated_ms > e->requested_ms ? e->updated_ms : e->requested_ms;
}

/* 为 ip 准备一个新表项：用空的，没有就顶掉最久没有动静的 */
static struct arp_entry *arp_new(struct usernet *un, uint32_t ip)
{
    struct arp_entry *e = &un->arp[0];
    size_t i;

    for (i = 0; i < ARP_TABLE_SIZE && e->ip; i++)
        if (!un->arp[i].ip || last_used(&un->arp[i]) < last_used(e))
            e = &un->arp[i];
    if (e->has_waiting)
        un_drop(un, ARP_UNRESOLVED, "table full, forgetting " IPV4_FMT, IPV4_ARG(e->ip));
    e->ip = ip;
    e->resolved = e->requested = e->has_waiting = false;
    e->updated_ms = e->requested_ms = 0;
    return e;
}

/* 得知了 e 的 MAC。有包在等就送出去 */
static void arp_learn(struct usernet *un, struct arp_entry *e, const uint8_t mac[ETH_ALEN])
{
    memcpy(e->mac, mac, ETH_ALEN);
    e->resolved = true;
    e->requested = false;
    e->updated_ms = un->now_ms;
    if (e->has_waiting) {
        e->has_waiting = false;
        un_eth_output(un, &e->waiting, e->mac, ETH_P_IP);
    }
}

/* ------------------------------------------------------------------ */
/* 收发 ARP 包                                                         */
/* ------------------------------------------------------------------ */

/* 从这台主机的地址 sender_ip 发出一个 ARP 包。target_mac 在请求里没有意义，填 0 */
static void arp_send(struct usernet *un, uint16_t op, const uint8_t dst[ETH_ALEN],
                     uint32_t sender_ip, const uint8_t target_mac[ETH_ALEN], uint32_t target_ip)
{
    struct tx_pkt p;
    struct arp_ipv4 *a;

    tx_init(&p);
    a = tx_append(&p, sizeof(*a));
    a->hdr.ar_hrd = htons(ARPHRD_ETHER);
    a->hdr.ar_pro = htons(ETH_P_IP);
    a->hdr.ar_hln = ETH_ALEN;
    a->hdr.ar_pln = 4;
    a->hdr.ar_op = htons(op);
    memcpy(a->sender_mac, un_gateway_mac, ETH_ALEN);
    put_ip(a->sender_ip, sender_ip);
    memcpy(a->target_mac, target_mac, ETH_ALEN);
    put_ip(a->target_ip, target_ip);
    un_eth_output(un, &p, dst, ETH_P_ARP);
}

/* 发送者的地址对能不能进地址表。发送者的 IP 是 0 表示它还没有地址，在探测想用的地址有没有
 * 被占（RFC 5227 2.1.1），要回答它，但是没有东西可学 */
static bool arp_check_sender(struct usernet *un, const struct arp_ipv4 *a, uint32_t sender)
{
    if (a->sender_mac[0] & 1) {
        un_drop(un, ARP_BAD_SENDER, IPV4_FMT " claims a group MAC address", IPV4_ARG(sender));
        return false;
    }
    if (un_is_local(sender)) {
        un_drop(un, ARP_CONFLICT, "somebody else uses " IPV4_FMT, IPV4_ARG(sender));
        return false;
    }
    if (sender && !un_is_peer(sender)) {
        un_drop(un, ARP_BAD_SENDER, IPV4_FMT " is no host of this network", IPV4_ARG(sender));
        return false;
    }
    return true;
}

/* 步骤和 RFC 826 的 Packet Reception 一一对应 */
void un_arp_input(struct usernet *un, struct rx_pkt p)
{
    const struct arp_ipv4 *a = rx_pull(&p, sizeof(*a));
    uint32_t sender, target;
    struct arp_entry *e;

    if (!a || ntohs(a->hdr.ar_hrd) != ARPHRD_ETHER || ntohs(a->hdr.ar_pro) != ETH_P_IP ||
        a->hdr.ar_hln != ETH_ALEN || a->hdr.ar_pln != 4) {
        un_drop(un, ARP_BAD_PACKET, "not IPv4 over Ethernet");
        return;
    }
    sender = get_ip(a->sender_ip);
    target = get_ip(a->target_ip);
    if (!arp_check_sender(un, a, sender))
        return;
    un->counters[USERNET_ARP_RX]++;

    /* 已经认识的主机，不管这个包是发给谁的都更新：guest 改了 MAC 之后会广播一次 */
    e = sender ? arp_find(un, sender) : NULL;
    if (e)
        arp_learn(un, e, a->sender_mac);
    if (!un_is_local(target))
        return;
    /* 不认识的只在它找这台主机时才记，它接下来多半要和这台主机通信 */
    if (sender && !e)
        arp_learn(un, arp_new(un, sender), a->sender_mac);
    if (ntohs(a->hdr.ar_op) == ARPOP_REQUEST)
        arp_send(un, ARPOP_REPLY, a->sender_mac, target, a->sender_mac, sender);
}

/* ------------------------------------------------------------------ */
/* 发 IP 包                                                            */
/* ------------------------------------------------------------------ */

/* 每个地址只留最新的一个包（RFC 1122 2.3.2.2）。留得更多没有好处：上层会重发 */
static void arp_wait(struct usernet *un, struct arp_entry *e, const struct tx_pkt *p)
{
    if (e->has_waiting)
        un_drop(un, ARP_UNRESOLVED, "a newer packet to " IPV4_FMT " waits", IPV4_ARG(e->ip));
    tx_init(&e->waiting);
    memcpy(tx_append(&e->waiting, p->len), p->data, p->len);
    e->has_waiting = true;
}

/* 找到 dst 的表项，没有就加一个，并且看看它的 MAC 还能不能用：问了很久没有回答的不能 */
static struct arp_entry *arp_lookup(struct usernet *un, uint32_t dst)
{
    struct arp_entry *e = arp_find(un, dst);

    if (!e)
        e = arp_new(un, dst);
    if (e->resolved && e->requested && un->now_ms - e->asked_ms >= ARP_GIVE_UP_MS)
        e->resolved = false;
    return e;
}

/* 不知道 MAC，或者知道得太久了，就问一次。太频繁的话等下一次 */
static void arp_refresh(struct usernet *un, struct arp_entry *e)
{
    static const uint8_t unknown_mac[ETH_ALEN];

    if (e->resolved && un->now_ms - e->updated_ms < ARP_LIFETIME_MS)
        return;
    if (e->requested && un->now_ms - e->requested_ms < ARP_REQUEST_EVERY_MS)
        return;
    /* 上次没有问到，而且已经很久没有人再问，这是重新开始 */
    if (!e->requested || (!e->resolved && un->now_ms - e->requested_ms >= ARP_GIVE_UP_MS))
        e->asked_ms = un->now_ms;
    e->requested = true;
    e->requested_ms = un->now_ms;
    arp_send(un, ARPOP_REQUEST, un_broadcast_mac, UN_GATEWAY, unknown_mac, e->ip);
}

bool un_arp_output(struct usernet *un, struct tx_pkt *p, uint32_t dst)
{
    struct arp_entry *e = arp_lookup(un, dst);
    bool sent = false;

    if (e->resolved)
        sent = un_eth_output(un, p, e->mac, ETH_P_IP);
    else
        arp_wait(un, e, p);
    arp_refresh(un, e);
    return sent;
}

bool un_arp_ready(struct usernet *un, uint32_t dst)
{
    struct arp_entry *e = arp_lookup(un, dst);

    if (!e->resolved)
        arp_refresh(un, e);
    return e->resolved;
}

bool un_arp_failed(struct usernet *un, uint32_t dst)
{
    const struct arp_entry *e = arp_lookup(un, dst);

    return !e->resolved && e->requested && un->now_ms - e->asked_ms >= ARP_GIVE_UP_MS;
}
