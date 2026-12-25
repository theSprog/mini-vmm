# tests/mutants/virtqueue-packed.py — 里程碑 virtqueue-packed 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是 VirtIO 1.3 第 2.8 节：可用与已用由 AVAIL、USED 两位和双方各自的
# wrap counter 判断（初值 1，走过环尾翻转），used 描述符写在设备自己的位置上、
# 按 buffer 占的项数前进，WRITE 表示写过数据，一批里第一个最后标记；indirect
# 表项只认 WRITE，INDIRECT 不能出现在 NEXT 串起来的 chain 里；driver event
# suppression 的 DISABLE、DESC（需要 EVENT_IDX）和 off_wrap 的 wrap 位。
# 另有 transport 侧的三处：只在设备打开 ring_packed 时提供第 34 位，协商了它
# Queue Size 可以不是 2 的幂，virtqueue 按协商结果选格式。
# 单元 mutant 由 virtqueue_packed_test 和 virtio_pci_test 挡住。
#
# 设备选项到 virtio 层的连线和 vdpa= 的拒绝要真实启动才看得出来，是 e2e
# mutant（suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py virtqueue-packed

VQP = "src/virtio/virtqueue_packed.c"
VIRTIO = "src/virtio/virtio.c"
BIND = "src/virtio/bind.c"
T = ["virtqueue_packed_test"]
PCI = ["virtio_pci_test"]

