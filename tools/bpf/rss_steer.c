/* tools/bpf/rss_steer.c — 替 TAP 按 RSS 挑队列的 eBPF 程序，设计见 include/net/rss_steer.h
 *
 * 改了它或者它包含的头文件之后运行 tools/bpf/build.sh，把编译结果写进
 * include/net/rss_steer_insns.h。那个文件入库，所以编译 VMM 不需要 clang。
 */
#include <linux/bpf.h>

/* 从 skb 的线性部分和页片段里都能取。TAP 接在网桥上时，网桥只保证以太网头在线性部分里，直接
 * 读 skb->data 或者用 bpf_skb_load_bytes_relative 都会漏掉后面的头 */
static long (*const skb_load_bytes)(const void *skb, __u32 off, void *to, __u32 len) =
    (void *)BPF_FUNC_skb_load_bytes;

#define RSS_LOAD(pkt, off, dst, len) skb_load_bytes(pkt, off, dst, len)
#include "net/rss_classify.h"
#include "net/rss_steer.h"

__attribute__((section("socket"), used))
int rss_steer(struct __sk_buff *skb)
{
    const struct rss_shared *s;
    const struct rss_config *c;
    struct rss_input in = { 0 };

    asm volatile("%0 = %1 ll" : "=r"(s) : "i"(RSS_MAP_PLACEHOLDER));
    /* 只读一次，整个程序用同一份。写 volatile 是因为 clang 的 bpf 后端在通用的指令集上编不出
     * 单独的原子读 */
    c = &s->cfg[*(const volatile __u32 *)&s->active & 1];
    rss_classify(skb, c->hash_types, &in);
    return rss_queue(c, &in);
}
