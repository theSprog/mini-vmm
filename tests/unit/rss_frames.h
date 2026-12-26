/* tests/unit/rss_frames.h — RSS 测试共用：造各种帧，和一份按定义写的 Toeplitz 哈希
 *
 * 哈希逐个 bit 地算，和被测的查表实现没有共同之处。定义出自 Microsoft 的 “RSS Hashing Functions”，
 * 正确性由那份文档里的验证数据保证，见 rss_test.c。
 */
#ifndef TEST_RSS_FRAMES_H
#define TEST_RSS_FRAMES_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* “Verifying the RSS Hash Calculation” 用的 key */
static const uint8_t ms_key[40] = {
    0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67, 0x25, 0x3d, 0x43, 0xa3,
    0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb, 0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3,
    0x80, 0x30, 0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
};

/* 输入的第 i 位是 1 时，异或上 key 里从第 i 位开始的 32 位 */
static inline uint32_t toeplitz_by_bits(const uint8_t *key, const uint8_t *in, unsigned len)
{
    uint32_t h = 0, w;
    unsigned i, b;

    for (i = 0; i < 8 * len; i++) {
        if (!(in[i / 8] & (0x80 >> (i % 8))))
            continue;
        for (w = 0, b = i; b < i + 32; b++)
            w = w << 1 | ((key[b / 8] >> (7 - b % 8)) & 1);
        h ^= w;
    }
    return h;
}

struct frame {
    uint8_t  b[700];
    unsigned len;
    unsigned ip;        /* IP 头的位置 */
};

static inline void put_bytes(struct frame *f, const void *p, unsigned n)
{
    memcpy(f->b + f->len, p, n);
    f->len += n;
}

static inline void put_byte(struct frame *f, uint8_t v) { put_bytes(f, &v, 1); }

static inline void put_be16(struct frame *f, uint16_t v)
{
    put_byte(f, (uint8_t)(v >> 8));
    put_byte(f, (uint8_t)v);
}

/* 以太网头，前面 vlans 层 802.1Q 标签（最外层是 802.1ad） */
static inline struct frame ether(uint16_t type, unsigned vlans)
{
    struct frame f = { .len = 0 };
    unsigned i;

    put_bytes(&f, "\x02\x00\x00\x00\x00\x01\x02\x00\x00\x00\x00\x02", 12);
    for (i = 0; i < vlans; i++) {
        put_be16(&f, i == 0 && vlans > 1 ? 0x88A8 : 0x8100);
        put_be16(&f, (uint16_t)(100 + i));
    }
    put_be16(&f, type);
    f.ip = f.len;
    return f;
}

/* 传输层头和一点数据：TCP、UDP 的头 4 个字节都是源端口、目的端口 */
static inline void put_ports(struct frame *f, const uint8_t ports[4])
{
    put_bytes(f, ports, 4);
    f->len += 40;
}

/* addrs 是源地址接目的地址 */
static inline struct frame ipv4(unsigned vlans, uint8_t proto, const uint8_t addrs[8],
                                const uint8_t ports[4], unsigned options, uint16_t frag)
{
    struct frame f = ether(0x0800, vlans);

    put_byte(&f, (uint8_t)(0x45 + options));
    put_byte(&f, 0);
    put_be16(&f, (uint16_t)(20 + 4 * options + 44));
    put_be16(&f, 0x1234);
    put_be16(&f, frag);
    put_byte(&f, 64);
    put_byte(&f, proto);
    put_be16(&f, 0);
    put_bytes(&f, addrs, 8);
    memset(f.b + f.len, 1, 4 * options);
    f.len += 4 * options;
    put_ports(&f, ports);
    return f;
}

/* ext 是扩展头的协议号，以 0xFF 结束；proto 是最后的传输层协议。每个扩展头长 8 + 8 * 序号 */
static inline struct frame ipv6(unsigned vlans, uint8_t proto, const uint8_t addrs[32],
                                const uint8_t ports[4], const uint8_t *ext)
{
    struct frame f = ether(0x86DD, vlans);
    unsigned i, len;

    put_bytes(&f, "\x60\0\0\0\0\x80", 6);
    put_byte(&f, ext[0] == 0xFF ? proto : ext[0]);
    put_byte(&f, 64);
    put_bytes(&f, addrs, 32);
    for (i = 0; ext[i] != 0xFF; i++) {
        put_byte(&f, ext[i + 1] == 0xFF ? proto : ext[i + 1]);
        /* 分片头固定 8 字节，第二个字节保留。AH 的长度以 4 字节为单位、少算 2 个 */
        len = ext[i] == 44 ? 8 : 8 + 8 * i;
        put_byte(&f, ext[i] == 44 ? 0 : (uint8_t)(ext[i] == 51 ? len / 4 - 2 : len / 8 - 1));
        memset(f.b + f.len, 0, len - 2);
        f.len += len - 2;
    }
    put_ports(&f, ports);
    return f;
}

#endif /* TEST_RSS_FRAMES_H */
