/* include/virtio/fs.h — VMM 自己提供的 virtio 文件系统
 *
 * 队列里的每条 chain 是一个 FUSE 请求：设备可读的段是请求，设备可写的段放回复，交
 * 给 fs/fuse_server.h 在一个 host 目录上执行。这里只管 chain 和配置空间，不解释请
 * 求。FORGET 没有回复，chain 里没有设备可写的段，还回去时 written 是 0。
 *
 * 连请求头或回复头都放不下的 chain 没有地方报告错误，队列进入 broken，设备要求复位；
 * 其余的错误都写在回复里，队列照常工作。
 *
 * 设备复位时服务端忘掉 guest 的全部状态，所以 guest 没有卸载就重启，也不会留下打开
 * 的 host 文件。
 *
 * 限制：请求在 I/O 线程上持 io_lock 同步执行，一次慢的文件操作期间，别的 vCPU 的设
 * 备访问和别的后端都要等。每个 vCPU 一个请求队列让 guest 各 CPU 不争同一把队列锁、
 * 完成中断回到发起的 CPU，请求本身仍然一个接一个执行。分批（VIRTIO_FS_BATCH）只保证
 * 批与批之间别人能拿到锁。
 */
#ifndef VMM_VIRTIO_FS_H
#define VMM_VIRTIO_FS_H

#include <sys/uio.h>

#include "virtio/fs_config.h"
#include "virtio/virtio.h"

struct fuse_server;

/* 一批的额度。每个请求用掉 1，每满 64 KiB 数据再用掉 1，可能等了磁盘的请求结束这
 * 一批 */
#define VIRTIO_FS_BATCH 32

struct virtio_fs {
    struct virtio_dev       vd;
    struct virtio_fs_config cfg;    /* init 之前先 virtio_fs_set_tag */
    struct fuse_server     *server;
    /* 所有队列都在 I/O 线程上依次处理，共用一份 */
    struct vq_seg           seg[VIRTIO_FS_QUEUE_SIZE];
    struct iovec            iov[VIRTIO_FS_QUEUE_SIZE];
};

/* 共享 host 目录 path，填好 f->vd，之后交给某个 transport 挂载。nr_vcpus 决定请求队
 * 列数。失败时已记日志 */
int virtio_fs_init(struct virtio_fs *f, const char *name, const char *path, unsigned nr_vcpus);

#endif /* VMM_VIRTIO_FS_H */
