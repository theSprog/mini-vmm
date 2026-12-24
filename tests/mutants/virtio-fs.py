# tests/mutants/virtio-fs.py — 里程碑 virtio-fs 的源码变异体，由 tests/mutate.py
# 读取
#
# 判据是 OASIS VirtIO 的 File System Device（队列布局、配置空间）。协议部分和
# vhost-user 磁盘共用，这里只变异文件系统特有的：专用队列的计数、配置空间、胶水。

U = "src/vhost/user.c"
FS = "src/vhost/user_fs.c"
FSH = "include/vhost/user_fs.h"
GLUE = "src/virtio/fs_device.c"
TF = ["vhost_user_test"]
E2E = "virtio-fs"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    m("fixed-queues-not-added", "the hiprio queue comes on top of a queue per vCPU", U,
      "vu->vd.nr_queues = fixed + want;", "vu->vd.nr_queues = want;", tests=TF),
    m("fixed-queues-not-reserved", "hiprio takes one of the back end's queues", U,
      "    max -= fixed;\n", "", tests=TF),
    m("hiprio-alone-accepted", "a file system needs a request queue", U,
      "if (max <= fixed) {", "if (max == 0) {", tests=TF),
    m("no-hiprio-queue", "queue 0 carries no ordinary requests", FS,
      "#define HIPRIO_QUEUES 1", "#define HIPRIO_QUEUES 0", tests=TF),
    m("request-queues-with-hiprio", "num_request_queues does not count hiprio", FS,
      "htole32(f->vu.vd.nr_queues - HIPRIO_QUEUES)", "htole32(f->vu.vd.nr_queues)", tests=TF),
    m("tag-terminated", "a tag may use all 36 bytes", FS,
      "len > sizeof(f->cfg.tag)", "len >= sizeof(f->cfg.tag)", tests=TF),
    m("tag-too-long", "37 bytes do not fit", FS,
      "len > sizeof(f->cfg.tag)", "len > sizeof(f->cfg.tag) + 1", tests=TF),
    m("tag-empty", "the guest cannot mount an empty tag", FS, "len == 0 || ", "", tests=TF),
    m("notification-offered", "with NOTIFICATION queue 1 is not a request queue", FS,
      "    .queue_size   = VHOST_USER_FS_QUEUE_SIZE,\n",
      "    .queue_size   = VHOST_USER_FS_QUEUE_SIZE,\n    .features     = 1,\n", tests=TF),
    m("config-from-back-end", "virtiofsd without --tag has no config space", FS,
      "    .queue_size   = VHOST_USER_FS_QUEUE_SIZE,\n",
      "    .queue_size   = VHOST_USER_FS_QUEUE_SIZE,\n    .backend_config = true,\n", tests=TF),
    m("small-queue", "a 1 MiB request needs more than 256 descriptors", FSH,
      "#define VHOST_USER_FS_QUEUE_SIZE 1024", "#define VHOST_USER_FS_QUEUE_SIZE 128", tests=TF),
    # ---- e2e ----
    m("e2e-tag-ignored", "the guest mounts by the tag of the command line", GLUE,
      "vhost_user_fs_set_tag(&d->fs, tag, name)", 'vhost_user_fs_set_tag(&d->fs, "fs", name)',
      suite=E2E),
    m("e2e-mmio-on-pci", "virtio-fs-mmio is a virtio-mmio device", GLUE,
      'VIRTIO_BIND_MMIO, "virtio-fs-mmio"', 'VIRTIO_BIND_PCI, "virtio-fs-mmio"', suite=E2E),
]
