/* include/virtio/fs.h — VMM 自己提供的 virtio 文件系统
 *
 * 队列里的每条 chain 是一个 FUSE 请求：设备可读的段是请求，设备可写的段放回复，交
 * 给 fs/fuse_server.h 在一个 host 目录上执行。这里只管 chain 和配置空间，不解释请
 * 求。FORGET 没有回复，chain 里没有设备可写的段，还回去时 written 是 0。
 *
 * 设备复位时服务端忘掉 guest 的全部状态，所以 guest 没有卸载就重启，也不会留下打开
 * 的 host 文件。
 *
 * 每个 vCPU 一个请求队列让 guest 各 CPU 不争同一把队列锁、完成中断回到发起的 CPU；请求
 * 本身仍然一个接一个执行，因为它们共用服务端的 inode 表和打开的文件，所以全部队列在一
 * 个组里。
 */
#ifndef VMM_VIRTIO_FS_H
#define VMM_VIRTIO_FS_H

#include "virtio/fs_config.h"
#include "virtio/msgq.h"

struct fuse_server;

struct virtio_fs {
    struct virtio_dev       vd;
    struct virtio_fs_config cfg;    /* init 之前先 virtio_fs_set_tag */
    struct fuse_server     *server;
    struct virtio_msgq      mq;
};

/* 共享 host 目录 path，填好 f->vd，之后交给某个 transport 挂载。nr_vcpus 决定请求队
 * 列数。失败时已记日志 */
int virtio_fs_init(struct virtio_fs *f, const char *name, const char *path, uint32_t owner,
                   unsigned nr_vcpus);

#endif /* VMM_VIRTIO_FS_H */