MUTANTS = [
    dict(
        name="avail-ignores-used-bit",
        breaks="2.8.1: a descriptor is available only when USED differs from the wrap counter",
        file=VQP,
        old="    return !!(flags & PD_F_AVAIL) == wrap && !!(flags & PD_F_USED) != wrap;",
        new="    return !!(flags & PD_F_AVAIL) == wrap;",
        tests=T,
    ),
    dict(
        name="wrap-never-flips",
        breaks="2.8.1: each side flips its wrap counter when it passes the end of the ring",
        file=VQP,
        old="        *wrap = !*wrap;\n",
        new="",
        tests=T,
    ),
    dict(
        name="wrap-one-late",
        breaks="2.8.1: the last slot of the ring is num - 1",
        file=VQP,
        old="    if (p >= q->cfg.num) {",
        new="    if (p > q->cfg.num) {",
        tests=T,
    ),
    dict(
        name="avail-wrap-starts-0",
        breaks="2.8.1: the driver wrap counter starts at 1",
        file=VQP,
        old="    q->packed.avail_wrap = true;",
        new="    q->packed.avail_wrap = false;",
        tests=T,
    ),
    dict(
        name="used-wrap-starts-0",
        breaks="2.8.1: the device wrap counter starts at 1, used flags carry it in AVAIL and USED",
        file=VQP,
        old="    q->packed.used_wrap  = true;",
        new="    q->packed.used_wrap  = false;",
        tests=T,
    ),
    dict(
        name="size-zero-accepted",
        breaks="2.8.10.1: Queue Size is at least 1",
        file=VQP,
        old="    if (n == 0 || n > VQ_MAX_SIZE) {",
        new="    if (n > VQ_MAX_SIZE) {",
        tests=T,
    ),
    dict(
        name="desc-ring-unaligned",
        breaks="2.8.10.1: the descriptor ring is 16-byte aligned",
        file=VQP,
        old='q->cfg.desc_gpa, 16 * n, 16, &desc)',
        new='q->cfg.desc_gpa, 16 * n, 1, &desc)',
        tests=T,
    ),
    dict(
        name="used-advances-one",
        breaks="2.8.6: the device's used position skips as many slots as the buffer took",
        file=VQP,
        old="    advance(q, &q->packed.next_used, &q->packed.used_wrap, ref->ndesc);",
        new="    advance(q, &q->packed.next_used, &q->packed.used_wrap, 1);",
        tests=T,
    ),
    dict(
        name="used-write-flag-missing",
        breaks="2.8.3: WRITE in a used descriptor tells the driver data was written",
        file=VQP,
        old="        flags |= VQ_DESC_F_WRITE;\n",
        new="",
        tests=T,
    ),
    dict(
        name="batch-first-published-early",
        breaks="2.8.9: the first used descriptor of a batch is marked last",
        file=VQP,
        old="    if (q->packed.batch_open) {",
        new="    if (1) {",
        tests=T,
    ),
    dict(
        name="batch-never-closes",
        breaks="every flush publishes its own batch; the next push starts a new one",
        file=VQP,
        old="    q->packed.batch_open = false;\n}",
        new="}",
        tests=T,
    ),
    dict(
        name="indirect-own-write-used",
        breaks="2.8.7: the WRITE flag of the INDIRECT descriptor itself is ignored",
        file=VQP,
        old=".write = t.flags & VQ_DESC_F_WRITE };",
        new=".write = (t.flags | d->flags) & VQ_DESC_F_WRITE };",
        tests=T,
    ),
    dict(
        name="indirect-in-chain-accepted",
        breaks="2.8.19: an INDIRECT descriptor is not part of a NEXT-linked chain",
        file=VQP,
        old="            if (ndesc > 1 || (flags & VQ_DESC_F_NEXT))",
        new="            if (0)",
        tests=T,
    ),
    dict(
        name="chain-into-unavailable",
        breaks="2.8.17: every descriptor of a chain is available once its head is",
        file=VQP,
        old="        if (!desc_avail(flags, wrap)) {\n            load_ring_desc",
        new="        if (0) {\n            load_ring_desc",
        tests=T,
    ),
    dict(
        name="rewind-drops-wrap",
        breaks="vq_rewind returns to the receipt's position and wrap counter",
        file=VQP,
        old="    q->packed.avail_wrap = first->cursor & CURSOR_WRAP;",
        new="    q->packed.avail_wrap = true;",
        tests=T,
    ),
    dict(
        name="disable-ignored",
        breaks="2.8.10: driver flags DISABLE suppress used buffer notifications",
        file=VQP,
        old="    if (flags == EV_DISABLE)\n        return false;",
        new="    if (0)\n        return false;",
        tests=T,
    ),
    dict(
        name="desc-without-event-idx",
        breaks="2.8.10: DESC is only valid when VIRTIO_F_EVENT_IDX was negotiated",
        file=VQP,
        old="    if (flags != EV_DESC || !q->cfg.event_idx)",
        new="    if (flags != EV_DESC)",
        tests=T,
    ),
    dict(
        name="event-range-inclusive",
        breaks="2.8.10: DESC fires when the named slot is among the newly used ones, not the next one",
        file=VQP,
        old="    return (x + m - from) % m < (to + m - from) % m;",
        new="    return (x + m - from) % m <= (to + m - from) % m;",
        tests=T,
    ),
    dict(
        name="event-wrap-ignored",
        breaks="2.8.10: bit 15 of off_wrap names the lap of the event position",
        file=VQP,
        old="lin(q, ow & ~EV_WRAP, ow & EV_WRAP)",
        new="lin(q, ow & ~EV_WRAP, q->packed.used_wrap)",
        tests=T,
    ),
    dict(
        name="kick-disable-noop",
        breaks="2.8.10: the device writes DISABLE while it is processing the queue",
        file=VQP,
        old="    vq_st16(&q->packed.device->flags, EV_DISABLE);",
        new="    vq_st16(&q->packed.device->flags, EV_ENABLE);",
        tests=T,
    ),
    dict(
        name="kick-enable-no-desc",
        breaks="2.8.10: with EVENT_IDX the device asks for one kick (DESC at its next position)",
        file=VQP,
        old="    if (q->cfg.event_idx) {\n        vq_st16(&ev->off_wrap,",
        new="    if (0) {\n        vq_st16(&ev->off_wrap,",
        tests=T,
    ),
    dict(
        name="kick-enable-desc-kept",
        breaks="a DESC behind a buffer the device left in place would swallow every later kick",
        file=VQP,
        old="    if (pending && q->cfg.event_idx)",
        new="    if (0)",
        tests=T,
    ),
    dict(
        name="kick-enable-no-recheck",
        breaks="a buffer made available while kicks were off is found after enabling them",
        file=VQP,
        old="    pending = desc_avail(flags, q->packed.avail_wrap);",
        new="    pending = 0;",
        tests=T,
    ),
    dict(
        name="packed-never-offered",
        breaks="a device with ring_packed offers VIRTIO_F_RING_PACKED (bit 34)",
        file=VIRTIO,
        old="(vd->ring_packed ? FEATURE(VIRTIO_F_RING_PACKED) : 0)",
        new="0",
        tests=PCI,
    ),
    dict(
        name="packed-size-pow2",
        breaks="2.8.10.1: with RING_PACKED the Queue Size need not be a power of 2",
        file=VIRTIO,
        old="(!packed && (size & (size - 1)))",
        new="(size & (size - 1))",
        tests=PCI,
    ),
    dict(
        name="queue-always-split",
        breaks="the virtqueue uses the packed layout when RING_PACKED was negotiated",
        file=VIRTIO,
        old="        .packed    = vd->driver_features & FEATURE(VIRTIO_F_RING_PACKED),",
        new="        .packed    = false,",
        tests=PCI,
    ),
    dict(
        name="packed-option-dropped",
        breaks="packed=on reaches the device, so the guest negotiates bit 34",
        file=BIND,
        old="    vd->ring_packed = b->packed;",
        new="    vd->ring_packed = false;",
        suite="virtqueue-packed",
        case="PCI 与 MMIO 上的 packed 盘",
    ),
    dict(
        name="vdpa-packed-accepted",
        breaks="a vdpa= device takes its ring format from the vDPA device; packed= is refused up front",
        file=BIND,
        old='    if (b->packed && check_split_only(o, name) != VMM_OK)\n',
        new='    if (0)\n',
        suite="virtqueue-packed",
        case="在打开 vDPA 设备之前报错",
    ),
]
