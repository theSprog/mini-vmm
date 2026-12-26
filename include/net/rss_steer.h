/* include/net/rss_steer.h — 在 TAP 里按 RSS 挑队列的 eBPF 程序
 *
 * TAP 的每个队列是一个 fd，一帧进哪个队列由 host 内核在它到达 TAP 时决定
 * （TUNSETSTEERINGEBPF，drivers/net/tun.c 的 tun_ebpf_select_queue）。VMM 读到帧的时候队列已
 * 经定了；数据面交给 vhost-net 之后更是一帧都看不到。所以 guest 配置的规则要由一段在内核里
 * 运行的程序执行，它的返回值就是队列号。
 *
 * 程序本身不变，规则放在它的 map 里。map 映射进本进程，改规则只是写内存，不需要特权；需要
 * CAP_BPF 的只有装载。因此两件事可以分给两个进程：有权限的一个装好程序，把程序和 map 的 fd
 * 传给没有权限的 VMM（build/rss-load 就是前一个）。CAP_BPF 只认初始 user namespace 里的，在
 * unshare -r 出来的环境里装载一定失败，这时也只能传 fd。
 *
 * map 只有一项，里面是两份规则和“现在用哪一份”。改规则时写没在用的那一份，写完再切过去，
 * 正在运行的程序看到的总是完整的一份。
 */
#ifndef NET_RSS_STEER_H
#define NET_RSS_STEER_H

#include <stdint.h>

#include "net/rss_config.h"

struct rss_shared {
    uint32_t          active;       /* 用 cfg[active] */
    struct rss_config cfg[2];
};

/* 程序里“map 的地址”这个常数。装载前要换成对 map 的引用，靠这个值认出那条指令 */
#define RSS_MAP_PLACEHOLDER 0x5253532D73746565ULL

struct rss_steer {
    int                prog_fd;
    struct rss_shared *shared;
};

/* 装载程序、建 map。失败时返回 VMM_ERR_SYS，errno 是原因，不打印；程序被内核的 verifier 拒绝
 * 时，log（长度 log_len，可以是 NULL）里有它的说明，别的失败是空串 */
int  rss_steer_load(int *prog_fd, int *map_fd, char *log, uint32_t log_len);

/* 用已有的程序和 map。map_fd 用完就关，prog_fd 归 s 所有。who 只用于错误信息。失败时已打印
 * 原因，两个 fd 都关闭 */
int  rss_steer_open(struct rss_steer *s, const char *who, int prog_fd, int map_fd);

/* 换上新的规则，之后到达 TAP 的帧按它分。同一时刻只有一个线程调用 */
void rss_steer_update(struct rss_steer *s, const struct rss_config *c);

void rss_steer_close(struct rss_steer *s);

#endif /* NET_RSS_STEER_H */
