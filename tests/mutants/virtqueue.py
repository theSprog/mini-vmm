# tests/mutants/virtqueue.py — 里程碑 virtqueue 的源码变异体，由
# tests/mutate.py 读取
#
# 每一类拒绝（越界地址、成环、超长、方向、indirect 的各条规则、长度溢出、
# 段数上限、队列参数）各有一个 mutant 把检查拿掉或放松，idx 回绕和两套
# 通知抑制规则也各有一个。全部由 virtqueue_test 挡住，默认的 negctl 会跑。
#
# 成环检查的 mutant 依赖用例里的环由非 0 长度的段组成：检查拿掉后，环会
# 先撞上段数上限，报出的诊断不是 "loops"，用例变红而不是卡死。全是 0
# 长度段的环在检查拿掉后会无限循环，所以不拿它做 mutant 的判据。

VQ = "src/virtio/virtqueue.c"
T = ["virtqueue_test"]

MUTANTS = [
    dict(
        name="avail-ahead-unchecked",
        breaks="avail idx more than a queue ahead of last_avail is a guest error",
        file=VQ,
        old="    if (pending > q->cfg.num) {\n",
        new="    if (0 && pending > q->cfg.num) {\n",
        tests=T,
    ),
    dict(
        name="head-unchecked",
        breaks="a head index >= queue size points outside the descriptor table",
        file=VQ,
        old="    if (head >= q->cfg.num) {\n",
        new="    if (0) {\n",
        tests=T,
    ),
    dict(
        name="next-unchecked",
        breaks="a next index >= table size points outside the table",
        file=VQ,
        old="        if (d.next >= w.size)\n",
        new="        if (0)\n",
        tests=T,
    ),
    dict(
        name="loop-unchecked",
        breaks="a chain visiting more descriptors than its table holds must loop",
        file=VQ,
        old="        if (++w.steps > w.size)\n",
        new="        if (++w.steps, 0)\n",
        tests=T,
    ),
    dict(
        name="buffer-map-ignored",
        breaks="a buffer outside guest RAM (past the end, into a hole) is rejected",
        file=VQ,
        old="    if (q->mem.map(q->mem.opaque, b->addr, b->len, &hva))\n"
            "        return \"buffer is not guest RAM\";\n",
        new="    hva = (void *)(uintptr_t)b->addr;\n",
        tests=T,
    ),
    dict(
        name="out-after-in",
        breaks="spec: device-writable descriptors come after all device-readable ones",
        file=VQ,
        old="    if (!b->write && e->n_in)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="indirect-not-negotiated",
        breaks="INDIRECT without VIRTIO_F_INDIRECT_DESC is a guest error",
        file=VQ,
        old="    if (!q->cfg.indirect)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="indirect-with-next",
        breaks="spec: INDIRECT and NEXT must not be set in the same descriptor",
        file=VQ,
        old="    if (d->flags & VQ_DESC_F_NEXT)\n        return bad_desc(q, w, d, \"INDIRECT together",
        new="    if (0)\n        return bad_desc(q, w, d, \"INDIRECT together",
        tests=T,
    ),
    dict(
        name="indirect-nested",
        breaks="spec: an indirect table must not contain INDIRECT descriptors",
        file=VQ,
        old="    if (w->indirect)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="indirect-len-not-multiple",
        breaks="an indirect table length must be a multiple of 16",
        file=VQ,
        old="    if (d->len == 0 || d->len % sizeof(struct vq_ring_desc))\n",
        new="    if (d->len == 0)\n",
        tests=T,
    ),
    dict(
        name="indirect-len-zero",
        breaks="an empty indirect table is rejected as such, never mapped with length 0",
        file=VQ,
        old="    if (d->len == 0 || d->len % sizeof(struct vq_ring_desc))\n",
        new="    if (d->len % sizeof(struct vq_ring_desc))\n",
        tests=T,
    ),
    dict(
        name="total-len-unchecked",
        breaks="a chain whose total length exceeds 32 bits is rejected",
        file=VQ,
        old="    if (*total > UINT32_MAX)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="cap-off-by-one",
        breaks="a chain with more segments than the device's cap is rejected",
        file=VQ,
        old="    if (n >= e->cap)\n",
        new="    if (n > e->cap)\n",
        tests=T,
    ),
    dict(
        name="queue-size-not-pow2",
        breaks="spec: split virtqueue size is a power of 2",
        file=VQ,
        old="    if (n == 0 || n > VQ_MAX_SIZE || (n & (n - 1))) {\n",
        new="    if (n == 0 || n > VQ_MAX_SIZE) {\n",
        tests=T,
    ),
    dict(
        name="ring-align-unchecked",
        breaks="spec: descriptor table 16, avail 2, used 4 byte alignment",
        file=VQ,
        old="    if (gpa & (align - 1)) {\n",
        new="    if (0) {\n",
        tests=T,
    ),
    dict(
        name="idx-no-wrap",
        breaks="avail idx is a free-running 16-bit counter that wraps past 65535",
        file=VQ,
        old="    pending = (uint16_t)(avail_idx - q->split.last_avail);\n",
        new="    pending = avail_idx > q->split.last_avail ? avail_idx - q->split.last_avail : 0;\n",
        tests=T,
    ),
    dict(
        name="need-event-off-by-one",
        breaks="spec vring_need_event: notify when the entry at used_event is published",
        file=VQ,
        old="    return (uint16_t)(new_idx - event - 1) < (uint16_t)(new_idx - old);\n",
        new="    return (uint16_t)(new_idx - event) < (uint16_t)(new_idx - old);\n",
        tests=T,
    ),
    dict(
        name="event-idx-ignored",
        breaks="spec: with EVENT_IDX the device ignores avail.flags and uses used_event",
        file=VQ,
        old="    if (q->cfg.event_idx)\n        return need_event(",
        new="    if (0)\n        return need_event(",
        tests=T,
    ),
    dict(
        name="kick-enable-no-recheck",
        breaks="buffers posted while kicks were off must be picked up by the recheck",
        file=VQ,
        old="    return avail_idx != q->split.last_avail;\n",
        new="    (void)avail_idx;\n    return false;\n",
        tests=T,
    ),
    dict(
        name="kick-disable-keeps-request",
        breaks="2.7.10: with EVENT_IDX a kick asked for and not used yet stays "
               "asked for until avail_event moves away",
        file=VQ,
        old="(uint16_t)(vq_ld16_acquire(&q->split.avail->idx) + 0x8000)",
        new="vq_ld16_acquire(&q->split.avail->idx)",
        tests=T,
    ),
    dict(
        name="kick-disable-too-near",
        breaks="a batch may be as large as the queue, up to 32768 buffers, and "
               "must not reach the avail_event of a device that wants no kick",
        file=VQ,
        old="vq_ld16_acquire(&q->split.avail->idx) + 0x8000)",
        new="vq_ld16_acquire(&q->split.avail->idx) + 0x4000)",
        tests=T,
    ),
    dict(
        name="kick-event-at-last-avail",
        breaks="2.7.10: avail_event asks for the next buffer the driver adds, "
               "not the next one the device will take",
        file=VQ,
        old="        vq_st16(avail_event(q), vq_ld16_acquire(&q->split.avail->idx));\n",
        new="        vq_st16(avail_event(q), q->split.last_avail);\n",
        tests=T,
    ),
]
