/* src/vhost/user_fs.c — 由 vhost-user 后端进程提供的 virtio 文件系统，见
 * include/vhost/user_fs.h */
#include <endian.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "vhost/user_fs.h"

#define HIPRIO_QUEUES 1

static const struct vhost_user_class fs_class = {
    .device_id    = VIRTIO_ID_FS,
    .queue_size   = VHOST_USER_FS_QUEUE_SIZE,
    .fixed_queues = HIPRIO_QUEUES,
    .config_len   = sizeof(struct virtio_fs_config),
};

int vhost_user_fs_set_tag(struct vhost_user_fs *f, const char *tag, const char *name)
{
    size_t len = strlen(tag);

    if (len == 0 || len > sizeof(f->cfg.tag)) {
        vmm_err("%s: tag= must be 1 to %zu bytes, got %zu", name, sizeof(f->cfg.tag), len);
        return VMM_ERR_INVAL;
    }
    /* 占满时没有结尾的 0，这是规范的格式 */
    memcpy(f->cfg.tag, tag, len);
    return VMM_OK;
}

int vhost_user_fs_open(struct vhost_user_fs *f, const char *path, const char *name,
                       struct vmm_vm *vm, struct event_loop *loop)
{
    int r = vhost_user_open(&f->vu, path, &fs_class, 0, &f->cfg, name, vm, loop);

    if (r != VMM_OK)
        return r;
    f->cfg.num_request_queues = htole32(f->vu.vd.nr_queues - HIPRIO_QUEUES);
    vmm_info("%s: file system \"%.*s\", %u request queues", name, (int)sizeof(f->cfg.tag),
             (const char *)f->cfg.tag, le32toh(f->cfg.num_request_queues));
    return VMM_OK;
}
