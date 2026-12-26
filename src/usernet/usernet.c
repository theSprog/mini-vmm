/* src/usernet/usernet.c — 协议栈的实例、计数和包缓冲，约定见 include/usernet/usernet.h */
#include <stdlib.h>
#include <string.h>

#include "usernet/stack.h"
#include "usernet/tcp_cc.h"

const uint8_t un_gateway_mac[ETH_ALEN] = { 0x52, 0x55, 10, 0, 2, 2 };
const uint8_t un_broadcast_mac[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

bool usernet_is_guest(struct in6_addr addr)
{
    return un_is_peer(addr);
}

struct usernet *usernet_create(const char *name, const struct usernet_ops *ops, void *opaque)
{
    struct usernet *un = calloc(1, sizeof(*un));

    if (!un)
        return NULL;
    un->name = name;
    un->ops = ops;
    un->opaque = opaque;
    un->cc = &tcp_cc_cubic;
    un->host_loopback = true;
    return un;
}

bool usernet_set_congestion(struct usernet *un, const char *name)
{
    const struct tcp_cc_ops *cc = tcp_cc_find(name);

    if (cc)
        un->cc = cc;
    return cc != NULL;
}

void usernet_set_host_loopback(struct usernet *un, bool allowed)
{
    un->host_loopback = allowed;
}

void usernet_destroy(struct usernet *un)
{
    if (!un)
        return;
    un_flow_destroy(un);
    un_tcp_destroy(un);
    un_reasm_destroy(un);
    free(un);
}

void usernet_set_time(struct usernet *un, uint64_t now_ms)
{
    un->now_ms = now_ms;
}

uint64_t usernet_deadline(const struct usernet *un)
{
    const uint64_t all[] = {
        un_ndp_deadline(un), un_flow_deadline(un), un_reasm_deadline(un), un_tcp_deadline(un),
    };
    uint64_t first = UINT64_MAX;
    size_t i;

    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        if (all[i] < first)
            first = all[i];
    return first;
}

void usernet_expire(struct usernet *un)
{
    un_ndp_expire(un);
    un_flow_expire(un);
    un_reasm_expire(un);
    un_tcp_expire(un);
    usernet_flush(un);
}

void usernet_set_offload(struct usernet *un, unsigned allowed)
{
    un->offload = allowed;
}

void usernet_input(struct usernet *un, const uint8_t *frame, size_t len,
                   const struct usernet_offload *todo)
{
    /* 剩下的几项用不着：TCP 的数据不管分没分段都接在字节流后面，要补做校验和时才需要知道位置 */
    const struct rx_pkt p = { .data = frame, .len = len, .unsummed = todo->csum_start };

    un_eth_input(un, p, todo->gso_size ? USERNET_LARGE_MAX : USERNET_FRAME_MAX);
}

void usernet_report(const struct usernet *un, FILE *f)
{
    un_tcp_report(un, f);
    un_flow_report(un, f);
}

uint64_t usernet_counter(const struct usernet *un, enum usernet_counter c)
{
    return un->counters[c];
}

const char *usernet_counter_name(enum usernet_counter c)
{
    static const char *const names[] = {
#define X(kind, sym, name) [USERNET_##sym] = name,
        USERNET_COUNTERS(X)
#undef X
    };

    return names[c];
}

bool usernet_counter_is_drop(enum usernet_counter c)
{
    enum { EVENT, DROP };
    static const uint8_t kinds[] = {
#define X(kind, sym, name) [USERNET_##sym] = kind,
        USERNET_COUNTERS(X)
#undef X
    };

    return kinds[c] == DROP;
}

void *tx_append(struct tx_pkt *p, size_t n)
{
    uint8_t *tail = p->data + p->len;

    if (n > (size_t)(p->buf + sizeof(p->buf) - tail))
        abort();
    p->len += n;
    return tail;
}

void *tx_push(struct tx_pkt *p, size_t n)
{
    if (n > (size_t)(p->data - p->buf))
        abort();
    p->data -= n;
    p->len += n;
    return p->data;
}

void tx_copy(struct tx_pkt *to, const struct tx_pkt *from)
{
    tx_init(to);
    to->data = to->buf + (from->data - from->buf);
    to->len = from->len;
    memcpy(to->data, from->data, from->len);
    if (from->unsummed)
        to->unsummed = to->buf + (from->unsummed - from->buf);
    to->csum_offset = from->csum_offset;
    to->gso_size = from->gso_size;
    to->gso_hdr_len = from->gso_hdr_len;
}

/* 按本机字节序读每个 16 位字也能得到正确的结果（RFC 1071 第 2 节 (B)）：交换每个字的两个字节，
 * 和的两个字节也只是跟着交换，所以算出来的值按本机字节序写回去就是网络字节序。进位先攒在高
 * 16 位，最后一起折回来；最长的包也只有几万个字，不会溢出 */
uint16_t un_sum(uint16_t start, const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t sum = start;
    uint16_t word;

    for (; len >= 2; p += 2, len -= 2) {
        memcpy(&word, p, 2);
        sum += word;
    }
    if (len) {                  /* 奇数个字节时，后面当作还有一个 0 */
        word = 0;
        memcpy(&word, p, 1);
        sum += word;
    }
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)sum;
}

uint16_t un_checksum(const void *data, size_t len)
{
    return (uint16_t)~un_sum(0, data, len);
}
