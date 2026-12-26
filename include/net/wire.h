/* include/net/wire.h — 网卡和一个后端之间的网线：一对 SOCK_SEQPACKET 的 unix socket
 *
 * 后端自己要做的事不是“一次读写正好一帧”时，用它满足 net/netdev_impl.h 的约定：netdev 的公共部分
 * 拿着一端，当成 TAP 一样读写；后端在 I/O 线程上照看另一端。
 *
 * 直接调用函数可以省掉两次系统调用，但是公共部分要的几件事得自己再做一遍，这对 socket 都已经有了：
 * 每次读写正好一帧；一边收不下时帧停在 socket 里，满了之后 EAGAIN 告诉另一边慢下来；发送的线程
 * （可能是 vCPU 线程，还拿着设备的锁）只管写，后端的状态只在 I/O 线程上变，所以后端不需要锁，也
 * 不会在发送的调用栈里回过头来调用网卡。
 */
#ifndef NET_WIRE_H
#define NET_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* 网线两端各能攒下多少还没有被读走的字节。TCP 的对方会一口气发满整个窗口，装不下的帧就丢了，而一个大帧里有
 * 几十个段。没有特权时最多能要到 net.core.wmem_max，它默认就是下面这么多。内核给的是要的
 * 两倍，多出来的用来记每一帧自己的开销 */
#define WIRE_BYTES  212992

/* 两端都不阻塞。id 是 netdev 的，用在报错里。失败时已打印原因 */
int wire_pair(const char *id, int fds[2]);

/* 下面两个在后端一端收发不带 offload 的帧。hdr_len 是前端要的 virtio 网络头的长度，没有时是 0：发给
 * guest 的填成全 0，意思是没有留下任何事；guest 发来的去掉，内容必然也是没有，因为后端没有
 * 提供 offload。 */

/* 读一帧。返回它的长度，没有帧时是 -1。比 size 长的帧和不像一帧的都跳过 */
ssize_t wire_recv(int fd, size_t hdr_len, void *frame, size_t size);

/* 返回 false 表示现在写不下，帧没有发出去 */
bool wire_send(int fd, size_t hdr_len, const void *frame, size_t len);

#endif /* NET_WIRE_H */
