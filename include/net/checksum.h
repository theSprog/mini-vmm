/* include/net/checksum.h — Internet 校验和（RFC 1071）的反码求和
 *
 * 网卡模型替驱动补算校验和时用：e1000 的 TX 校验和与 TSO，virtio-net 把带
 * NEEDS_CSUM 的帧交给不接受部分校验和的驱动之前。两种场景的约定相同：驱动或
 * 内核已经在校验和字段里放好了伪首部的和，设备从起点求和到包尾（字段本身包含
 * 在内），取反后写回字段。
 */
#ifndef NET_CHECKSUM_H
#define NET_CHECKSUM_H

#include <stdint.h>

/* 把 p 开始的 len 字节按大端 16 位字累加到 sum 上，奇数长度末尾补 0。
 * 调用方保证累加的字节数不超过 128 KiB，32 位和就不会溢出 */
static inline uint32_t csum_add(uint32_t sum, const uint8_t *p, uint32_t len)
{
    uint32_t i;

    for (i = 0; i + 1 < len; i += 2)
        sum += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (len & 1)
        sum += (uint32_t)p[len - 1] << 8;
    return sum;
}

/* 进位回卷后取反，得到要写进包里的校验和 */
static inline uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

#endif /* NET_CHECKSUM_H */
