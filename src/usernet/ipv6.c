/* src/usernet/ipv6.c — IPv6 首部和扩展首部的检查和生成（RFC 8200）
 *
 * IPv6 的首部是定长的，没有校验和，也没有分片字段。IPv4 放在选项和分片字段里的东西成了一串扩展首部：
 * 每个首部里有一个字节说下一个是什么，一直到上层协议。这条链有多长、按什么次序排，由 guest 决定，
 * 每个首部至少 8 个字节，所以沿着它走总会到头。
 */
#include <netinet/ip6.h>

#include "usernet/stack.h"

#define FRAG_OFFSET  0xfff8     /* 这一片的位置，这样取出来单位就是字节 */
#define FRAG_MORE    0x0001

_Static_assert(sizeof(struct ip6_hdr) == IPV6_HEADER_LEN &&
               offsetof(struct ip6_hdr, ip6_plen) == IPV6_LENGTH_AT &&
               offsetof(struct ip6_hdr, ip6_nxt) == IPV6_NEXT_HEADER_AT, "IPv6 header layout");

/* at 指向 ip 这个包里的一个字节，它是第几个 */
static uint16_t offset_in(const struct ip_info *ip, const void *at)
{
    return (uint16_t)((const uint8_t *)at - ip->packet.data);
}

/* 丢掉 ip，告诉发送者 at 那个字节不对 */
static void bad_extension(struct usernet *un, const struct ip_info *ip, enum un_error why,
                          const void *at)
{
    un_drop(un, IPV6_BAD_EXTENSION, "byte %u is %u", offset_in(ip, at), *(const uint8_t *)at);
    un_ip_error(un, ip, why, offset_in(ip, at));
}

/* ------------------------------------------------------------------ */
/* 扩展首部                                                            */
/* ------------------------------------------------------------------ */

/* 逐个看选项。这里一种也不用，只有不认识时怎么办是重要的，写在类型的最高两位里（4.2）。返回 false 表示
 * 包已经丢了 */
static bool check_options(struct usernet *un, struct rx_pkt options, const struct ip_info *ip)
{
    while (options.len) {
        const uint8_t *type = rx_pull(&options, 1), *len;

        if (*type == IP6OPT_PAD1)
            continue;
        len = rx_pull(&options, 1);
        if (!len || !rx_pull(&options, *len)) {
            bad_extension(un, ip, UN_ERR_HEADER, type);
            return false;
        }
        switch (IP6OPT_TYPE(*type)) {
        case IP6OPT_TYPE_SKIP:
            break;
        case IP6OPT_TYPE_DISCARD:
            un_drop(un, IPV6_BAD_EXTENSION, "option 0x%02x", *type);
            return false;
        case IP6OPT_TYPE_ICMP:
            if (un_is_group(ip->dst)) {
                un_drop(un, IPV6_BAD_EXTENSION, "option 0x%02x to a group", *type);
                return false;
            }
            /* fall through */
        default:                /* IP6OPT_TYPE_FORCEICMP */
            bad_extension(un, ip, UN_ERR_OPTION, type);
            return false;
        }
    }
    return true;
}

/* 取走一个扩展首部。它们都以下一个首部的类型和自己的长度开头，长度以 8 字节为单位，不算头 8 个 */
static const struct ip6_ext *pull_extension(struct rx_pkt *p)
{
    const struct ip6_ext *e = p->len >= 8 ? (const void *)p->data : NULL;

    return e && rx_pull(p, 8 + e->ip6e_len * 8u) ? e : NULL;
}

/* 返回 false 表示包已经丢了，或者交给重组了 */
static bool fragment_header(struct usernet *un, struct rx_pkt *p, struct ip_info *ip, bool whole)
{
    const struct ip6_frag *h = rx_pull(p, sizeof(*h));
    struct ip_fragment f;

    if (!h) {
        un_drop(un, IPV6_BAD_EXTENSION, "a truncated fragment header");
        return false;
    }
    /* 拼好的包里又是一个分片。没有谁会这样发，而一层套一层的话，每一层都要再走一遍重组 */
    if (whole) {
        un_drop(un, IPV6_BAD_EXTENSION, "a fragment inside a fragment");
        return false;
    }
    ip->protocol = h->ip6f_nxt;
    ip->protocol_at = offset_in(ip, &h->ip6f_nxt);
    /* 是发送者自己分的片，说明它不在乎后面的路上怎么分 */
    ip->dont_fragment = false;
    f = (struct ip_fragment){
        .ip = *ip,
        .id = ntohl(h->ip6f_ident),
        .first = ntohs(h->ip6f_offlg) & FRAG_OFFSET,
        .more = ntohs(h->ip6f_offlg) & FRAG_MORE,
        .first_at = offset_in(ip, &h->ip6f_offlg),
    };
    /* 只有一片的包和同一个标识的别的分片没有关系（RFC 6946） */
    if (!f.first && !f.more)
        return true;
    un_reasm_input(un, *p, &f);
    return false;
}

