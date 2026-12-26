/* src/usernet/ipv4.c — IPv4 首部的检查和生成（RFC 791、RFC 1122 3.2.1） */
#include <arpa/inet.h>
#include <linux/icmp.h>
#include <linux/ip.h>

#include "usernet/stack.h"

#define IP_DF        0x4000     /* 不许分片 */
#define IP_MF        0x2000     /* 后面还有分片 */
#define IP_OFFSET    0x1fff     /* 这一片的位置，单位 8 字节 */
#define DEFAULT_TTL  64

/* 去掉首部，p 里剩下上层的内容。首部不对时丢弃并返回 NULL。
 *
 * 检查的顺序是固定的，后一步依赖前一步：版本是 4 才能按这个格式读；知道首部有多长才能算它的
 * 校验和；校验和对了，里面的地址才可信。总长度小于收到的字节数是正常的，短包在以太网上会被
 * 补齐，多出来的不属于这个包 */
static const struct iphdr *ipv4_pull_header(struct usernet *un, struct rx_pkt *p)
{
    struct rx_pkt whole = *p;
    const struct iphdr *ip = rx_pull(p, sizeof(*ip));
    size_t hdr_len, total;

    if (!ip) {
        un_drop(un, IPV4_BAD_LENGTH, "%zu bytes, shorter than the header", whole.len);
        return NULL;
    }
    if (ip->version != 4) {
        un_drop(un, IPV4_BAD_VERSION, "%u", ip->version);
        return NULL;
    }
    hdr_len = ip->ihl * 4u;
    total = ntohs(ip->tot_len);
    if (hdr_len < sizeof(*ip) || hdr_len > total) {
        un_drop(un, IPV4_BAD_HEADER_LEN, "%zu of %zu bytes", hdr_len, total);
        return NULL;
    }
    if (total > whole.len) {
        un_drop(un, IPV4_BAD_LENGTH, "%zu bytes claimed, %zu received", total, whole.len);
        return NULL;
    }
    if (un_checksum(ip, hdr_len) != 0) {
        un_drop(un, IPV4_BAD_CHECKSUM, "0x%04x", ntohs(ip->check));
        return NULL;
    }
    /* 选项跟在固定的 20 字节后面，都可以忽略（RFC 1122 3.2.1.8） */
    rx_pull(p, hdr_len - sizeof(*ip));
    rx_trim(p, total - hdr_len);
    return ip;
}

/* 源地址和目的地址说得通吗。保证 struct ipv4_info 的约定 */
static bool ipv4_check_addresses(struct usernet *un, const struct ipv4_info *ip, bool broadcast)
{
    /* 0 只能用在得到地址之前，这时只能广播（RFC 1122 3.2.1.3 (a)）。除此以外必须是一台主机，
     * 因为回应要送回去：是广播地址的话一个包能引来一群回应，是这台主机自己的话回应送给了自己 */
    if (!un_is_peer(ip->src) && !(ip->src == INADDR_ANY && ip->dst == INADDR_BROADCAST)) {
        un_drop(un, IPV4_BAD_SOURCE, IPV4_FMT, IPV4_ARG(ip->src));
        return false;
    }
    if (!un_is_local(ip->dst) && !un_is_broadcast(ip->dst)) {
        un_drop(un, IPV4_NOT_FOR_US, "to " IPV4_FMT, IPV4_ARG(ip->dst));
        return false;
    }
    /* 每台主机都会收到这一帧，地址却只写了一台，多半是发错了。RFC 1122 3.3.6 要求丢掉，否则
     * 上层看到单播地址就会回应 */
    if (broadcast && !un_is_broadcast(ip->dst)) {
        un_drop(un, IPV4_LINK_BROADCAST, "to " IPV4_FMT, IPV4_ARG(ip->dst));
        return false;
    }
    return true;
}

void un_ipv4_input(struct usernet *un, struct rx_pkt p, bool broadcast)
{
    const struct iphdr *ip = ipv4_pull_header(un, &p);
    struct ipv4_info info;

    if (!ip)
        return;
    info.src = ntohl(ip->saddr);
    info.dst = ntohl(ip->daddr);
    info.packet = (struct rx_pkt){ .data = (const uint8_t *)ip, .len = ntohs(ip->tot_len) };
    if (!ipv4_check_addresses(un, &info, broadcast))
        return;
    /* 分片单独看是不完整的，除了第一片连上层的首部都没有，不能往上交 */
    if (ntohs(ip->frag_off) & (IP_MF | IP_OFFSET)) {
        un_drop(un, IPV4_FRAGMENT, "from " IPV4_FMT, IPV4_ARG(info.src));
        return;
    }
    un->counters[USERNET_IPV4_RX]++;
    switch (ip->protocol) {
    case IPPROTO_ICMP:
        un_icmp_input(un, p, &info);
        break;
    case IPPROTO_UDP:
        un_udp_input(un, p, &info);
        break;
    default:
        un_drop(un, IPV4_UNKNOWN_PROTO, "%u", ip->protocol);
        un_icmp_unreachable(un, &info, ICMP_PROT_UNREACH);
    }
}

static void ipv4_push_header(struct tx_pkt *p, uint32_t src, uint32_t dst, uint8_t protocol)
{
    struct iphdr *ip = tx_push(p, sizeof(*ip));

    *ip = (struct iphdr){
        .version = 4,
        .ihl = sizeof(*ip) / 4,
        .tot_len = htons((uint16_t)p->len),
        /* 标识只用来把分片拼回去，不许分片的包不需要它（RFC 6864 4.1） */
        .frag_off = htons(IP_DF),
        .ttl = DEFAULT_TTL,
        .protocol = protocol,
        .saddr = htonl(src),
        .daddr = htonl(dst),
    };
    ip->check = un_checksum(ip, sizeof(*ip));
}

void un_ipv4_output(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                    uint8_t protocol)
{
    ipv4_push_header(p, src, dst, protocol);
    un_arp_output(un, p, dst);
}

void un_ipv4_output_to(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                       uint8_t protocol, const uint8_t mac[ETH_ALEN])
{
    ipv4_push_header(p, src, dst, protocol);
    un_eth_output(un, p, mac, ETH_P_IP);
}
