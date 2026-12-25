/* include/virtio/p9.h — virtio 9P 设备：共享一个 host 目录
 *
 * 只有一个队列，每条 chain 是一条 9P 消息：设备可读的段是请求（T-message），设备可写
 * 的段放回复（R-message），交给 fs/p9_server.h 执行。配置空间是挂载时用的名字：
 *
 *   tag_len[2] tag[tag_len]       小端，tag 没有结尾的 0
 *
 * 这个设备不在 OASIS VirtIO 规范里，规范只登记了 device ID。以 Linux 的驱动
 * net/9p/trans_virtio.c 和 linux/virtio_9p.h 为准：驱动要求设备提供
 * VIRTIO_9P_MOUNT_TAG，没有它就不认这个设备。
 *
 * 设备复位时服务端忘掉 guest 的全部状态，所以 guest 没有卸载就重启，也不会留下打开的
 * host 文件。
 */
#ifndef VMM_VIRTIO_P9_H
#define VMM_VIRTIO_P9_H

#include <stdint.h>

#include "virtio/msgq.h"

struct p9_server;

#define VIRTIO_P9_TAG_MAX    255

/* Linux 的驱动一条消息最多用 128 个描述符，环比它大，几个进程的请求才能同时在途 */
#define VIRTIO_P9_QUEUE_SIZE VIRTIO_MSGQ_SEGS

struct virtio_p9 {
    struct virtio_dev  vd;
    struct {
        uint16_t       tag_len;
        char           tag[VIRTIO_P9_TAG_MAX];
    }                  cfg;
    struct p9_server  *server;
    struct virtio_msgq mq;
};

/* 以 tag 为名共享 host 目录 path，填好 p->vd，之后交给某个 transport 挂载。失败时已记
 * 日志 */
int virtio_p9_init(struct virtio_p9 *p, const char *name, const char *path, uint32_t owner,
                   const char *tag);

#endif /* VMM_VIRTIO_P9_H */