/* 沿着扩展首部走到上层协议。ip->protocol 是 p 里第一个首部的类型 */
void un_ipv6_upper(struct usernet *un, struct rx_pkt p, struct ip_info *ip, bool whole)
{
    const uint8_t *const first = p.data;

    for (;;) {
        const struct ip6_ext *e;

        switch (ip->protocol) {
        case IPPROTO_HOPOPTS:
            /* 路上每台路由器都要看它，所以只能是第一个，后面的首部它们不会去读（4.1） */
            if (p.data != first || whole) {
                un_drop(un, IPV6_BAD_EXTENSION, "hop-by-hop options are not the first header");
                un_ip_error(un, ip, UN_ERR_PROTOCOL, ip->protocol_at);
                return;
            }
            break;
        case IPPROTO_DSTOPTS:
        case IPPROTO_ROUTING:
            break;
        case IPPROTO_FRAGMENT:
            if (!fragment_header(un, &p, ip, whole))
                return;
            whole = true;
            continue;
        case IPPROTO_NONE:      /* 后面什么也没有，不用回应（4.7） */
            un_drop(un, IP_UNKNOWN_PROTO, "no next header");
            return;
        default:
            un_ip_deliver(un, p, ip);
            return;
        }
        e = pull_extension(&p);
        if (!e) {
            un_drop(un, IPV6_BAD_EXTENSION, "a truncated header of type %u", ip->protocol);
            return;
        }
        if (ip->protocol == IPPROTO_ROUTING) {
            const struct ip6_rthdr *r = (const void *)e;

            /* 走完了的可以忽略。没有走完的是要这台主机再转发一次，不照办（4.4） */
            if (r->ip6r_segleft) {
                bad_extension(un, ip, UN_ERR_HEADER, &r->ip6r_type);
                return;
            }
        } else {
            const struct rx_pkt options = {
                .data = (const uint8_t *)(e + 1), .len = 6 + e->ip6e_len * 8u,
            };

            if (!check_options(un, options, ip))
                return;
        }
        ip->protocol = e->ip6e_nxt;
        ip->protocol_at = offset_in(ip, &e->ip6e_nxt);
    }
}

/* ------------------------------------------------------------------ */
/* 首部                                                                */
/* ------------------------------------------------------------------ */

/* 去掉首部，p 里剩下后面的内容。首部不对时丢弃并返回 NULL */
static const struct ip6_hdr *ipv6_pull_header(struct usernet *un, struct rx_pkt *p)
{
    const struct ip6_hdr *ip = rx_pull(p, sizeof(*ip));
    size_t len;

    if (!ip) {
        un_drop(un, IPV6_BAD_LENGTH, "%zu bytes, shorter than the header", p->len);
        return NULL;
    }
    if (ip->ip6_vfc >> 4 != 6) {
        un_drop(un, IPV6_BAD_VERSION, "%u", ip->ip6_vfc >> 4);
        return NULL;
    }
    len = ntohs(ip->ip6_plen);
    if (len > p->len) {
        un_drop(un, IPV6_BAD_LENGTH, "%zu bytes claimed, %zu received", len, p->len);
        return NULL;
    }
    rx_trim(p, len);            /* 多出来的是以太网的补齐 */
    return ip;
}

void un_ipv6_input(struct usernet *un, struct rx_pkt p, bool group)
{
    const struct ip6_hdr *ip = ipv6_pull_header(un, &p);
    struct ip_info info;

    if (!ip)
        return;
    info = (struct ip_info){
        .src = ip->ip6_src,
        .dst = ip->ip6_dst,
        .protocol = ip->ip6_nxt,
        .ttl = ip->ip6_hlim,
        .dont_fragment = true,  /* 路由器从来不替 IPv6 分片，太大的退回去（第 5 节） */
        .protocol_at = IPV6_NEXT_HEADER_AT,
        .packet = { .data = (const uint8_t *)ip, .len = sizeof(*ip) + ntohs(ip->ip6_plen) },
    };
    /* 从这里往上，::ffff:a.b.c.d 就是 IPv4 地址。放过去的话，guest 写 ::ffff:127.0.0.1 就能避开所有
     * 对 IPv4 地址的检查，直接指到 host 自己 */
    if (addr_is_v4(info.src) || addr_is_v4(info.dst)) {
        un_drop(un, IPV6_MAPPED, "%s to %s", ADDR_TEXT(info.src), ADDR_TEXT(info.dst));
        return;
    }
    if (un_ip_check(un, &info, group))
        un_ipv6_upper(un, p, &info, false);
}

void un_ipv6_fill(void *hdr, const struct ip_info *ip, size_t data_len)
{
    *(struct ip6_hdr *)hdr = (struct ip6_hdr){
        .ip6_flow = htonl(6u << 28),
        .ip6_plen = htons((uint16_t)data_len),
        .ip6_nxt = ip->protocol,
        .ip6_hlim = ip->ttl,
        .ip6_src = ip->src,
        .ip6_dst = ip->dst,
    };
}

void un_ipv6_push_fragment(struct tx_pkt *p, uint8_t protocol, uint32_t id, size_t first, bool more)
{
    *(struct ip6_frag *)tx_push(p, sizeof(struct ip6_frag)) = (struct ip6_frag){
        .ip6f_nxt = protocol,
        .ip6f_offlg = htons((uint16_t)(first | (more ? FRAG_MORE : 0))),
        .ip6f_ident = htonl(id),
    };
}
