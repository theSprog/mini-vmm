/* src/usernet/ipv4.c — IPv4 首部的检查和生成（RFC 791、RFC 1122 3.2.1） */
#include <linux/ip.h>

#include "usernet/stack.h"

_Static_assert(sizeof(struct iphdr) == IPV4_HEADER_LEN &&
               offsetof(struct iphdr, protocol) == IPV4_PROTOCOL_AT, "IPv4 header layout");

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

void un_ipv4_input(struct usernet *un, struct rx_pkt p, bool group)
{
    const struct iphdr *ip = ipv4_pull_header(un, &p);
    struct ip_fragment f;
    uint16_t frag;

    if (!ip)
        return;
    frag = ntohs(ip->frag_off);
    f = (struct ip_fragment){
        .ip = {
            .src = addr_v4(ntohl(ip->saddr)),
            .dst = addr_v4(ntohl(ip->daddr)),
            .protocol = ip->protocol,
            .ttl = ip->ttl,
            .dont_fragment = frag & IPV4_DF,
            .protocol_at = IPV4_PROTOCOL_AT,
            .packet = { .data = (const uint8_t *)ip, .len = ntohs(ip->tot_len) },
        },
        .id = ntohs(ip->id),
        .first = (frag & IPV4_OFFSET) * 8u,
        .more = frag & IPV4_MF,
        .first_at = offsetof(struct iphdr, frag_off),
    };
    if (!un_ip_check(un, &f.ip, group))
        return;
    /* 除了第一片，分片里连上层的首部都没有，看不出属于哪条流，所以要转发的也得先拼好 */
    if (f.first || f.more)
        un_reasm_input(un, p, &f);
    else
        un_ip_deliver(un, p, &f.ip);
}

void un_ipv4_fill(void *hdr, const struct ip_info *ip, uint16_t id, uint16_t frag, size_t data_len)
{
    struct iphdr *h = hdr;

    *h = (struct iphdr){
        .version = 4,
        .ihl = sizeof(*h) / 4,
        .tot_len = htons((uint16_t)(sizeof(*h) + data_len)),
        .id = htons(id),
        .frag_off = htons(frag),
        .ttl = ip->ttl,
        .protocol = ip->protocol,
        .saddr = htonl(addr_to_v4(ip->src)),
        .daddr = htonl(addr_to_v4(ip->dst)),
    };
    h->check = un_checksum(h, sizeof(*h));
}
