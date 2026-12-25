/* include/virtio/msgq.h — 每条 chain 是一次请求和它的回复的队列
 *
 * 文件共享这类设备自己几乎没有语义：chain 里设备可读的段合起来是一条协议消息，设备
 * 可写的段放回复，内容由协议的服务端解释。这里管 chain 的取出、归还和分批，不认识消
 * 息；服务端不认识 virtqueue。
 *
 * 连消息头或错误回复都放不下的 chain 没有地方报告错误，队列进入 broken，设备要求复
 * 位；其余的错误都写在回复里，队列照常工作。
 *
 * 限制：请求在 I/O 线程上持队列的锁（virtio/virtio.h 的“线程模型”）同步执行。一次慢的操
 * 作期间，和它共用线程的后端要等；要停下这个设备的 vCPU 也要等，它这时持着 io_lock，别的
 * vCPU 的设备访问就跟着等。分批（VIRTIO_MSGQ_BATCH）只保证批与批之间别人能拿到锁。
 */
#ifndef VMM_VIRTIO_MSGQ_H
#define VMM_VIRTIO_MSGQ_H

#include <stdbool.h>
#include <sys/uio.h>

#include "virtio/virtio.h"

/* 一条 chain 最多的段数。使用者的 queue_size 不能超过它，也就不会超过 IOV_MAX */
#define VIRTIO_MSGQ_SEGS  1024

/* 一批的额度。每条消息用掉 1，buffer 每满 64 KiB 再用掉 1，可能等了磁盘的结束这一批 */
#define VIRTIO_MSGQ_BATCH 32

struct virtio_msgq {
    /* 执行一条消息，in 是请求，out 是放回复的地方。返回写进 out 的字节数（消息没有回复
     * 时是 0），没有地方报告错误时返回 -1。可能等了磁盘很久时把 *slow 置为 true */
    int  (*handle)(void *server, const struct iovec *in, int n_in, const struct iovec *out,
                   int n_out, bool *slow);
    void         *server;
    const char   *min_shape;    /* 返回 -1 时写进诊断的英文短语：chain 至少要有什么 */
    /* 共用一个 struct virtio_msgq 的队列要在同一个组里，依次处理 */
    struct vq_seg seg[VIRTIO_MSGQ_SEGS];
    struct iovec  iov[VIRTIO_MSGQ_SEGS];
};

/* 处理 vd 的队列 qi 的一批，用作 struct virtio_dev_ops 的 handle_queue */
bool virtio_msgq_run(struct virtio_msgq *m, struct virtio_dev *vd, unsigned qi);

#endif /* VMM_VIRTIO_MSGQ_H */
