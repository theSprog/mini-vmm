/* include/net/link_relay.h — 把一条坏线路（net/link_sim.h）接在网卡和后端之间
 *
 *   netdev 的公共部分 ←[socketpair]→ 中继 ←[后端的 fd]→ TAP 或用户态协议栈
 *
 * 两边都仍然是“每次读写正好一帧”的 fd，所以前端和后端都不知道中间多了一条线。全部工作在一个事件
 * 循环的线程上，只支持一个队列。
 */
#ifndef NET_LINK_RELAY_H
#define NET_LINK_RELAY_H

#include "net/link_sim.h"

struct event_loop;
struct link_relay;
struct opts;

/* --netdev 里描述线路的属性，对每种后端类型都一样 */
#define LINK_PROPS  "loss", "duplicate", "corrupt", "reorder", "delay", "rate", "queue", "seed"

/* *on 说明给出了任何一个属性。失败时已打印原因 */
int link_parse(const struct opts *o, struct link_params *p, bool *on);

/* 接管 *fd（失败时也关闭它），把它换成接网卡的一端，由调用方关闭。hdr_len 是每帧前面网络头的长度。
 * evl_start 之前调用。失败时已打印原因 */
int link_relay_open(struct link_relay **out, const struct link_params *p, const char *id,
                    struct event_loop *loop, size_t hdr_len, int *fd);

/* 报告两个方向的计数并释放。事件循环已经停止。r 可以是 NULL */
void link_relay_close(struct link_relay *r);

#endif /* NET_LINK_RELAY_H */
