/* src/virtio/p9.c — virtio 9P 设备，见 include/virtio/p9.h */
#include <endian.h>
#include <stddef.h>
#include <string.h>
#include <linux/virtio_9p.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "fs/p9_server.h"
#include "virtio/p9.h"

_Static_assert(offsetof(struct virtio_p9, vd) == 0, "vd is cast back to struct virtio_p9");
_Static_assert(offsetof(struct virtio_p9, cfg.tag) - offsetof(struct virtio_p9, cfg) == 2,
               "config layout");

static int p9_handle(void *server, const struct iovec *in, int n_in, const struct iovec *out,
                     int n_out, bool *slow)
{
    return p9_server_handle(server, in, n_in, out, n_out, slow);
}

static bool p9_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    return virtio_msgq_run(&((struct virtio_p9 *)vd)->mq, vd, qi);
}

static void p9_reset(struct virtio_dev *vd)
{
    p9_server_reset(((struct virtio_p9 *)vd)->server);
}

static const struct virtio_dev_ops p9_ops = {
    .handle_queue = p9_handle_queue,
    .reset        = p9_reset,
};

int virtio_p9_init(struct virtio_p9 *p, const char *name, const char *path, uint32_t owner,
                   const char *tag)
{
    const size_t len = strlen(tag);
    struct virtio_dev *vd = &p->vd;

    if (len == 0 || len > VIRTIO_P9_TAG_MAX) {
        vmm_err("%s: tag= must be 1 to %d bytes, got %zu", name, VIRTIO_P9_TAG_MAX, len);
        return VMM_ERR_INVAL;
    }
    p->server = p9_server_new(path, owner, name);
    if (!p->server)
        return VMM_ERR_SYS;
    p->mq.handle    = p9_handle;
    p->mq.server    = p->server;
    p->mq.min_shape = "9P message needs a 7-byte header and room for an 11-byte reply";
    p->cfg.tag_len  = htole16((uint16_t)len);
    memcpy(p->cfg.tag, tag, len);

    vd->name         = name;
    vd->device_id    = VIRTIO_ID_9P;
    vd->ops          = &p9_ops;
    vd->dev_features = 1ull << VIRTIO_9P_MOUNT_TAG;
    vd->nr_queues    = 1;
    vd->queue_size   = VIRTIO_P9_QUEUE_SIZE;
    /* 9P 用 tag 对应请求和回复，服务端可以按任意次序回复 */
    vd->unordered_queues = ~0u;
    vd->config       = &p->cfg;
    vd->config_len   = (uint32_t)(sizeof(p->cfg.tag_len) + len);
    virtio_group_all(vd);
    vmm_info("%s: sharing %s as \"%s\"", name, path, tag);
    return VMM_OK;
}
