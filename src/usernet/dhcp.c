/* src/usernet/dhcp.c — DHCP 服务器（RFC 2131，选项的格式见 RFC 2132）
 *
 *   客户端                    服务器
 *   DISCOVER（广播）  →                       谁能给我一个地址
 *                     ←  OFFER                这个地址给你，先留着
 *   REQUEST（广播）   →                       就要它
 *                     ←  ACK / NAK            可以用这么久 / 它不是你的
 *   REQUEST（单播）   →                       租期过半，续租
 *                     ←  ACK
 *   RELEASE（单播）   →                       不用了
 *
 * 服务器的状态只有一张表：池里的每个地址记着最后分给了谁、到什么时候为止不能给别人。OFFER 是
 * 留一会儿，ACK 是留一个租期，RELEASE 是不留了。没有定时器，过期与否在用到的时候按时间判断。
 */
#include <string.h>
#include <linux/if_arp.h>

#include "usernet/stack.h"

#define DHCP_CLIENT_PORT  68

/* 客户端没有要求时的租期，也是最长的 */
#define LEASE_MAX_S       86400
/* 租期太短的话客户端就一直在续租 */
#define LEASE_MIN_S       10
/* 发出 OFFER 之后为客户端把地址留多久。它可能在等别的服务器的 OFFER，也可能要重发 */
#define OFFER_HOLD_MS     60000
/* 客户端说地址已经有别人在用。那台主机也许只是暂时在，过这么久再试 */
#define DECLINED_HOLD_MS  600000

/* ------------------------------------------------------------------ */
/* 消息的格式                                                          */
/* ------------------------------------------------------------------ */

enum { BOOTREQUEST = 1, BOOTREPLY = 2 };

enum {
    DHCPDISCOVER = 1, DHCPOFFER, DHCPREQUEST, DHCPDECLINE, DHCPACK, DHCPNAK, DHCPRELEASE,
    DHCPINFORM,
};

enum {
    OPT_PAD = 0, OPT_SUBNET_MASK = 1, OPT_ROUTER = 3, OPT_DNS = 6, OPT_REQUESTED_IP = 50,
    OPT_LEASE_TIME = 51, OPT_OVERLOAD = 52, OPT_MESSAGE_TYPE = 53, OPT_SERVER_ID = 54,
    OPT_MESSAGE = 56, OPT_CLIENT_ID = 61, OPT_END = 255,
};

/* 选项放不下时，这两个字段也可以用来放（OPT_OVERLOAD 的值） */
enum { OVERLOAD_FILE = 1, OVERLOAD_SNAME = 2 };

#define FLAG_BROADCAST  0x8000

/* 固定的部分沿用 BOOTP 的格式，后面是一个个的选项 */
struct dhcp_msg {
    uint8_t  op, htype, hlen, hops;
    uint32_t xid;               /* 客户端选的，原样送回，它据此认出是回答哪次请求的 */
    uint16_t secs, flags;
    uint32_t ciaddr;            /* 客户端正在用的地址 */
    uint32_t yiaddr;            /* 分给客户端的地址 */
    uint32_t siaddr, giaddr;    /* 下一步去哪里取启动文件；转发这条消息的中继 */
    uint8_t  chaddr[16];        /* 客户端的 MAC */
    uint8_t  sname[64], file[128];
    uint8_t  cookie[4];
};

_Static_assert(sizeof(struct dhcp_msg) == 240, "DHCP message layout");

static const uint8_t dhcp_cookie[4] = { 99, 130, 83, 99 };

/* BOOTP 的消息固定是这么长（选项的位置上是 64 个字节，RFC 951），有的客户端不收更短的 */
#define BOOTP_MSG_LEN   300

/* 从一条消息里读出来的东西。没有出现的选项是 0 */
struct dhcp_request {
    const struct dhcp_msg *msg;
    uint8_t        type, overload;
    uint32_t       ciaddr, requested_ip, server_id, lease_s;
    /* 客户端标识：选项 61，没有时用硬件类型和 MAC 拼成，和大多数客户端自己填的一样 */
    const uint8_t *client;
    uint8_t        client_len;
    uint8_t        hw_id[1 + ETH_ALEN];
};

/* ------------------------------------------------------------------ */
/* 解析                                                                */
/* ------------------------------------------------------------------ */

static bool read_u32(const uint8_t *data, uint8_t len, uint32_t *v)
{
    if (len != 4)
        return false;
    memcpy(v, data, 4);
    *v = ntohl(*v);
    return true;
}

