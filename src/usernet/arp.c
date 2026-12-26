/* src/usernet/arp.c — IPv4 用的 ARP 包：回答 guest 的请求，从收到的包里学（RFC 826）
 *
 * 两个方向都要：guest 问这台主机的 MAC，这里回答；这里要给 guest 发 IP 包时，由地址表（neigh.c）决定
 * 要不要去问。
 */
#include <string.h>
#include <linux/if_arp.h>

#include "usernet/stack.h"

/* 以太网上的 IPv4 用的 ARP 包。地址在 struct arphdr 之后紧挨着排，没有对齐，所以按字节放 */
struct arp_ipv4 {
    struct arphdr hdr;
    uint8_t       sender_mac[ETH_ALEN];
    uint8_t       sender_ip[4];
    uint8_t       target_mac[ETH_ALEN];
    uint8_t       target_ip[4];
};

_Static_assert(sizeof(struct arp_ipv4) == 28, "ARP packet layout");

static struct in6_addr get_ip(const uint8_t b[4])
{
    return addr_v4(IPV4(b[0], b[1], b[2], b[3]));
}

/* 从这台主机的地址 sender_ip 发出一个 ARP 包。target_mac 在请求里没有意义，填 0 */
static void arp_send(struct usernet *un, uint16_t op, const uint8_t dst[ETH_ALEN],
                     struct in6_addr sender_ip, const uint8_t target_mac[ETH_ALEN],
                     const uint8_t target_ip[4])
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
    memcpy(a->sender_ip, &sender_ip.s6_addr[12], 4);
    memcpy(a->target_mac, target_mac, ETH_ALEN);
    memcpy(a->target_ip, target_ip, 4);
    un_eth_output(un, &p, dst, ETH_P_ARP);
}

void un_arp_ask(struct usernet *un, struct in6_addr ip)
{
    static const uint8_t unknown_mac[ETH_ALEN];

    arp_send(un, ARPOP_REQUEST, un_broadcast_mac, addr_v4(UN_GATEWAY), unknown_mac,
             &ip.s6_addr[12]);
}

/* 发送者的地址对能不能进地址表。没有地址的发送者在探测想用的地址有没有被占（RFC 5227 2.1.1），要回答
 * 它，但是没有东西可学 */
static bool arp_check_sender(struct usernet *un, const struct arp_ipv4 *a, struct in6_addr sender,
                             bool has_address)
{
    if (a->sender_mac[0] & 1) {
        un_drop(un, ARP_BAD_SENDER, "%s claims a group MAC address", ADDR_TEXT(sender));
        return false;
    }
    if (un_is_local(sender)) {
        un_drop(un, ARP_CONFLICT, "somebody else uses %s", ADDR_TEXT(sender));
        return false;
    }
    if (has_address && !un_is_peer(sender)) {
        un_drop(un, ARP_BAD_SENDER, "%s is no host of this network", ADDR_TEXT(sender));
        return false;
    }
    return true;
}

/* 步骤和 RFC 826 的 Packet Reception 一一对应 */
void un_arp_input(struct usernet *un, struct rx_pkt p)
{
    const struct arp_ipv4 *a = rx_pull(&p, sizeof(*a));
    struct in6_addr sender, target;
    bool has_address;

    if (!a || ntohs(a->hdr.ar_hrd) != ARPHRD_ETHER || ntohs(a->hdr.ar_pro) != ETH_P_IP ||
        a->hdr.ar_hln != ETH_ALEN || a->hdr.ar_pln != 4) {
        un_drop(un, ARP_BAD_PACKET, "not IPv4 over Ethernet");
        return;
    }
    sender = get_ip(a->sender_ip);
    target = get_ip(a->target_ip);
    has_address = addr_to_v4(sender) != INADDR_ANY;
    if (!arp_check_sender(un, a, sender, has_address))
        return;
    un->counters[USERNET_ARP_RX]++;

    /* 已经认识的主机，不管这个包是发给谁的都更新：guest 改了 MAC 之后会广播一次。不认识的只在它找
     * 这台主机时才记，它接下来多半要和这台主机通信 */
    if (has_address)
        un_neigh_learn(un, sender, a->sender_mac, un_is_local(target));
    if (un_is_local(target) && ntohs(a->hdr.ar_op) == ARPOP_REQUEST)
        arp_send(un, ARPOP_REPLY, a->sender_mac, target, a->sender_mac, a->sender_ip);
}
