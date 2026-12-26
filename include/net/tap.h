/* include/net/tap.h — 打开 TAP 设备，只被 net/netdev.c 使用 */
#ifndef NET_TAP_H
#define NET_TAP_H

#include <stdbool.h>

/* 以 IFF_TAP | IFF_NO_PI 打开 ifname 的 nr_queues 个队列，fd 依次放进 fds；
 * nr_queues > 1 时加 IFF_MULTI_QUEUE，每个 fd 各做一次 TUNSETIFF（第一个
 * 不存在时建接口，后面的挂到同一个接口上）。vnet_hdr 时再加 IFF_VNET_HDR、
 * 网络头长度设为 NETDEV_VNET_HDR_LEN。fd 为 O_NONBLOCK | O_CLOEXEC，offload
 * 全关，接收过滤全关，没有分流程序，全部挂着。id 只用于错误信息。失败时已打印原因和处理建议，已经打开
 * 的 fd 全部关闭。 */
int tap_open(const char *id, const char *ifname, bool vnet_hdr, unsigned nr_queues,
             int *fds);

/* 把多队列 TAP 的一个队列挂上（attach）或摘下（TUNSETQUEUE）。失败时已打印
 * 原因 */
int tap_set_queue(const char *id, const char *ifname, int fd, bool attach);

/* 让 TAP 用 prog_fd 这个 eBPF 程序给每一帧挑队列，-1 恢复内核自己的分流。作用于整个接口。失败
 * 时已打印原因 */
int tap_set_steering(const char *id, const char *ifname, int fd, int prog_fd);

/* 接口的发送队列长度，也就是每个 TAP 队列最多能积压的帧数。失败时已打印原因，
 * 返回 -1 */
int tap_queue_len(const char *id, const char *ifname);

#endif /* NET_TAP_H */
