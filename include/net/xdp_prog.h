/* include/net/xdp_prog.h — 把网卡队列上的帧交给 AF_XDP socket 的 XDP 程序
 *
 * XDP 程序在驱动刚收到一帧、还没有交给协议栈时运行。这里的程序只有一个动作：到 map（XSKMAP）里找
 * 这个接收队列的 socket，有就把帧交给它，没有就照常交给协议栈。所以没有 VMM 在用的队列不受影响。
 *
 * 要权限的事分给两种进程，见 build/xdp-load：
 *   装程序和 map    CAP_BPF 加 CAP_NET_ADMIN，只认初始 user namespace 里的
 *   建 socket       所在 network namespace 的 CAP_NET_RAW
 *   绑定、放进 map  不要权限，拿着 fd 就行，由 VMM 自己做
 */
#ifndef NET_XDP_PROG_H
#define NET_XDP_PROG_H

/* map 的格数，也就是能用的队列号的上限 */
#define XDP_MAX_QUEUES  256

/* 装载程序、建 map。失败时返回 VMM_ERR_SYS，errno 是原因，不打印 */
int  xdp_prog_load(int *prog_fd, int *map_fd);

/* 把程序挂到接口上。返回的 fd 是这次挂载本身：最后一个持有它的进程退出时，程序自动取下，进程被杀掉
 * 也不会留下它。失败时返回 -1，errno 是原因：EBUSY 是已经挂着别的程序 */
int  xdp_prog_attach(int prog_fd, unsigned ifindex);

/* 队列 queue 上的帧从此交给 xsk_fd，它必须已经绑在这个队列上。socket 关闭时内核把它从 map 里去掉。
 * 失败时返回 -1，errno 是原因 */
int  xdp_prog_set_socket(int map_fd, unsigned queue, int xsk_fd);

#endif /* NET_XDP_PROG_H */
