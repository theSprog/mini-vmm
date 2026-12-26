# tests/mutants/vduse.py — VDUSE 设备的进程一侧的源码变异体，由 tests/mutate.py 读取
#
# breaks 引用的规定在 Linux 的 Documentation/userspace-api/vduse.rst 和 include/uapi/linux/vduse.h。

SERVER = "src/vduse/server.c"
IOVA = "src/vduse/iova.c"
VQ = "src/virtio/virtqueue.c"


def unit(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=["vduse_server_test"])


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="vduse", case=case)


MUTANTS = [
    # ---- 地址 ----
    unit("offset-ignored", "a region starts at the offset the kernel gives, not at 0",
         IOVA, "    *hva = r->base + r->offset + (iova - r->start);", "    *hva = r->base + (iova - r->start);"),
    unit("region-end-not-checked", "a buffer must lie in one region completely",
         IOVA, " && len - 1 <= r->last - iova", ""),
    unit("asks-every-time", "a region that is known is not asked for again",
         IOVA, "        if (!r->stale && contains(r, iova, len))\n", "        if (0)\n"),
    unit("stale-region-used", "after UPDATE_IOTLB the old mapping must not be used",
         IOVA, "        if (!r->stale && contains(r, iova, len))\n",
         "        if (contains(r, iova, len))\n"),
    unit("read-only-region-shared", "memory the driver may only be read from stays unchanged",
         IOVA, "e->perm == VDUSE_ACCESS_RO ? MAP_PRIVATE : MAP_SHARED", "MAP_SHARED"),
    unit("rings-unmapped-under-way", "a running ring keeps its mapping when the region changes",
         SERVER, "        if (!any_running(s->vd))\n            vduse_iova_trim(&s->iova);\n",
         "        vduse_iova_trim(&s->iova);\n"),
    unit("reset-keeps-mappings", "virtio-vdpa frees its memory at a reset without a message",
         SERVER, "        vduse_iova_invalidate(&s->iova, 0, UINT64_MAX);\n        vduse_iova_trim(&s->iova);\n        return VMM_OK;\n",
         "        return VMM_OK;\n"),

    # ---- 消息 ----
    unit("answer-without-id", "the answer carries the id of the message",
         SERVER, "    resp.request_id = req.request_id;\n", ""),
    unit("failure-not-reported", "a status that was refused is answered with FAILED",
         SERVER, "r == VMM_OK ? VDUSE_REQ_RESULT_OK : VDUSE_REQ_RESULT_FAILED", "VDUSE_REQ_RESULT_OK"),
    unit("features-not-read", "the driver's features are read when it sets FEATURES_OK",
         SERVER, "    if (added & VIRTIO_CONFIG_S_FEATURES_OK) {\n", "    if (0) {\n"),
    unit("refused-features-accepted", "FEATURES_OK with a feature that was not offered fails",
         SERVER, "        return VMM_ERR_INVAL;       /* 原因已由 virtio 层记下 */\n", "        ;\n"),
    unit("unused-queue-started", "a queue the driver did not enable is not started",
         SERVER, "    if (!info.ready)\n        return VMM_OK;\n", ""),
    unit("size-not-compared", "a queue size the device does not support is refused",
         SERVER, "    if (q->size == info.num)\n", "    if (1)\n"),
    unit("kick-not-registered", "the kernel needs an eventfd to pass on a kick",
         SERVER, "    if (ioctl(s->fd, VDUSE_VQ_SETUP_KICKFD, &kick) != 0) {\n", "    if (kick.fd < 0) {\n"),
    unit("state-of-running-queue", "GET_VQ_STATE of a running queue gives the next index to take",
         SERVER, "    if (s->vd->queues[state->index].enabled) {\n", "    if (0) {\n"),
    unit("broken-device-ignored", "EPOLLERR means that the kernel no longer uses the device",
         SERVER, "    if (events & EPOLLERR) {\n", "    if (0) {\n"),
    unit("interrupt-not-sent", "a completion is announced to the driver",
         SERVER, "    if (ioctl(s->fd, VDUSE_VQ_INJECT_IRQ, &index) != 0 && errno != EINVAL)\n",
         "    if (index > 1000)\n"),

    # ---- 创建 ----
    unit("no-access-platform", "vduse refuses a device without ACCESS_PLATFORM",
         SERVER, "    vd->dev_features  |= BIT(VIRTIO_F_ACCESS_PLATFORM);\n", ""),
    unit("queue-size-not-set", "VDUSE_VQ_SETUP gives the kernel the size of each queue",
         SERVER, ".max_size = s->vd->queue_size };", ".max_size = 0 };"),
    unit("does-not-wait-for-udev", "the node becomes accessible after udev has run",
         SERVER, "(errno == EACCES || errno == ENOENT) && (left", "errno == ENOENT && (left"),
    unit("watch-after-open", "a change between the open and the watch must not be lost",
         SERVER, "IN_ATTRIB | IN_CREATE | IN_MOVED_TO", "IN_CREATE | IN_MOVED_TO"),
    unit("failed-device-left-behind", "a device that cannot be served is removed again",
         SERVER, "        if (!existed)\n            destroy_device(s);\n", ""),
    unit("foreign-device-removed", "a device that existed before is kept when the start fails",
         SERVER, "        if (!existed)\n            destroy_device(s);\n", "        destroy_device(s);\n"),
    unit("removed-while-open", "a device can only be removed after its node is closed",
         SERVER, "    close(s->fd);\n    destroy_device(s);\n",
         "    destroy_device(s);\n    close(s->fd);\n"),

    # ---- 接管 ----
    unit("shape-not-compared", "a device with more queues than the new server has is refused",
         SERVER, "    if (qi == s->vd->nr_queues && queue_info(s, qi, &info) != 0 && errno == EINVAL)\n",
         "    if (qi == s->vd->nr_queues && (queue_info(s, qi, &info), true))\n"),
    unit("running-device-not-noticed", "a driver that is running sends no message to a new server",
         SERVER, "    if (ioctl(s->fd, VDUSE_DEV_INJECT_CONFIG_IRQ) != 0) {\n        vmm_info",
         "    if (1) {\n        vmm_info"),
    unit("interrupt-owed", "a completion the dead server did not announce is announced",
         SERVER, "        virtio_queue_raise(s->vd, qi);\n", "        ;\n"),
    unit("starts-at-zero", "the new server goes on at the position in the used ring",
         SERVER, "    vq_split_resume(&q->vq);\n", ""),
    unit("position-of-the-driver", "requests that were taken and not finished are done again",
         VQ, "    uint16_t idx = vq_ld16(&q->split.used->idx);\n",
         "    uint16_t idx = vq_ld16(&q->split.avail->idx);\n"),
    unit("completions-at-zero", "completions are written after those of the dead server",
         VQ, "    q->split.used_idx       = idx;\n", ""),
    unit("broken-device-not-replaced", "a device the kernel has given up on is created anew",
         SERVER, "        errno == EPERM) {", "        errno == EPERM && 0) {"),
    unit("replaces-every-device", "only a device the kernel has given up on is replaced",
         SERVER, " && ioctl(s->fd, VDUSE_DEV_GET_FEATURES, &f) != 0 &&\n        errno == EPERM) {",
         " && (f = 1)) {"),

    # ---- 和真实的内核、驱动一起 ----
    e2e("e2e-starts-at-zero", "a new server continues at used.idx",
        SERVER, "    vq_split_resume(&q->vq);\n", "",
        case="the server is killed five times under load"),
    e2e("e2e-kick-not-registered", "the kernel needs an eventfd to pass the driver's kicks on",
        SERVER, "    if (ioctl(s->fd, VDUSE_VQ_SETUP_KICKFD, &kick) != 0) {",
        "    if (kick.fd < 0) {",
        case="a disk with the size and the queues of the server"),
    e2e("e2e-broken-device-stays", "a device the kernel has given up on is created anew",
        SERVER, "        errno == EPERM) {", "        errno == EPERM && 0) {",
        case="a message nobody answers breaks the device"),
    e2e("e2e-memory-copied", "the guest's memory is shared with the server, not copied",
        IOVA, "e->perm == VDUSE_ACCESS_RO ? MAP_PRIVATE : MAP_SHARED",
        "e->last == 0xfffffff ? MAP_PRIVATE : MAP_SHARED",
        case="a guest writes while the server is killed five times"),
]
