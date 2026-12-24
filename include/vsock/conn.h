/* include/vsock/conn.h — vsock 协议的设备一侧：连接、流控和关闭
 *
 * 每个包都是一个 44 字节的头加可选的数据，头里有两端的地址（CID、端口）、操作和流控信
 * 息。本层把 guest 发来的包变成 host 字节流上的动作，把 host 字节流上的变化变成发给
 * guest 的包。它不认识 virtqueue（那是 virtio/vsock.h）和 host 的 socket（vsock/host.h）。
 *
 * 发给 guest 的包是拉出来的：调用方有一个空的接收 buffer 时才来取下一个包，数据直接从
 * host 的 socket 读进这个 buffer。没有 buffer 时什么都不读，数据留在 host 的 socket 里，
 * host 的程序自然会写不动。推的做法要先读出来再等 buffer，中间那段内存没有上限。
 *
 * 流控（credit）：每条连接的接收方在每个包里都报两个数，buf_alloc 是给这条连接留了多少
 * 缓冲，fwd_cnt 是已经取走的字节数，都是 u32、允许回绕。发送方还能发
 *     buf_alloc - (已发出的字节数 - fwd_cnt)
 * 它不是性能优化：所有连接共用一对 virtqueue，如果一条连接的数据没有人收，就会占住
 * buffer，别的连接也跟着停下。有了它，收得慢的连接只停下自己的发送方。
 *
 * 连接的一生：
 *     guest 发起   REQUEST →  ← RESPONSE        （host 没有人听：← RST）
 *     host 发起    ← REQUEST  RESPONSE →        （guest 没有人听：RST →）
 *     关闭         一方用 SHUTDOWN 说明自己不再收、不再发，两个都说了之后对方回 RST。
 *                  有了这个 RST，发起关闭的一方才知道对方不会再为这对地址发包，端口可以
 *                  重新使用。等不到时自己发 RST
 *
 * guest 关闭之后，它发出的数据可能还没有写进 host 的 socket。这时 RST 已经回了，地址已经
 * 让出来，连接只剩一件事：把缓冲里的数据写完（lingering）。
 *
 * 线程：所有函数都要求持 io_lock。
 *
 * 参考：OASIS VirtIO 1.4 第 5.10 节（Socket Device）；linux/virtio_vsock.h。
 */
#ifndef VMM_VSOCK_CONN_H
#define VMM_VSOCK_CONN_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/queue.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <linux/virtio_vsock.h>

#include "vsock/host.h"

struct event_loop;
struct vmm_vm;

#define VSOCK_CID_HOST      2
#define VSOCK_MAX_CONNS     256
/* 每条连接为 guest 发来的数据准备的缓冲，写在每个包的 buf_alloc 里 */
#define VSOCK_BUF_ALLOC     (256u << 10)
/* 一个包的头和数据最多分成几段 */
#define VSOCK_MAX_SEGS      256
/* 等 guest 回应 REQUEST 或双向 SHUTDOWN 的时间，兜底 guest 一直不回应 */
#define VSOCK_TIMEOUT_MS    2000
/* 能记住多少个还没有发出的 RST（只算已经没有连接的那些） */
#define VSOCK_RST_FIFO      256
#define VSOCK_BUCKETS       64

LIST_HEAD(vsock_conn_list, vsock_conn);
TAILQ_HEAD(vsock_conn_queue, vsock_conn);

struct vsock {
    /* 由调用方填写 */
    const char                  *name;          /* 日志用 */
    uint32_t                     guest_cid;
    const struct vsock_host_ops *ops;
    void                        *host;          /* ops 的第一个参数 */
    /* 从“没有包要发给 guest”变成“有”时调用，要求稍后来取 */
    void                       (*wake)(void *opaque);
    void                        *opaque;
    struct vmm_vm               *vm;
    struct event_loop           *loop;
    unsigned                     timeout_ms;    /* 0 表示 VSOCK_TIMEOUT_MS */

    /* 由本层维护 */
    int                          timer_fd;
    struct vsock_conn_list       table[VSOCK_BUCKETS];  /* 按端口对查找 */
    struct vsock_conn_queue      ready;         /* 有包要发给 guest 的连接，轮流发 */
    struct vsock_conn_list       lingering;
    struct virtio_vsock_hdr      rst[VSOCK_RST_FIFO];
    unsigned                     rst_head, rst_len;
    uint32_t                     next_port;     /* 分给 host 发起的连接 */
    unsigned                     nr_conns;      /* 含 lingering */
    struct {
        uint64_t from_guest, from_host, refused;    /* 连接数 */
        uint64_t rst_sent, timeouts;
        uint64_t to_guest_bytes, to_host_bytes;
    } stats;
};

/* 在 evl_start 之前 */
int  vsock_init(struct vsock *v);
/* 驱动准备好了，开始接受 host 发起的连接 */
void vsock_start(struct vsock *v);
/* 设备复位：关闭所有连接，不再接受新的。lingering 的数据 guest 早已交出，继续写完 */
void vsock_stop(struct vsock *v);
/* 进程退出时，I/O 线程已经停下 */
void vsock_destroy(struct vsock *v);

/* 能不能再处理一个 guest 发来的包：处理一个包最多产生一个 RST，得有地方记 */
bool vsock_can_accept_packet(const struct vsock *v);
/* 处理 guest 发来的一个包。h 是从 guest 内存拷贝出来的，iov 是 h->len 字节的数据 */
void vsock_guest_packet(struct vsock *v, const struct virtio_vsock_hdr *h,
                        const struct iovec *iov, int n);

/* 有没有包要发给 guest。返回 true 之后取包仍然可能取不到 */
bool vsock_has_packet(const struct vsock *v);
/* 取下一个发给 guest 的包：填好 h，数据写进 iov。返回数据长度，没有包时返回 -1 */
ssize_t vsock_next_packet(struct vsock *v, struct virtio_vsock_hdr *h,
                          const struct iovec *iov, int n);

/* 每条连接一行，写给 monitor */
void vsock_report(struct vsock *v, FILE *f);

#endif /* VMM_VSOCK_CONN_H */