static bool take_option(struct dhcp_request *r, uint8_t code, const uint8_t *data, uint8_t len)
{
    switch (code) {
    case OPT_MESSAGE_TYPE:
        r->type = len == 1 ? data[0] : 0;
        return len == 1;
    case OPT_OVERLOAD:
        r->overload = len == 1 ? data[0] : 0;
        return len == 1;
    case OPT_REQUESTED_IP:
        return read_u32(data, len, &r->requested_ip);
    case OPT_SERVER_ID:
        return read_u32(data, len, &r->server_id);
    case OPT_LEASE_TIME:
        return read_u32(data, len, &r->lease_s);
    case OPT_CLIENT_ID:
        r->client = data;
        r->client_len = len;
        return len >= 2;        /* 一个字节的类型，加上至少一个字节的内容 */
    default:
        return true;
    }
}

/* 一个字段里的所有选项：除了 PAD 和 END，都是一字节代码、一字节长度、内容 */
static bool parse_options(struct dhcp_request *r, struct rx_pkt p)
{
    const uint8_t *code, *len, *data;

    while ((code = rx_pull(&p, 1)) && *code != OPT_END) {
        if (*code == OPT_PAD)
            continue;
        len = rx_pull(&p, 1);
        data = len ? rx_pull(&p, *len) : NULL;
        if (!data || !take_option(r, *code, data, *len))
            return false;
    }
    return true;
}

static bool parse(struct dhcp_request *r, struct rx_pkt p)
{
    const struct dhcp_msg *m = rx_pull(&p, sizeof(*m));

    if (!m || m->op != BOOTREQUEST || m->htype != ARPHRD_ETHER || m->hlen != ETH_ALEN ||
        memcmp(m->cookie, dhcp_cookie, sizeof(dhcp_cookie)))
        return false;
    if (m->chaddr[0] & 1)       /* 回应要送到这个 MAC，它得是一块网卡 */
        return false;
    memset(r, 0, sizeof(*r));
    r->msg = m;
    r->ciaddr = ntohl(m->ciaddr);
    r->hw_id[0] = m->htype;
    memcpy(r->hw_id + 1, m->chaddr, ETH_ALEN);
    r->client = r->hw_id;
    r->client_len = sizeof(r->hw_id);
    /* 次序由 RFC 2131 4.1 规定：先读完选项字段，才知道另外两个字段里是不是也有 */
    return parse_options(r, p) &&
           (!(r->overload & OVERLOAD_FILE) ||
            parse_options(r, (struct rx_pkt){ .data = m->file, .len = sizeof(m->file) })) &&
           (!(r->overload & OVERLOAD_SNAME) ||
            parse_options(r, (struct rx_pkt){ .data = m->sname, .len = sizeof(m->sname) }));
}

/* ------------------------------------------------------------------ */
/* 回答                                                                */
/* ------------------------------------------------------------------ */

static void put_option(struct tx_pkt *p, uint8_t code, const void *data, uint8_t len)
{
    uint8_t *opt = tx_append(p, 2 + (size_t)len);

    opt[0] = code;
    opt[1] = len;
    memcpy(opt + 2, data, len);
}

static void put_u32(struct tx_pkt *p, uint8_t code, uint32_t v)
{
    uint32_t be = htonl(v);

    put_option(p, code, &be, sizeof(be));
}

/* 除了地址和租期，所有客户端得到的配置都一样，所以不看它们用选项 55 要了哪些 */
static void put_config(struct tx_pkt *p, uint32_t lease_s)
{
    if (lease_s)
        put_u32(p, OPT_LEASE_TIME, lease_s);
    put_u32(p, OPT_SUBNET_MASK, UN_NETMASK);
    put_u32(p, OPT_ROUTER, UN_GATEWAY);
    put_u32(p, OPT_DNS, UN_DNS);
}

/* 送到哪里（RFC 2131 4.1）。客户端还没有地址，不会回答 ARP，所以 MAC 直接用消息里的。单播给
 * 一个它还不认为是自己的地址，有的客户端收不到，这样的客户端会设置广播标志 */
static void send_reply(struct usernet *un, struct tx_pkt *p, const struct dhcp_request *r,
                       uint8_t type, uint32_t ip)
{
    const struct in6_addr server = addr_v4(UN_GATEWAY);
    const uint8_t *mac = r->msg->chaddr;
    struct in6_addr to;

    if (type == DHCPNAK || (!r->ciaddr && (ntohs(r->msg->flags) & FLAG_BROADCAST))) {
        ip = INADDR_BROADCAST;
        mac = un_broadcast_mac;
    }
    to = addr_v4(ip);
    un_udp_header(p, server, DHCP_SERVER_PORT, to, DHCP_CLIENT_PORT);
    un_ip_header(p, server, to, IPPROTO_UDP);
    un_eth_output(un, p, mac, ETH_P_IP);
}

