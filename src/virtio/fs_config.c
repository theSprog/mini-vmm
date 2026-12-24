/* src/virtio/fs_config.c — 见 include/virtio/fs_config.h */
#include <endian.h>
#include <string.h>

#include "vmm.h"
#include "virtio/fs_config.h"

int virtio_fs_set_tag(struct virtio_fs_config *cfg, const char *tag, const char *name)
{
    size_t len = strlen(tag);

    if (len == 0 || len > sizeof(cfg->tag)) {
        vmm_err("%s: tag= must be 1 to %zu bytes, got %zu", name, sizeof(cfg->tag), len);
        return VMM_ERR_INVAL;
    }
    /* 占满时没有结尾的 0，这是规范的格式 */
    memcpy(cfg->tag, tag, len);
    return VMM_OK;
}

void virtio_fs_set_queues(struct virtio_fs_config *cfg, unsigned nr_queues, const char *name)
{
    cfg->num_request_queues = htole32(nr_queues - VIRTIO_FS_HIPRIO_QUEUES);
    vmm_info("%s: file system \"%.*s\", %u request queues", name, (int)sizeof(cfg->tag),
             (const char *)cfg->tag, nr_queues - VIRTIO_FS_HIPRIO_QUEUES);
}
