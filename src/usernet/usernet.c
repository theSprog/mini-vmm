/* src/usernet/usernet.c — 协议栈的实例、计数和包缓冲，约定见 include/usernet/usernet.h */
#include <stdlib.h>
#include <string.h>

#include "usernet/stack.h"

const uint8_t un_gateway_mac[ETH_ALEN] = { 0x52, 0x55, 10, 0, 2, 2 };
const uint8_t un_broadcast_mac[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

struct usernet *usernet_create(const char *name, usernet_output_fn output, void *opaque)
{
    struct usernet *un = calloc(1, sizeof(*un));

    if (!un)
        return NULL;
    un->name = name;
    un->output = output;
    un->opaque = opaque;
    return un;
}

void usernet_destroy(struct usernet *un)
{
    free(un);
}

void usernet_set_time(struct usernet *un, uint64_t now_ms)
{
    un->now_ms = now_ms;
}

void usernet_input(struct usernet *un, const uint8_t *frame, size_t len)
{
    un_eth_input(un, (struct rx_pkt){ .data = frame, .len = len });
}

uint64_t usernet_counter(const struct usernet *un, enum usernet_counter c)
{
    return un->counters[c];
}

const char *usernet_counter_name(enum usernet_counter c)
{
    static const char *const names[] = {
#define X(sym, name) [USERNET_##sym] = name,
        USERNET_COUNTERS(X)
#undef X
    };

    return names[c];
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

/* 按本机字节序读每个 16 位字也能得到正确的结果（RFC 1071 第 2 节 (B)）：交换每个字的两个字节，
 * 和的两个字节也只是跟着交换，所以算出来的值按本机字节序写回去就是网络字节序。进位先攒在高
 * 16 位，最后一起折回来 */
uint16_t un_checksum(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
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
    return (uint16_t)~sum;
}