/* yiaddr 是分给客户端的地址，lease_s 是租期，没有时是 0。各字段和选项见 RFC 2131 的表 3 */
static void reply(struct usernet *un, const struct dhcp_request *r, uint8_t type,
                  uint32_t yiaddr, uint32_t lease_s)
{
    static const char refused[] = "this address is not yours";
    struct tx_pkt p;
    struct dhcp_msg *m;

    tx_init(&p);
    m = tx_append(&p, sizeof(*m));
    *m = (struct dhcp_msg){
        .op = BOOTREPLY,
        .htype = ARPHRD_ETHER,
        .hlen = ETH_ALEN,
        .xid = r->msg->xid,
        .flags = r->msg->flags,
        .ciaddr = type == DHCPACK ? r->msg->ciaddr : 0,
        .yiaddr = htonl(yiaddr),
    };
    memcpy(m->chaddr, r->msg->chaddr, sizeof(m->chaddr));
    memcpy(m->cookie, dhcp_cookie, sizeof(dhcp_cookie));
    put_option(&p, OPT_MESSAGE_TYPE, &type, 1);
    put_u32(&p, OPT_SERVER_ID, UN_GATEWAY);
    if (type == DHCPNAK)
        put_option(&p, OPT_MESSAGE, refused, sizeof(refused) - 1);
    else
        put_config(&p, lease_s);
    *(uint8_t *)tx_append(&p, 1) = OPT_END;
    if (p.len < BOOTP_MSG_LEN) {
        size_t pad = BOOTP_MSG_LEN - p.len;

        memset(tx_append(&p, pad), OPT_PAD, pad);
    }
    send_reply(un, &p, r, type, yiaddr ? yiaddr : r->ciaddr);
}

/* ------------------------------------------------------------------ */
/* 地址池                                                              */
/* ------------------------------------------------------------------ */

static uint32_t lease_ip(const struct usernet *un, const struct dhcp_lease *l)
{
    return DHCP_POOL_START + (uint32_t)(l - un->leases);
}

static bool is_held(const struct usernet *un, const struct dhcp_lease *l)
{
    return un->now_ms < l->held_until_ms;
}

/* 最后分给这个客户端的地址，可能已经到期 */
static struct dhcp_lease *find_lease(struct usernet *un, const struct dhcp_request *r)
{
    size_t i;

    for (i = 0; i < DHCP_POOL_SIZE; i++) {
        struct dhcp_lease *l = &un->leases[i];

        if (l->client_len == r->client_len && !memcmp(l->client, r->client, l->client_len))
            return l;
    }
    return NULL;
}

/* 为没有记录的客户端选一个：它想要的那个，否则空闲了最久的，这样别人的旧地址尽量给他留着 */
static struct dhcp_lease *new_lease(struct usernet *un, const struct dhcp_request *r)
{
    uint32_t wanted = r->requested_ip - DHCP_POOL_START;
    struct dhcp_lease *best = NULL;
    size_t i;

    if (wanted < DHCP_POOL_SIZE && !is_held(un, &un->leases[wanted]))
        return &un->leases[wanted];
    for (i = 0; i < DHCP_POOL_SIZE; i++) {
        struct dhcp_lease *l = &un->leases[i];

        if (!is_held(un, l) && (!best || l->held_until_ms < best->held_until_ms))
            best = l;
    }
    return best;
}

static uint32_t lease_time(const struct dhcp_request *r)
{
    if (!r->lease_s || r->lease_s > LEASE_MAX_S)
        return LEASE_MAX_S;
    return r->lease_s < LEASE_MIN_S ? LEASE_MIN_S : r->lease_s;
}

/* ------------------------------------------------------------------ */
/* 客户端的消息                                                        */
/* ------------------------------------------------------------------ */

/* 选地址的次序见 RFC 2131 4.3.1：现在或以前的地址，它想要的，别的 */
static void on_discover(struct usernet *un, const struct dhcp_request *r)
{
    struct dhcp_lease *l = find_lease(un, r);

    if (!l)
        l = new_lease(un, r);
    if (!l) {
        un_drop(un, DHCP_NO_ADDRESS, "all %d are in use", DHCP_POOL_SIZE);
        return;
    }
    l->client_len = r->client_len;
    memcpy(l->client, r->client, r->client_len);
    /* 正在用的地址不能因为客户端又问了一次就提前收回 */
    if (l->held_until_ms < un->now_ms + OFFER_HOLD_MS)
        l->held_until_ms = un->now_ms + OFFER_HOLD_MS;
    reply(un, r, DHCPOFFER, lease_ip(un, l), lease_time(r));
}

