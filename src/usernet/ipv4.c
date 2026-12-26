/* src/usernet/ipv4.c — IPv4 首部的检查和生成，发送时分片（RFC 791、RFC 1122 3.2.1） */
#include <string.h>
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
    /* 发给同一网络里别的主机的不转发：它们本来就能直接收到 */
    if (!un_is_local(ip->dst) && !un_is_broadcast(ip->dst) && !un_is_outside(ip->dst)) {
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
    info = (struct ipv4_info){
        .src = ntohl(ip->saddr),
        .dst = ntohl(ip->daddr),
        .protocol = ip->protocol,
        .ttl = ip->ttl,
        .dont_fragment = ntohs(ip->frag_off) & IP_DF,
        .packet = { .data = (const uint8_t *)ip, .len = ntohs(ip->tot_len) },
    };
    if (!ipv4_check_addresses(un, &info, broadcast))
        return;
    /* 除了第一片，分片里连上层的首部都没有，看不出属于哪条流，所以要转发的也得先拼好 */
    if (ntohs(ip->frag_off) & (IP_MF | IP_OFFSET))
        un_reasm_input(un, p, ip);
    else
        un_ipv4_deliver(un, p, &info);
}

void un_ipv4_deliver(struct usernet *un, struct rx_pkt p, const struct ipv4_info *ip)
{
    bool outside = un_is_outside(ip->dst);

    un->counters[USERNET_IPV4_RX]++;
    /* 转发要把 TTL 减一，减到 0 就到此为止。traceroute 靠这个回应认出第一台路由器。发给这台主机
     * 自己的不经过转发，TTL 是多少都收 */
    if (outside && ip->ttl <= 1) {
        un_drop(un, IPV4_TTL_EXPIRED, "to " IPV4_FMT, IPV4_ARG(ip->dst));
        un_icmp_error(un, ip, ICMP_TIME_EXCEEDED, ICMP_EXC_TTL, 0);
        return;
    }
    switch (ip->protocol) {
    case IPPROTO_ICMP:
        un_icmp_input(un, p, ip);
        break;
    case IPPROTO_UDP:
        un_udp_input(un, p, ip);
        break;
    case IPPROTO_TCP:
        un_tcp_input(un, p, ip);
        break;
    default:
        un_drop(un, IPV4_UNKNOWN_PROTO, "%u", ip->protocol);
        /* “不认识这个协议”只有目的主机能说；网关能说的是它不放行 */
        un_icmp_error(un, ip, ICMP_DEST_UNREACH,
                      outside ? ICMP_PKT_FILTERED : ICMP_PROT_UNREACH, 0);
    }
}

/* frag 是标志和片偏移，id 只在分片时有用（RFC 6864 4.1），所以不许分片的包填 0 */
static void ipv4_push_header(struct tx_pkt *p, uint32_t src, uint32_t dst, uint8_t protocol,
                             uint16_t id, uint16_t frag)
{
    struct iphdr *ip = tx_push(p, sizeof(*ip));

    *ip = (struct iphdr){
        .version = 4,
        .ihl = sizeof(*ip) / 4,
        .tot_len = htons((uint16_t)p->len),
        .id = htons(id),
        .frag_off = htons(frag),
        .ttl = DEFAULT_TTL,
        .protocol = protocol,
        .saddr = htonl(src),
        .daddr = htonl(dst),
    };
    ip->check = un_checksum(ip, sizeof(*ip));
}

void un_ipv4_header(struct tx_pkt *p, uint32_t src, uint32_t dst, uint8_t protocol)
{
    ipv4_push_header(p, src, dst, protocol, 0, IP_DF);
}

bool un_ipv4_output(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                    uint8_t protocol)
{
    un_ipv4_header(p, src, dst, protocol);
    return un_arp_output(un, p, dst);
}

void un_ipv4_output_to(struct usernet *un, struct tx_pkt *p, uint32_t src, uint32_t dst,
                       uint8_t protocol, const uint8_t mac[ETH_ALEN])
{
    un_ipv4_header(p, src, dst, protocol);
    un_eth_output(un, p, mac, ETH_P_IP);
}

/* 把 hdr 后面接着 data 这串字节里从 off 起的 n 个加到 p 末尾 */
static void append_part(struct tx_pkt *p, const uint8_t *hdr, size_t hdr_len, const uint8_t *data,
                        size_t off, size_t n)
{
    size_t from_hdr = off < hdr_len ? hdr_len - off : 0;

    if (from_hdr > n)
        from_hdr = n;
    if (from_hdr)
        memcpy(tx_append(p, from_hdr), hdr + off, from_hdr);
    if (n > from_hdr)
        memcpy(tx_append(p, n - from_hdr), data + off + from_hdr - hdr_len, n - from_hdr);
}

void un_ipv4_output_long(struct usernet *un, uint32_t src, uint32_t dst, uint8_t protocol,
                         const void *hdr, size_t hdr_len, const void *data, size_t data_len)
{
    /* 片偏移以 8 字节为单位，除了最后一片，每片的长度都要是 8 的倍数 */
    const size_t max = (UN_MTU - sizeof(struct iphdr)) & ~(size_t)7;
    size_t total = hdr_len + data_len, off, n;
    struct tx_pkt p;
    uint16_t id;

    if (total <= UN_MTU - sizeof(struct iphdr)) {
        tx_init(&p);
        append_part(&p, hdr, hdr_len, data, 0, total);
        un_ipv4_output(un, &p, src, dst, protocol);
        return;
    }
    id = un->next_ip_id++;
    for (off = 0; off < total; off += n) {
        bool last = total - off <= max;

        n = last ? total - off : max;
        tx_init(&p);
        append_part(&p, hdr, hdr_len, data, off, n);
        ipv4_push_header(&p, src, dst, protocol, id, (uint16_t)(off / 8 | (last ? 0 : IP_MF)));
        un->counters[USERNET_FRAG_TX]++;
        un_arp_output(un, &p, dst);
    }
}
