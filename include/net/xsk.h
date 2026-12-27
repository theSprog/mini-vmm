/* include/net/xsk.h — 一个 AF_XDP socket：四个环、一块 UMEM，以及 UMEM 里每一块现在归谁
 *
 * UMEM 是本进程的一段内存，切成等长的块，一块装一帧。内核和本进程不传递数据，只经四个单生产者
 * 单消费者的环传递块的偏移，也就是块的归属（linux Documentation/networking/af_xdp.rst）：
 *
 *   收：本进程 ─ fill ─→ 内核 ─ rx ─→ 本进程        空块交出去，装着帧的块还回来
 *   发：本进程 ─ tx ─→ 内核 ─ completion ─→ 本进程   装着帧的块交出去，用完的块还回来
 *
 * 前 XSK_RING 块只用来收，后 XSK_RING 块只用来发。收在 I/O 线程上，发在持着队列锁的任意线程上，
 * 两边没有共用的状态，不需要锁；一边把块用光也影响不到另一边。
 *
 * 每个环有 XSK_RING 格，正好放得下能走到这个环里的全部块，所以手里有块就一定有空格，会用完的只有
 * 块：
 *   收  guest 来不及收时，块都装着帧等在 rx 环里，内核找不到空块，后来的帧由它丢掉并计数
 *   发  xsk_send 返回 EAGAIN，等内核还回来
 */
#ifndef NET_XSK_H
#define NET_XSK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <linux/if_xdp.h>

/* 每个环的格数，也是每个方向的块数，2 的幂。复制模式下，内核还没发完的帧占着 socket 的发送缓冲，
 * 默认大小的缓冲装不下这里的一半。所以发送用光了块时，至少一半还排在 tx 环里，而内核在 tx 环空
 * 出一半之后才报可写（net/xdp/xsk.c 的 xsk_tx_writeable）：这时 poll 是在等，不会空转 */
#define XSK_RING      1024u
#define XSK_CHUNKS    (2 * XSK_RING)

/* 收到的帧前面留给本进程的字节，用来原地加上 virtio 网络头，帧就不用再搬一次。取一个 cache line，
 * 帧的开头仍然对齐 */
#define XSK_HEADROOM  64u

/* 一个环在本进程里的样子。producer、consumer、flags 指向和内核共用的那一页 */
struct xsk_ring {
    uint32_t *producer, *consumer, *flags;
    void     *desc;                 /* fill 和 completion 是 uint64_t，rx 和 tx 是 struct xdp_desc */
    void     *map;
    size_t    map_len;
};

struct xsk {
    const char *who;                /* 只用于消息 */
    int       fd;                   /* AF_XDP socket */
    uint8_t  *umem;
    uint32_t  chunk;                /* 一块的字节数，2 的幂 */
    struct xsk_ring fill, rx, tx, completion;
    bool      lent[XSK_CHUNKS];     /* 这一块现在归内核 */
    uint32_t  rx_held;              /* 上一次 xsk_recv 交出去的块，没有时是 XSK_CHUNKS */
    uint32_t  tx_free[XSK_RING];    /* 归本进程的发送块，后进先出，刚用过的还在 cache 里 */
    uint32_t  nr_tx_free;
    bool      complained;           /* 报告过内核还来的块不对 */
};

/* MTU 是 mtu 的接口上，一块要多大才装得下它的帧。装不下时返回 0 */
uint32_t xsk_chunk_size(unsigned mtu);

/* 一块里能放多长的帧，收和发相同 */
static inline uint32_t xsk_frame_max(uint32_t chunk)
{
    return chunk - XSK_HEADROOM - 256;      /* 256 是内核的 XDP_PACKET_HEADROOM */
}

/* 在 fd（刚建好的 AF_XDP socket）上登记 UMEM、建四个环，绑到接口的队列 queue。fd 归 x 所有。失败时
 * 已打印原因，fd 已关闭 */
int  xsk_open(struct xsk *x, const char *who, int fd, unsigned ifindex, unsigned queue,
              uint32_t chunk);
/* xsk_open 的后一半，环和 UMEM 已经在 x 里：收的块全部交给内核，发的块全部空闲 */
void xsk_start(struct xsk *x);
void xsk_close(struct xsk *x);

/* 取下一帧。*frame 指向 UMEM 里帧的开头，前面至少有 XSK_HEADROOM 字节可以改写；到下一次调用
 * xsk_recv 时这一块还给内核。没有帧时返回 -1，errno 是 EAGAIN */
ssize_t xsk_recv(struct xsk *x, uint8_t **frame);

/* 把 iov 从第 skip 个字节开始的内容作为一帧放进 tx 环，内核到 xsk_kick 时才一定会去看。返回帧长；没
 * 有空块时返回 -1，errno 是 EAGAIN，帧太长或者是空的时是 EMSGSIZE */
ssize_t xsk_send(struct xsk *x, size_t skip, const struct iovec *iov, int iovcnt);

/* 让内核发出 tx 环里的帧，任意线程。返回 0 表示都已被取走；EAGAIN 表示还有剩下的，等 fd 可写时再
 * 调用一次；ENETDOWN 表示接口没有启用，ENXIO 表示接口已经不在，socket 不能再用 */
int  xsk_kick(struct xsk *x);

/* 内核自己丢掉的帧，读不到时全是 0 */
struct xdp_statistics xsk_statistics(const struct xsk *x);

/* 网卡直接在 UMEM 上收发，不经过内核复制 */
bool xsk_is_zerocopy(const struct xsk *x);

#endif /* NET_XSK_H */
