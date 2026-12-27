# tests/mutants/vhost-user-blk.py — 里程碑 vhost-user-blk 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是 QEMU docs/interop/vhost-user.rst 和 OASIS VirtIO 的 Device Status、Virtqueue
# Reset 两节。front end 由 vhost_user_test 挡住，back end 由 vhost_user_backend_test
# 挡住，消息的收发两边都用到。真实后端上才看得出的后果和命令行胶水由 e2e 挡住。

U = "src/vhost/user.c"
D = "src/vhost/user_dev.c"
MSG = "src/vhost/user_msg.c"
UBLK = "src/vhost/user_blk.c"
BE = "src/vhost/user_backend.c"
MAIN = "src/vhost/user_blk_main.c"
GLUE = "src/virtio/blk_device.c"
BIND = "src/virtio/bind.c"
TF = ["vhost_user_test"]
TB = ["vhost_user_backend_test"]
E2E = "vhost-user-blk"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    # ---- 消息 ----
    m("version-missing", "every message carries protocol version 1", MSG,
      "(m->hdr.flags & ~VHOST_USER_VERSION_MASK) | VHOST_USER_VERSION;",
      "m->hdr.flags & ~VHOST_USER_VERSION_MASK;", tests=TB),
    m("version-unchecked", "a message of another protocol version is malformed", MSG,
      "(m->hdr.flags & VHOST_USER_VERSION_MASK) != VHOST_USER_VERSION", "0", tests=TF),
    m("payload-unbounded", "a payload longer than the buffer must not be received", MSG,
      "m->hdr.size > PAYLOAD_MAX", "0", tests=TF),
    m("fds-truncated-ok", "more fds than the protocol allows is an error", MSG,
      "if (mh.msg_flags & MSG_CTRUNC)", "if (0)", tests=TF),
    m("fds-leak-on-error", "fds of a refused message are closed", MSG,
      "    if (r != VMM_OK)\n        vhost_user_close_fds(m);\n", "", tests=TF),
    m("fds-inherited", "received fds are close-on-exec", MSG,
      "MSG_CMSG_CLOEXEC", "0", tests=TF),
    m("short-read", "a stream socket may return part of a message", MSG,
      "        len -= (size_t)n;\n    }", "        break;\n    }", tests=TF),
    # ---- front end：打开 ----
    m("features-unmasked", "only bits the front end needs no help for reach the guest", D,
      "vu->features & (cls->features | VHOST_RING_FEATURES)", "vu->features", tests=TF),
    m("reply-ack-optional", "without REPLY_ACK a failed message goes unnoticed", U,
      "BIT(VHOST_USER_PROTOCOL_F_REPLY_ACK) |\n", "0 |\n", tests=TF),
    m("config-always-needed", "a device with its own config space needs no CONFIG", U,
      "(with_config ? BIT(VHOST_USER_PROTOCOL_F_CONFIG) : 0)",
      "BIT(VHOST_USER_PROTOCOL_F_CONFIG)", tests=TF),
    m("protocol-ack-everything", "only features the front end implements are acknowledged", U,
      "vu->protocol = need | (have & BIT(VHOST_USER_PROTOCOL_F_MQ));", "vu->protocol = have;",
      tests=TF),
    m("queue-num-without-mq", "GET_QUEUE_NUM exists only with the MQ protocol feature", U,
      "return vu->protocol & BIT(VHOST_USER_PROTOCOL_F_MQ)\n", "return 1\n", tests=TF),
    m("too-many-queues", "more queues than the back end has cannot work", D,
      "if (want > max) {", "if (0) {", tests=TF),
    m("queues-limit-off-by-one", "all VIRTIO_MAX_QUEUES queues can be used", D,
      "        max = VIRTIO_MAX_QUEUES;\n", "        max = VIRTIO_MAX_QUEUES - 1;\n", tests=TF),
    m("mmap-offset-zero", "each region starts at its own offset in the RAM file", U,
      ".mmap_offset = s->fd_offset,", ".mmap_offset = 0,", tests=TF),
    m("region-gpa-as-user-addr", "rings are addressed by the VMM's virtual address", U,
      ".user_addr   = (uintptr_t)s->hva,", ".user_addr   = s->gpa,", tests=TF),
    m("region-limit", "the memory table holds 8 regions", U,
      "if (m.nr_fds == VHOST_USER_MAX_REGIONS) {", "if (m.nr_fds + 1 == VHOST_USER_MAX_REGIONS) {", tests=TF),
    m("private-ram-accepted", "another process cannot map private RAM", U,
      "if (vm->mem.ram_fd < 0) {", "if (0) {", tests=TF),
    m("empty-config-accepted", "an empty GET_CONFIG reply is an error", U,
      "if (r == VMM_OK && m->hdr.size != reply_size) {", "if (0) {", tests=TF),
    # ---- front end：启动 ----
    m("bit30-missing", "without bit 30 the back end enables every ring by itself", U,
      "features | BIT(VHOST_USER_F_PROTOCOL_FEATURES))", "features)", tests=TF),
    m("kick-before-enable", "the ring starts at KICK, everything else goes first", U,
      """        ring_enable(vu, qi, enable) != VMM_OK ||
        /* 后端收到 KICK 就开始处理，所以放在最后 */
        set_vring_fd(vu, VHOST_USER_SET_VRING_KICK, qi, q->kick_fd) != VMM_OK)""",
      """        set_vring_fd(vu, VHOST_USER_SET_VRING_KICK, qi, q->kick_fd) != VMM_OK ||
        ring_enable(vu, qi, enable) != VMM_OK)""", tests=TF),
    m("no-start-kick", "requests posted before the ring started need a kick",
      "src/virtio/virtio.c", "            queue_signal(&vd->queues[i]);\n", "            ;\n",
      tests=TF),
    m("used-avail-swapped", "SET_VRING_ADDR has the used ring before the avail ring", U,
      ".avail_user_addr = (uintptr_t)hva[1],\n        .used_user_addr  = (uintptr_t)hva[2],",
      ".avail_user_addr = (uintptr_t)hva[2],\n        .used_user_addr  = (uintptr_t)hva[1],",
      tests=TF),
    m("disabled-queue-started", "a queue the driver did not enable has no rings", D,
      "if (vd->queues[qi].enabled && vhost_user_ring_start(",
      "if (vhost_user_ring_start(", tests=TF),
    m("refusal-ignored", "a nonzero reply means the message failed", U,
      "if (r == VMM_OK && m->u64) {", "if (0) {", tests=TF),
    m("stale-call-fd", "a restarted ring needs its call eventfd again", U,
      "    r->call.given = -1;\n", "", tests=TF),
    m("irqfd-change-dropped", "masking or moving a vector changes the call eventfd", U,
      "        if (vu->ring[qi].started)\n            vhost_call_sync(",
      "        if (0)\n            vhost_call_sync(", tests=TF),
    # ---- front end：停止 ----
    m("no-drain", "a back end may answer GET_VRING_BASE with requests still in flight", U,
      "        ring_drain(vu, qi);\n", "        ;\n", tests=TF),
    m("drain-without-kick", "the ring may hold requests the driver has not kicked", U,
      "    signal_fd(vu, vu->vd->queues[qi].kick_fd);\n    clock", "    clock", tests=TF),
    m("drain-bad-index", "an index further than the ring size is no request to wait for", U,
      "return n <= r->size ? n : 0;", "return n;", tests=TF),
    m("drain-failed-ring", "a ring reported broken never finishes", U,
      "if (vu->completes && !vu->dead && !r->failed)",
      "if (vu->completes && !vu->dead)", tests=TF),
    m("drain-ignores-hangup", "waiting ends when the back end is gone", U,
      "{ .fd = vu->sock, .events = POLLRDHUP }", "{ .fd = -1, .events = POLLRDHUP }", tests=TF),
    m("stale-ring-error", "an error of the previous run must not break the reset device", U,
      "    vhost_eventfd_read(r->err_fd, vu->vd->name);\n", "", tests=TF),
    m("ring-not-stopped", "after a reset the back end must not touch the ring", U,
      "    if (!vu->dead)\n        get(vu, &m, sizeof(m.state));\n", "", tests=TF),
    # ---- front end：出错 ----
    m("disconnect-silent", "a dead back end must be reported to the driver", U,
      "    if (vu->vd->transport)\n", "    if (0)\n",
      tests=TF),
    m("dead-device-negotiates", "nobody serves the rings of a dead back end", D,
      "    if (vu->dead) {\n        vmm_guest_warn(\"%s: FEATURES_OK",
      "    if (0) {\n        vmm_guest_warn(\"%s: FEATURES_OK", tests=TF),
    m("socket-spins", "a closed socket stays ready, it must leave the event loop", U,
      "    evl_del(vu->vd->loop, fd);\n    close(fd);\n    vu->sock = -1;\n", "", tests=TF),
    m("wrong-reply-accepted", "a reply to another request means the stream is out of step", U,
      "m->hdr.request != req || ", "", tests=TF),
    m("request-as-reply", "a message without the reply flag is not a reply", U,
      " || !(m->hdr.flags & VHOST_USER_REPLY)", "", tests=TF),
    m("ring-error-ignored", "VRING_ERR is the only sign that the back end gave up on a ring", U,
      "    if (vhost_eventfd_read(fd, vd->name) && r->started) {",
      "    if (vhost_eventfd_read(fd, vd->name) && 0) {", tests=TF),
    m("failed-forever", "a restarted ring can be waited for again", U,
      "    r->failed = false;\n", "", tests=TF),
    m("num-queues-of-back-end", "the driver must not look for queues the transport lacks", UBLK,
      "    b->cfg.num_queues = htole16((uint16_t)b->dev.vd.nr_queues);\n", "", tests=TF),
    # ---- back end：内存表 ----
    m("region-past-eof", "touching a mapping past the end of the file kills the process", BE,
      "fstat(fd, &st) != 0 || end > (uint64_t)st.st_size", "fstat(fd, &st) != 0", tests=TB),
    m("region-overflow", "offset + size must not wrap", BE,
      "__builtin_add_overflow(r->mmap_offset, r->size, &end)",
      "(end = r->mmap_offset + r->size, false)", tests=TB),
    m("fd-count", "every region comes with its own fd", BE,
      " ||\n        m->memory.nr != m->nr_fds) {", ") {", tests=TB),
    m("buffer-past-region", "a guest buffer must end inside its region", BE,
      " && len <= r->size - (gpa - r->gpa)", "", tests=TB),
    m("offset-ignored", "a region starts at its offset in the file", BE,
      "*hva = t->map[i].base + r->mmap_offset + (gpa - r->gpa);",
      "*hva = t->map[i].base + (gpa - r->gpa);", tests=TB),
    m("ring-addr-as-gpa", "ring addresses are the front end's virtual addresses", BE,
      "*gpa = r->gpa + (addr - r->user_addr);", "*gpa = addr;", tests=TB),
    m("old-table-unmapped", "running rings still use the mapping of the old table", BE,
      "if (b->mem && !any_running(b)) {", "if (b->mem) {", tests=TB),
    m("old-table-kept", "replaced tables are unmapped once nothing runs", BE,
      "    replace_fd(&b->ring[qi].call_fd, -1);\n    memory_trim(b);\n",
      "    replace_fd(&b->ring[qi].call_fd, -1);\n", tests=TB),
    # ---- back end：环 ----
    m("enable-ignored", "a started ring stays idle until it is enabled", BE,
      "    if (!r->enabled)\n        return VMM_OK;\n", "", tests=TB),
    m("disable-ignored", "a disabled ring does not take requests", BE,
      "evl_mod(b->loop, r->kick_fd, r->enabled ? EPOLLIN : 0);",
      "evl_mod(b->loop, r->kick_fd, EPOLLIN);", tests=TB),
    m("no-first-look", "requests may be waiting before the ring starts", BE,
      "    /* 启动之前驱动可能已经放了请求 */\n    virtio_kick(b->vd, qi);\n", "", tests=TB),
    m("legacy-enable-needed", "without PROTOCOL_FEATURES no SET_VRING_ENABLE is sent", BE,
      "if (!(f & BIT(VHOST_USER_F_PROTOCOL_FEATURES)))", "if (0)", tests=TB),
    m("base-zero", "GET_VRING_BASE reports where the ring stopped", BE,
      "q->enabled ? vq_split_next_avail(&q->vq) : 0", "0", tests=TB),
    m("stopped-ring-runs", "GET_VRING_BASE stops the ring", BE,
      "    virtio_queue_disable(b->vd, qi);\n    drop_kick(&b->ring[qi]);\n", "", tests=TB),
    m("base-accepted", "a ring that would start at the wrong index must be refused", BE,
      "    if (base == 0)\n        return VMM_OK;", "    if (1)\n        return VMM_OK;", tests=TB),
    m("ring-size-truncated", "the ring size is a 32-bit field", BE,
      "    if (num <= UINT16_MAX)\n        virtio_queue_set_size(b->vd, qi, (uint16_t)num);\n"
      "    if (b->vd->queues[qi].size == num)",
      "    virtio_queue_set_size(b->vd, qi, (uint16_t)num);\n"
      "    if (b->vd->queues[qi].size == (uint16_t)num)", tests=TB),
    m("ring-index-unchecked", "the front end can name a ring that does not exist", BE,
      "if (qi >= b->vd->nr_queues) {", "if (0) {", tests=TB),
    m("one-ring-reports", "every ring stops when the device needs a reset", BE,
      "        signal_fd(to_backend(vd)->ring[qi].err_fd);",
      "        if (qi == 0) signal_fd(to_backend(vd)->ring[qi].err_fd);", tests=TB),
    m("features-change-while-running", "running rings use the negotiated features", BE,
      "        if (f == b->features)\n", "        if (1)\n", tests=TB),
    # ---- back end：回复 ----
    m("ack-not-negotiated", "NEED_REPLY means nothing before REPLY_ACK is negotiated", BE,
      "    ack = (m.hdr.flags & VHOST_USER_NEED_REPLY) &&\n"
      "          (b->protocol & BIT(VHOST_USER_PROTOCOL_F_REPLY_ACK));",
      "    ack = m.hdr.flags & VHOST_USER_NEED_REPLY;", tests=TB),
    m("failure-acknowledged", "the reply tells whether the message worked", BE,
      "m.u64 = r != VMM_OK;", "m.u64 = 0;", tests=TB),
    m("payload-unchecked", "fields the peer did not send must not be used", BE,
      "    if (payload_ok(&m)) {", "    if (1) {", tests=TB),
    m("config-out-of-range", "a config range that does not exist is answered empty", BE,
      "        m->hdr.size = 0;\n        return;\n", "        c->size = 0;\n", tests=TB),
    m("silent-failure-continues", "a failure without a reply must end the connection", BE,
      "    if (r != VMM_OK)\n        finish(b,", "    if (0)\n        finish(b,", tests=TB),
    # ---- e2e ----
    m("e2e-drain-does-not-wait", "qemu-storage-daemon stops a ring with requests in flight", U,
      "    while (ring_pending(r, avail)) {\n", "    while (0) {\n", suite=E2E,
      case="重启时有在途请求"),
    m("e2e-num-queues-dropped", "num-queues= sets the number of rings", GLUE,
      "vhost_user_blk_open(&d->user, d->user_path, d->nr_queues,",
      "vhost_user_blk_open(&d->user, d->user_path, 0,", suite=E2E,
      case="num-queues= 超过后端的队列数时报错"),
    m("e2e-packed-accepted", "the back end chooses the ring format", BIND,
      '{ "vdpa", "vhost-user" }', '{ "vdpa" }', suite=E2E,
      case="vhost-user= 不接受 packed=on"),
    m("e2e-read-only-dropped", "--read-only protects the image", MAIN,
      "blk.read_only = c.read_only;", "blk.read_only = false;", suite=E2E,
      case="guest 看到只读磁盘，写不进镜像"),
    m("e2e-segments-over-queue", "the back end limits the segments of a request to a ring of 128", MAIN,
      "disk.cfg.seg_max = htole32(SEG_MAX);", "", suite=E2E,
      case="读写、重启后重新交出队列"),
]
