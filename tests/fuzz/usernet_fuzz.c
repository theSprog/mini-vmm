/* tests/fuzz/usernet_fuzz.c — 用户态协议栈的 libFuzzer target
 *
 * 被测是 src/usernet/：guest 发来的每个字节都由它解析，里面有四层长度字段。输入是一串帧，喂给
 * 同一个实例，所以地址表的状态也在变异范围内。
 *
 * oracle 是 sanitizer 加几条接口契约，不需要知道每一帧该怎么处理：
 *   1. 任何输入都不得触发 ASan/UBSan 报告，必须有限时间内返回；
 *   2. 输出的每一帧都是 guest 会接受的：长度合法，源地址是网关，ARP 和 IPv4 的首部自洽，两种
 *      校验和都对，补齐的字节是 0。检查用这里自己的解析代码，不调用被测代码；
 *   3. 一帧输入最多引出两帧输出（ARP 的回答，加上正在等这个地址的包），不会被用来放大流量。
 *
 * 输入格式：一条记录接一条记录，直到数据用完
 *   [0]      标志，见 enum
 *   [1..2]   帧的长度，小端，超过剩下的数据时取剩下的
 *   之后     帧。放进大小正好的堆内存，多读一个字节就会报告
 *
 * 校验和是 fuzz 过不去的坎：随机改一个字节几乎总是先被它挡住。标志可以让 harness 在喂进去之前
 * 重新填好校验和，后面的代码才走得到；不修的那一半仍然覆盖校验和检查本身。
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "usernet/usernet.h"

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

enum {
    F_FIX_IP    = 1,            /* 填好 IPv4 首部的校验和 */
    F_FIX_ICMP  = 2,            /* 填好 IPv4 里面的内容的校验和，按 ICMP 的位置 */
    F_REFUSE    = 4,            /* 输出的帧对方都收不下 */
    F_LATER     = 8,            /* 离上一帧过了这么久：一秒，或者（加上下一位）一分钟 */
    F_MUCH      = 16,
};

#define ENSURE(cond)  do { if (!(cond)) __builtin_trap(); } while (0)

static const uint8_t gateway_mac[6] = { 0x52, 0x55, 10, 0, 2, 2 };
static const uint8_t gateway_ip[4] = { 10, 0, 2, 2 };
static unsigned outputs;
static bool refuse;

static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

static uint16_t sum16(const uint8_t *p, size_t len)
{
    uint64_t sum = 0;
    size_t i;

    for (i = 0; i < len; i++)
        sum += i & 1 ? p[i] : (uint64_t)p[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

/* 10.0.2.x，不是网关、网络地址或广播地址；allow_none 时 0.0.0.0 也行 */
static void check_peer(const uint8_t *ip, bool allow_none)
{
    static const uint8_t none[4];

    if (allow_none && !memcmp(ip, none, 4))
        return;
    ENSURE(!memcmp(ip, gateway_ip, 3) && ip[3] != 0 && ip[3] != 2 && ip[3] != 255);
}

static void check_zero(const uint8_t *p, const uint8_t *end)
{
    for (; p < end; p++)
        ENSURE(*p == 0);
}

static bool check_output(void *opaque, const uint8_t *f, size_t len)
{
    const uint8_t *p = f + 14;
    size_t total;

    (void)opaque;
    outputs++;
    ENSURE(len >= 60 && len <= USERNET_FRAME_MAX);
    ENSURE(!memcmp(f + 6, gateway_mac, 6));
    if (rd16(f + 12) == ETH_P_ARP) {
        static const uint8_t fixed[6] = { 0, 1, 8, 0, 6, 4 };

        ENSURE(!memcmp(p, fixed, 6) && (rd16(p + 6) == 1 || rd16(p + 6) == 2));
        ENSURE(!memcmp(p + 8, gateway_mac, 6) && !memcmp(p + 14, gateway_ip, 4));
        /* 问的时候广播，答的时候只给问的人 */
        ENSURE((f[0] & 1) == (rd16(p + 6) == 1));
        check_peer(p + 24, rd16(p + 6) == 2);
        check_zero(p + 28, f + len);
        return !refuse;
    }
    ENSURE(rd16(f + 12) == ETH_P_IP && !(f[0] & 1));
    total = rd16(p + 2);
    ENSURE(p[0] == 0x45 && total >= 28 && total <= len - 14);
    ENSURE(sum16(p, 20) == 0 && p[8] > 0);
    ENSURE(!memcmp(p + 12, gateway_ip, 4));
    check_peer(p + 16, false);
    ENSURE(p[9] == 1 && p[20] == 0 && sum16(p + 20, total - 20) == 0);
    check_zero(p + total, f + len);
    ENSURE(len == 60 || total == len - 14);
    return !refuse;
}

static void put_sum(uint8_t *field, const uint8_t *data, size_t len)
{
    uint16_t sum;

    field[0] = field[1] = 0;
    sum = sum16(data, len);
    field[0] = (uint8_t)(sum >> 8);
    field[1] = (uint8_t)sum;
}

/* 首部说自己有多长就算多长，但不超出这一帧 */
static void fix_checksums(uint8_t *f, size_t len, uint8_t flags)
{
    size_t hdr, total;

    if (len < 14 + 20)
        return;
    hdr = (f[14] & 15) * 4u;
    total = rd16(f + 16);
    if (hdr < 20 || total < hdr || total > len - 14)
        return;
    if ((flags & F_FIX_ICMP) && total - hdr >= 4)
        put_sum(f + 14 + hdr + 2, f + 14 + hdr, total - hdr);
    if (flags & F_FIX_IP)
        put_sum(f + 14 + 10, f + 14, hdr);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct usernet *un = usernet_create("fuzz", check_output, NULL);
    uint64_t now = 1;

    ENSURE(un);
    while (size >= 3) {
        uint8_t flags = data[0], *mem;
        size_t len = data[1] | (size_t)data[2] << 8;

        data += 3; size -= 3;
        if (len > size)
            len = size;
        mem = malloc(USERNET_FRAME_ALIGN + len);
        ENSURE(mem);
        memcpy(mem + USERNET_FRAME_ALIGN, data, len);
        data += len; size -= len;

        fix_checksums(mem + USERNET_FRAME_ALIGN, len, flags);
        if (flags & F_LATER)
            now += flags & F_MUCH ? 60000 : 1000;
        refuse = flags & F_REFUSE;
        outputs = 0;
        usernet_set_time(un, now);
        usernet_input(un, mem + USERNET_FRAME_ALIGN, len);
        ENSURE(outputs <= 2);
        free(mem);
    }
    usernet_destroy(un);
    return 0;
}
