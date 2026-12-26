/* src/usernet/ipv4.c — IPv4 首部的检查和生成（RFC 791、RFC 1122 3.2.1） */
#include <arpa/inet.h>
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

/* 发给网关自己，或者发给这个网络里的所有主机 */
static bool ipv4_is_for_us(uint32_t dst)
{
    return dst == UN_GATEWAY || dst == UN_BROADCAST || dst == INADDR_BROADCAST;
}

void un_ipv4_input(struct usernet *un, struct rx_pkt p)
{
    const struct iphdr *ip = ipv4_pull_header(un, &p);
    struct ipv4_info info;

    if (!ip)
        return;
    info.src = ntohl(ip->saddr);
    info.dst = ntohl(ip->daddr);
    /* 回应要送回源地址。它必须是一台主机：是广播地址的话一个包能引来一群回应，是网关自己的话
     * 回应送给了自己 */
    if (!un_is_peer(info.src)) {
        un_drop(un, IPV4_BAD_SOURCE, IPV4_FMT, IPV4_ARG(info.src));
        return;
    }
    if (!ipv4_is_for_us(info.dst)) {
        un_drop(un, IPV4_NOT_FOR_US, "to " IPV4_FMT, IPV4_ARG(info.dst));
        return;
    }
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
    default:
        un_drop(un, IPV4_UNKNOWN_PROTO, "%u", ip->protocol);
    }
}

void un_ipv4_output(struct usernet *un, struct tx_pkt *p, uint32_t dst, uint8_t protocol)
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
        .saddr = htonl(UN_GATEWAY),
        .daddr = htonl(dst),
    };
    ip->check = un_checksum(ip, sizeof(*ip));
    un_arp_output(un, p, dst);
}