/* 四种情况都用 REQUEST（RFC 2131 4.3.2）：接受 OFFER 时有服务器标识；重启后确认旧地址时没有
 * 服务器标识，想要的地址在选项里；续租和重新绑定时地址在 ciaddr 里 */
static void on_request(struct usernet *un, const struct dhcp_request *r)
{
    struct dhcp_lease *l = find_lease(un, r);
    uint32_t ip = r->requested_ip ? r->requested_ip : r->ciaddr;
    uint32_t lease_s = lease_time(r);

    if (!ip) {
        un_drop(un, DHCP_BAD_MESSAGE, "a request without an address");
        return;
    }
    /* 没有记录的客户端可能是从别的 DHCP 服务器得到地址的，轮不到这里说不行。地址不属于这个网络
     * 时例外，它在这里肯定用不了 */
    if (!l && !r->server_id && (ip & UN_NETMASK) == UN_NET) {
        un_drop(un, DHCP_UNKNOWN_CLIENT, "asks to keep %s", ADDR_TEXT(addr_v4(ip)));
        return;
    }
    if (!l || lease_ip(un, l) != ip) {
        un->counters[USERNET_DHCP_NAK]++;
        reply(un, r, DHCPNAK, 0, 0);
        return;
    }
    l->held_until_ms = un->now_ms + lease_s * 1000ull;
    un->counters[USERNET_DHCP_ACK]++;
    vmm_dbg("usernet %s: %s leased for %u s", un->name, ADDR_TEXT(addr_v4(ip)), lease_s);
    reply(un, r, DHCPACK, ip, lease_s);
}

/* 客户端不再用 ip。留着记录，它回来时还给它同一个地址 */
static void on_release(struct usernet *un, const struct dhcp_request *r)
{
    struct dhcp_lease *l = find_lease(un, r);

    if (l && lease_ip(un, l) == r->ciaddr)
        l->held_until_ms = un->now_ms;
}

/* 客户端发现 ip 已经有别人在用。忘掉这条记录，否则下次还会给它同一个 */
static void on_decline(struct usernet *un, const struct dhcp_request *r)
{
    struct dhcp_lease *l = find_lease(un, r);

    if (!l || lease_ip(un, l) != r->requested_ip)
        return;
    vmm_warn("usernet %s: a DHCP client found %s in use by another host", un->name,
             ADDR_TEXT(addr_v4(r->requested_ip)));
    l->client_len = 0;
    l->held_until_ms = un->now_ms + DECLINED_HOLD_MS;
}

/* 地址是手工配的，只要别的配置。它不占用地址池，也没有租期（RFC 2131 4.3.5） */
static void on_inform(struct usernet *un, const struct dhcp_request *r)
{
    if (!un_is_peer(addr_v4(r->ciaddr))) {
        un_drop(un, DHCP_BAD_MESSAGE, "inform from %s", ADDR_TEXT(addr_v4(r->ciaddr)));
        return;
    }
    reply(un, r, DHCPACK, 0, 0);
}

void un_dhcp_input(struct usernet *un, struct rx_pkt p)
{
    struct dhcp_request r;

    if (!parse(&r, p) || r.type < DHCPDISCOVER || r.type > DHCPINFORM ||
        r.type == DHCPOFFER || r.type == DHCPACK || r.type == DHCPNAK) {
        un_drop(un, DHCP_BAD_MESSAGE, "%zu bytes, not a request", p.len);
        return;
    }
    /* 这个网络没有接着别的网络，池里的地址拿到那边也用不了 */
    if (r.msg->giaddr) {
        un_drop(un, DHCP_RELAYED, "by %s", ADDR_TEXT(addr_v4(ntohl(r.msg->giaddr))));
        return;
    }
    if (r.server_id && r.server_id != UN_GATEWAY) {
        un_drop(un, DHCP_OTHER_SERVER, "%s", ADDR_TEXT(addr_v4(r.server_id)));
        return;
    }
    un->counters[USERNET_DHCP_RX]++;
    switch (r.type) {
    case DHCPDISCOVER: on_discover(un, &r); break;
    case DHCPREQUEST:  on_request(un, &r);  break;
    case DHCPDECLINE:  on_decline(un, &r);  break;
    case DHCPRELEASE:  on_release(un, &r);  break;
    case DHCPINFORM:   on_inform(un, &r);   break;
    }
}
